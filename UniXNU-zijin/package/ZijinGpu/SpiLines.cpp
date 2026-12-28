// SPDX-License-Identifier: BSD-2-Clause-Patent
// Registered-but-disabled interrupt lines over ArmCpu's attach and mask. Attaching enables the line, so until the owner enables
// it an early interrupt only masks its line again; the level stays asserted and arrives after armcpu_spi_enable.
#include <IOKit/IOReturn.h>
#include <IOKit/IOTypes.h>

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);

struct SpiLine {
    uint32_t interrupt, enabled;
    void (*handler)(void *);
    void *context;
};
static SpiLine lines[20];
static uint32_t used;

static void lineInterrupt(void *argument)
{
    SpiLine *line = static_cast<SpiLine *>(argument);
    if (__atomic_load_n(&line->enabled, __ATOMIC_ACQUIRE)) {
        line->handler(line->context);
    } else {
        armcpu_spi_mask(line->interrupt, true);
    }
}

extern "C" IOReturn armcpu_spi_register(uint32_t interrupt, bool edge, void (*handler)(void *), void *context)
{
    const uint32_t slot = __atomic_fetch_add(&used, 1, __ATOMIC_ACQ_REL);
    if (slot >= sizeof(lines) / sizeof(lines[0])) {
        return kIOReturnNoResources;
    }
    lines[slot] = {interrupt, 0, handler, context};
    const IOReturn status = armcpu_spi_attach(interrupt, edge, lineInterrupt, &lines[slot], nullptr, nullptr);
    return status ? status : armcpu_spi_mask(interrupt, true);
}

static IOReturn setEnabled(uint32_t interrupt, bool enabled)
{
    for (SpiLine &line : lines) {
        if (line.interrupt == interrupt && line.handler) {
            __atomic_store_n(&line.enabled, enabled ? 1 : 0, __ATOMIC_RELEASE);
            return armcpu_spi_mask(interrupt, !enabled);
        }
    }
    return kIOReturnNotFound;
}

extern "C" IOReturn armcpu_spi_enable(uint32_t interrupt) { return setEnabled(interrupt, true); }
extern "C" IOReturn armcpu_spi_disable(uint32_t interrupt) { return setEnabled(interrupt, false); }
