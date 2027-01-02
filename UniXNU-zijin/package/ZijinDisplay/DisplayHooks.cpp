// SPDX-License-Identifier: BSD-2-Clause-Patent
// Hooks of the display driver: the panel's brightness, and dark for off. The panel is a DSC command-mode AMOLED on DSI
// controller 0 (2.5), as the firmware left it; DCS 0x51 (3 to 2047, two bytes, most significant first) goes into the
// controller's command FIFO between two frames (hakiOS's board/backlight.c).
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

extern "C" {
vm_offset_t ml_io_map(vm_offset_t physical, vm_size_t size);

static constexpr uint32_t kPanelLeast = 3, kPanelMost = 2047, kMostMilliNits = 500000;
static volatile uint32_t wantedRaw, panelOn = 1;
extern volatile uint32_t native_legacy_panel_off;      // ArmCpu: the cores may lose their power while they idle
static uint32_t shownRaw = ~0u, unsent;
static vm_offset_t dsi, gcc, dispcc;
static int brightnessEvent;

static inline uint32_t rd(vm_offset_t a) { uint32_t v = *reinterpret_cast<volatile uint32_t *>(a); __asm__ volatile("dsb sy"); return v; }
static inline void wr(vm_offset_t a, uint32_t v) { __asm__ volatile("dsb sy"); *reinterpret_cast<volatile uint32_t *>(a) = v; __asm__ volatile("dsb sy"); }

// the display block powered and the bus clock of its registers running (the firmware leaves GCC's half to the hardware)
static bool dsiReachable() {
    if (!(rd(gcc + 0x27004) & 1)) {
        wr(gcc + 0x27004, rd(gcc + 0x27004) | 1);
        IODelay(1000);
    }
    return (rd(dispcc + 0x1004) >> 31) && !(rd(dispcc + 0x1050) >> 31);
}

static constexpr uint32_t kIntStatus = 0x1u | 0x100u | 0x400u | 0x1000u | 0x4000u | 0x10000u | 0x100000u | 0x1000000u |
    0x10000000u | 0x40000000u;

// a DCS long write (0x39) of at most four bytes, padded to eight
static bool sendPanel(const uint8_t *bytes, uint32_t count) {
    if (!dsiReachable() || !(rd(dsi + 4) & 1)) {
        return false;
    }
    for (int i = 0; (rd(dsi + 8) & 4) && i < 400; i++) {        // a frame on its way to the panel
        IODelay(50);
    }
    const uint32_t control = rd(dsi + 4), dma = rd(dsi + 0x3c);
    wr(dsi + 4, control | 4);
    wr(dsi + 0x110, (rd(dsi + 0x110) & ~kIntStatus) | 0x1000001u);
    wr(dsi + 0x15c, 0); wr(dsi + 0x1ec, 1); IODelay(1); wr(dsi + 0x1ec, 0);
    wr(dsi + 0x15c, 2u | 4u | 3u << 16);
    uint32_t payload = 0;
    for (uint32_t i = 0; i < 4; i++) {
        payload |= uint32_t(i < count ? bytes[i] : 0xff) << 8 * i;
    }
    wr(dsi + 0x17c, 0xc0390000u | count);
    wr(dsi + 0x17c, payload);
    wr(dsi + 0x3c, (dma & ~(3u << 30 | 1u << 26)) | 1u << 28);
    wr(dsi + 0x4c, 8);
    wr(dsi + 0x90, 1);
    bool sent = false;
    for (int i = 0; i < 1000 && !(sent = rd(dsi + 0x110) & 1); i++) {
        IODelay(20);
    }
    wr(dsi + 0x15c, 0); wr(dsi + 0x1ec, 1); IODelay(1); wr(dsi + 0x1ec, 0);
    wr(dsi + 0x3c, dma);
    wr(dsi + 4, control);
    wr(dsi + 0x110, (rd(dsi + 0x110) & ~kIntStatus) | 1);
    return sent;
}

static bool sendBrightness(uint32_t raw) {
    const uint8_t bytes[3] = {0x51, uint8_t(raw >> 8), uint8_t(raw)};
    return sendPanel(bytes, 3);
}

// sheng-vsync=120: the panel's faster mode (k9e_42_02_0a: DCS 0x2f, 1: 60 Hz, 2: 120 Hz; same DSI clock). The firmware's 300 MHz display clock takes
// 8.6 ms for a picture, one refresh of 120 Hz is 8.3: 400 MHz (GPLL0's 600 by 1.5), for which the CX rail must be at nominal.
extern bool zijin_rail_ask(const char *name, uint32_t level);
// steps: 1 the rail, 2 the clock, 4 the panel (0x40: the panel's signal paces the display, below)
static void panelFast(uint32_t steps) {
    static vm_offset_t tear;
    if (!tear) {
        tear = ml_io_map(0x0ae36000, 0x1000);
    }
    if ((steps & 1) && !zijin_rail_ask("cx.lvl", 256)) {
        printf("panel: 60 Hz: the CX rail was not raised\n");
        return;
    }
    const uint32_t before = rd(dispcc + 0x1094);
    uint32_t wait = 0;
    if (steps & 2) {
        wr(dispcc + 0x1094, (before & ~0x71fu) | 4u << 8 | 2);
        wr(dispcc + 0x1090, rd(dispcc + 0x1090) | 1);
    }
    while ((rd(dispcc + 0x1090) & 1) && ++wait < 1000) {
        IODelay(2);
    }
    static const uint8_t fast[2] = {0x2f, 0x02};
    const bool sent = (steps & 4) && wait < 1000 && sendPanel(fast, 2);
    IOSleep(40);
    // the panel's own signal, from the line counter it resets
    uint32_t refreshes = 0, last = 0;
    uint64_t began = mach_absolute_time(), now = began, ns = 0;
    while (sent && dsiReachable() && ns < 200000000) {
        const uint32_t line = rd(tear + 0x298) & 0xffff;
        refreshes += line < last;
        last = line;
        IODelay(200);
        now = mach_absolute_time();
        absolutetime_to_nanoseconds(now - began, &ns);
    }
    printf("panel: 120 Hz %s: clock %x -> %x after %u, %u refreshes in %llu us\n", sent ? "asked" : "NOT asked", before,
        rd(dispcc + 0x1094), wait, refreshes, ns / 1000);
}

// With the output off the panel sleeps (600 mW less; zijin-dark=0, USB command `dark 0`: it does not). A panel that slept wants 120 ms before its
// output comes on. The display clock at 19.2 MHz with the CX rail lowered, and the clocks of the link to the panel stopped, saved nothing on top.
extern "C" bool zijin_display_busy(void);         // NativeDpuSurface.cpp
extern "C" void zijin_rpmh_dark(bool dark, uint32_t cx_level) __attribute__((weak)); // ZijinVideo/VideoHw.c
extern "C" void zijin_gpu_display_wake(void) __attribute__((weak));                  // Adreno6xx/NativeAdrenoService.cpp
static uint32_t darkMask = 1;   // bit 0: panel sleepIn/Out; bit 1: drop cx.lvl + 5 BCMs while panel sleeps
static volatile uint32_t darkDone, darkening, wakes;
static uint64_t wakesUntil;
static vm_offset_t tearCheck;
static uint64_t sleptOut;       // when its output may come on
extern "C" void zijin_dark_command(uint32_t mask) {
    darkMask = mask;
    if (!(darkMask & 2) && zijin_rpmh_dark) {
        zijin_rpmh_dark(false, 0);
    }
    thread_wakeup(&brightnessEvent);
    printf("dark: %u; now %u\n", darkMask, darkDone);
}
static void darken() {
    static const uint8_t sleepIn = 0x10;
    if (sendPanel(&sleepIn, 1)) {
        darkDone = 1;
        IOSleep(120);
        if ((darkMask & 2) && !panelOn && !wakes && zijin_rpmh_dark) {
            zijin_rpmh_dark(true, 2);
        }
    }
    printf("dark: the panel %s\n", darkDone ? "sleeps" : "does NOT sleep");
}
static void undarken() {
    if (zijin_rpmh_dark) {
        zijin_rpmh_dark(false, 0);
    }
    static const uint8_t sleepOut = 0x11;
    for (int i = 0; i < 3 && !sendPanel(&sleepOut, 1); i++) {
        IOSleep(2);
    }
    clock_interval_to_deadline(120, NSEC_PER_MSEC, &sleptOut);
    // Pictures are taken once its refresh signal, which resets the line counter, is back.
    if (!tearCheck) {
        tearCheck = ml_io_map(0x0ae36000, 0x1000);
    }
    uint32_t last = 0, waited = 0;
    for (uint32_t starts = 0; starts < 2 && waited < 300; waited++) {
        const uint32_t line = rd(tearCheck + 0x298) & 0xffff;
        starts += line < last;
        last = line;
        IOSleep(1);
    }
    printf("dark: the panel refreshes again after %u looks\n", waited);
    darkDone = 0;
}
// The first picture after the dark is on its way (NativeDpuSurface): the panel is woken for it. Without the panel's refresh signal the picture,
// which is what lights it, would never be taken. One that does not come after all leaves the panel to sleep again.
// zijin_display_prewake(): a key is pressed, the picture will follow.
extern "C" void zijin_display_prewake(void) {
    clock_interval_to_deadline(3, NSEC_PER_SEC, &wakesUntil);
    wakes = 1;
    __asm__ volatile("dsb ish" ::: "memory");
    thread_wakeup(&brightnessEvent);
    if (zijin_gpu_display_wake) {
        zijin_gpu_display_wake();
    }
}
extern "C" void zijin_display_wakes(void) {
    if (panelOn) {
        return;
    }
    zijin_display_prewake();
    for (int i = 0; (darkDone || darkening) && i < 250; i++) {
        thread_wakeup(&brightnessEvent);
        IOSleep(2);
    }
}

extern "C" IOReturn zijin_display_take_panel_signal(void);
extern "C" void zijin_rest_display(bool on);     // ZijinPower/ZijinRest.c
static volatile uint32_t panelSteps;
extern "C" void zijin_panel_command(uint32_t steps) {
    panelSteps = steps;
    thread_wakeup(&brightnessEvent);
}

static void brightnessThread(void *, wait_result_t) {
    uint32_t enabled = 1;
    PE_parse_boot_argn("zijin-brightness", &enabled, sizeof(enabled));
    if (!enabled) {
        return;
    }
    PE_parse_boot_argn("zijin-dark", &darkMask, sizeof(darkMask));
    IOSleep(5000);              // the display driver takes the panel over first: its frames and these commands share the link
    uint32_t hz = 0;
    PE_parse_boot_argn("sheng-vsync", &hz, sizeof(hz));
    uint32_t steps = 0x47;
    PE_parse_boot_argn("zijin-panel", &steps, sizeof(steps));
    panelSteps = hz == 120 ? steps : steps & 0x40;
    for (;;) {
        if (panelSteps) {
            if (panelSteps & 7) {
                panelFast(panelSteps & 7);
            }
            if (panelSteps & 0x40) {
                printf("panel: its own signal paces the display from now on: %x\n", zijin_display_take_panel_signal());
            }
            panelSteps = 0;
        }
        // The system's lights out (NativeDpuSurface: the last picture taken away) turns the panel's output off, the first picture after it on again.
        static bool dark;
        static const uint8_t output[2] = {0x28, 0x29};
        if (wakes && mach_absolute_time() >= wakesUntil) {
            wakes = 0;
        }
        if ((panelOn || wakes) && darkDone) {
            undarken();
        }
        if (dark && panelOn && sleptOut) {
            while (mach_absolute_time() < sleptOut) {
                IOSleep(2);
            }
            sleptOut = 0;
        }
        if (dark && panelOn && sendPanel(&output[1], 1)) {
            dark = false;
        }
        const uint32_t raw = panelOn ? wantedRaw : 0;
        if (raw != shownRaw && !(panelOn && !wantedRaw)) {
            const bool sent = sendBrightness(raw);
            if (sent) {
                if (shownRaw == ~0u) {
                    printf("brightness: the panel takes it (DSI %x control %x)\n", rd(dsi), rd(dsi + 4));
                }
                shownRaw = raw;
                unsent = 0;
            } else if (++unsent == 3) {
                printf("brightness: %u not sent three times\n", raw);
            }
        }
        if (!dark && !panelOn && !shownRaw) {
            dark = sendPanel(&output[0], 1);
            native_legacy_panel_off = dark && !panelOn;
        }
        if (dark && !panelOn && !wakes && !darkDone && darkMask) {
            IOSleep(100);       // (a last picture still on its way)
            darkening = 1;
            __asm__ volatile("dsb ish" ::: "memory");
            if (!panelOn && !wakes && !zijin_display_busy()) {
                darken();
            }
            darkening = 0;
        }
        if (shownRaw != raw && unsent < 100) {
            assert_wait_timeout(&brightnessEvent, THREAD_UNINT, 50, NSEC_PER_MSEC);
        } else if (wakes) {
            assert_wait_deadline(&brightnessEvent, THREAD_UNINT, wakesUntil);
        } else if (dark == panelOn || (!panelOn && !darkDone && darkMask)) {    // a command to the panel did not get through: again
            assert_wait_timeout(&brightnessEvent, THREAD_UNINT, 1000, NSEC_PER_MSEC);
        } else {
            assert_wait(&brightnessEvent, THREAD_UNINT);
        }
        if (raw == (panelOn ? wantedRaw : 0) && !((panelOn || wakes) && darkDone) && !panelSteps) {
            thread_block(THREAD_CONTINUE_NULL);
        } else {
            clear_wait(current_thread(), THREAD_AWAKENED);
        }
    }
}

bool t733_display_bind_begin(void **, int *) { return false; }
void t733_display_bind_end(void *) {}

bool t733_display_power_start(void) {
    uint32_t scanout = 0;
    thread_t thread;
    if (dsi || !PE_parse_boot_argn("t733-dpu-scanout", &scanout, sizeof(scanout)) || !scanout) {
        return dsi != 0;
    }
    gcc = ml_io_map(0x00100000, 0x80000);
    dispcc = ml_io_map(0x0af00000, 0x4000);
    dsi = ml_io_map(0x0ae94000, 0x1000);
    if (kernel_thread_start(brightnessThread, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    }
    return true;
}
// Off: brightness 0 and the panel's output off; its power sequence is not needed to light it again.
bool zijin_display_lit(void) {
    return panelOn;
}
IOReturn t733_display_set_power(bool on) {
    if (!dsi) {
        return kIOReturnNotReady;
    }
    if (!on) {
        wakes = 0;
        thread_wakeup(&brightnessEvent);
    }
    if (panelOn != on) {
        printf("brightness: display %s\n", on ? "on" : "off");
        panelOn = on;
        zijin_rest_display(on);
        if (on) {
            native_legacy_panel_off = 0;
        }
        thread_wakeup(&brightnessEvent);
    }
    return kIOReturnSuccess;
}
IOReturn t733_display_set_millinits(uint32_t milliNits, uint32_t *level) {
    const uint32_t raw = uint32_t(uint64_t(milliNits > kMostMilliNits ? kMostMilliNits : milliNits) * kPanelMost / kMostMilliNits);
    wantedRaw = raw < kPanelLeast ? kPanelLeast : raw;
    if (level) {                // the inverse of NativeT733Backlight's level to nits
        *level = milliNits > 190000 ? 125 + (milliNits - 190000) / 2385 : milliNits > 4000 ? 2 + (milliNits - 4000) / 1513 : 2;
    }
    thread_wakeup(&brightnessEvent);
    return kIOReturnSuccess;
}
IOReturn t733_display_set_brightness(uint32_t level, uint32_t) {
    return t733_display_set_millinits(level > 125 ? 190000 + (level - 125) * 2385 : level > 2 ? 4000 + (level - 2) * 1513 : 4000, nullptr);
}


void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
int native_aks_per_user_not_found(void) { return 0; }
int native_aks_soft_screen_lock(void) { return 0; }
}
