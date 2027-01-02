// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "NativeDpuSurface.h"
#include "NativeDpuScanout.h"
#include "NativeDpuInterrupt.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>

extern "C" IOReturn t733_display_set_power(bool);
extern "C" void zijin_display_wakes(void);     // DisplayHooks.cpp
extern "C" boolean_t pmap_valid_page(ppnum_t page);
extern "C" unsigned int pmap_cache_attributes(ppnum_t page);
extern "C" vm_offset_t phystokv(uint64_t physical);
extern "C" uint64_t mach_continuous_time(void);
extern "C" void native_legacy_surface_increment_use(OSObject *surface);
extern "C" void native_legacy_surface_decrement_use(OSObject *surface);
extern "C" IOReturn native_legacy_surface_fence_complete(OSObject *fence, IOReturn status);
extern "C" void native_adreno_surface_release_read(NativeAdrenoSurfaceRead *)
    __attribute__((weak_import));

// The size of the system's pictures: "canvas=1125x2436", or the panel's own.
extern "C" void zijin_canvas(uint32_t *width, uint32_t *height) {
    static uint32_t size; // width << 16 | height
    uint32_t now = __atomic_load_n(&size, __ATOMIC_RELAXED);
    if (!now) {
        char text[16] = {}, *end = nullptr;
        now = 1080U << 16 | 2400;
        if (PE_parse_boot_argn("canvas", text, sizeof(text))) {
            const uint32_t w = uint32_t(strtoul(text, &end, 10)), h = end && *end == 'x' ? uint32_t(strtoul(end + 1, nullptr, 10)) : 0;
            if (w >= 1080 && w <= 1440 && h >= 2400 && h <= 3200) {
                now = w << 16 | h;
            }
        }
        __atomic_store_n(&size, now, __ATOMIC_RELAXED);
    }
    *width = now >> 16;
    *height = now & 0xffff;
}

// Active output viewport on the 1080x2400 panel: full screen by default, or
// centered aspect-preserving letterbox (e.g. 1080x2338 at y=31 for 1125x2436)
// when boot-arg canvas-aspect=1 is set.
extern "C" void zijin_display_viewport(uint32_t *outX, uint32_t *outY, uint32_t *outW, uint32_t *outH) {
    static unsigned aspectMode = 2;
    unsigned mode = __atomic_load_n(&aspectMode, __ATOMIC_RELAXED);
    if (mode == 2) {
        unsigned parsed = 0;
        PE_parse_boot_argn("canvas-aspect", &parsed, sizeof(parsed));
        mode = parsed == 1 ? 1u : 0u;
        __atomic_store_n(&aspectMode, mode, __ATOMIC_RELAXED);
    }
    constexpr uint32_t panelW = 1080, panelH = 2400;
    uint32_t canvasW = panelW, canvasH = panelH;
    zijin_canvas(&canvasW, &canvasH);
    uint32_t x = 0, y = 0, w = panelW, h = panelH;
    if (mode == 1 && (canvasW != panelW || canvasH != panelH)) {
        if (uint64_t(panelW) * canvasH <= uint64_t(panelH) * canvasW) {
            w = panelW;
            h = uint32_t((uint64_t(panelW) * canvasH + canvasW / 2) / canvasW) & ~1U;
            if (!h || h > panelH) h = panelH;
            y = (panelH - h) / 2;
        } else {
            h = panelH;
            w = uint32_t((uint64_t(panelH) * canvasW + canvasH / 2) / canvasH) & ~1U;
            if (!w || w > panelW) w = panelW;
            x = (panelW - w) / 2;
        }
    }
    if (outX) *outX = x;
    if (outY) *outY = y;
    if (outW) *outW = w;
    if (outH) *outH = h;
}

namespace {

constexpr uint64_t PageBytes = 4096;
constexpr uint64_t SectionBytes = 0x200000;
constexpr uint32_t SurfaceIova = 0x40000000;
constexpr uint32_t SurfaceBytes = 0x02000000;
constexpr unsigned SurfaceCount = 2;
constexpr unsigned SurfaceTablePages = SurfaceBytes / SectionBytes;
constexpr uint64_t PhysicalLimit = UINT64_C(1) << 36;
constexpr uint32_t MdpPhysical = 0x0ae00000;
constexpr uint32_t MdpBytes = 0x84000;
constexpr uint32_t SmmuPhysical = 0x15000000;
constexpr uint32_t SmmuBytes = 0x100000;
constexpr uint32_t Interface = 0x36000;
// VIG0 and DMA0..2: their bits in CTL_FLUSH and in CTL_FETCH_PIPE_ACTIVE (sde_hw_ctl).
constexpr uint32_t PipeFlush[NativeDpuPipeCount] = {1U << 0, 1U << 11, 1U << 12, 1U << 24};
constexpr uint32_t PipeActive[NativeDpuPipeCount] = {1U << 16, 1U << 0, 1U << 1, 1U << 2};
constexpr uint32_t GlobalPage = 0x1000;
constexpr uint32_t FaultMask = 0xc00001fe;
constexpr uint32_t ContextControl = 0x00c01127;
// The SM7325 apps SMMU reads CPU-written tables with outer-shareable WBWA walks.
constexpr uint32_t TranslationControl = 0x80802520;
constexpr uint32_t TranslationControl2 = 0x00038011;
constexpr unsigned FlipMilliseconds = 80;
enum : unsigned { NoOperation, SurfaceOperation, FirmwareOperation };
constexpr uint32_t PanelWidth = 1080, PanelHeight = 2400;
constexpr uint32_t roundUp(uint32_t value, uint32_t unit) { return (value + unit - 1) / unit * unit; }
// The render server's framebuffer when its GPU driver draws it compressed (NativeBridgeMetalFrontend.mm, scanoutTexture): a byte for each
// 16x4 pixels, then the pixels, then this tag.
constexpr uint32_t CompressedMetaStride = 128; // of widths from 1025 to 2048
uint32_t compressedMetaBytes(uint32_t height) { return roundUp(CompressedMetaStride * roundUp((height + 3) / 4, 16), 4096); }
uint32_t compressedStride(uint32_t width) { return roundUp(width * 4, 256); }
uint64_t compressedBytes(uint32_t width, uint32_t height) {
    return compressedMetaBytes(height) + uint64_t(compressedStride(width)) * roundUp(height, 16);
}
constexpr uint64_t CompressedTag = 0x33637762755a6a5a; // "ZjZubwc3"

// NativeDpuSurfaceBuffer owns the IOSurface and its wired descriptor for one
// scanout IOVA independently of the display family's completed swap request.
struct NativeDpuSurfaceBuffer {
    OSObject *surface = nullptr;
    OSObject *fence = nullptr; // An active read fence holds queued writers until this surface is replaced.
    NativeAdrenoSurfaceRead *gpuRead = nullptr; // GPU writers wait until DPU scanout releases this reservation.
    IOMemoryDescriptor *memory = nullptr;
    uint64_t physical = 0; // The first physical page captured after prepare().
    uint32_t stride = 0;
    uint32_t metaBytes = 0; // A compressed picture's block table, in front of its pixels; 0: plain rows.
    bool prepared = false;
    bool inUse = false; // The global IOSurface use count prevents compositor reuse during scanout.
};

// NativeDpuSurfaceState owns the SM7325 display context and its page tables.
// Initialization retains the firmware framebuffer's identity mapping, prepares
// two empty 32 MiB IOVA ranges, then enables only the inherited display CB4.
// The stream-match pair, display clocks, DSI timing, mixer and backlight remain
// owned by their existing components.
//
// A present wires the next IOSurface's pages and reads their CPU attributes.
// Cached pages use coherent read-only WB leaves; Normal NC pages use NC leaves.
// A store barrier publishes the WB page tables to the coherent SMMU walker
// before CTL0 switches VIG0's address. INTF1's advancing frame counter and the
// cleared CTL flush word determine when the old buffer can be unmapped.
struct NativeDpuSurfaceState {
    // The boot loader's scanout path, as the capture found it.
    uint32_t pipeMask = 0;
    uint32_t pipeFlush = 0;
    uint32_t control = 0;
    uint32_t mixer = 0;
    uint32_t mixerFlush = 0;
    uint32_t bank = 0;
    uint32_t context = 0;
    bool command = false; // A command-mode panel: autorefresh starts frames and the timing engine's frame counter stands still.
    IOMemoryMap *mdp = nullptr;
    IOMemoryMap *smmu = nullptr;
    IOBufferMemoryDescriptor *tableMemory = nullptr;
    uint64_t *tables = nullptr;
    uint64_t tablePhysical = 0;
    uint64_t tableBytes = 0;
    NativeDpuSmmuContext savedContext = {};
    NativeDpuSurfaceBuffer buffers[SurfaceCount];
    uint32_t firmwareAddress = 0;
    uint32_t firmwareStride = 0;
    uint64_t firmwareBytes = 0;
    uint64_t sequence = 0;
    int scanning = -1;
    unsigned operation = NoOperation;
    unsigned pendingSlot = 0;
    uint32_t pendingAddress = 0;
    uint32_t pendingFrame = 0;
    uint64_t presentBegan = 0;
    uint64_t waitBegan = 0;
    uint64_t deadline = 0;
    uint64_t presentationLowerBound = 0;
    uint64_t submittedTime = 0;
    bool pendingFault = false;
    bool pendingFaultNeedVblank = false;
    uint64_t faultClearedTime = 0;
    uint64_t faultClearedVblankSeq = 0;
    uint32_t faultFrame = 0;
    bool recoverableFailure = false;
    bool retryInFlight = false;
    NativeDpuPresentation presentation = {};
    bool presentationValid = false;
    bool disableOnRestore = false;
    bool initialized = false;
    bool failed = false;
    bool tablesPrepared = false;
    bool contextEnabled = false;
    bool managedRtNormal = false; // The selected XNU boot policy maps managed RT pages as Normal NC.
};

NativeDpuSurfaceState state;

// NativeDpuSurfaceTiming records the CPU stages and hardware frame transition
// of one present. Durations use mach_absolute_time and are logged in microseconds.
struct NativeDpuSurfaceTiming {
    uint64_t initialize = 0;
    uint64_t prepare = 0;
    uint64_t pages = 0;
    uint64_t tables = 0;
    uint64_t wait = 0;
    uint64_t release = 0;
    uint64_t submit = 0;
    uint64_t poll = 0;
    uint64_t total = 0;
    uint32_t frameBefore = 0;
    uint32_t frameAfter = 0;
};

NativeDpuSurfaceTiming pendingTiming;

uint64_t microseconds(uint64_t ticks) {
    uint64_t nanoseconds = 0;
    absolutetime_to_nanoseconds(ticks, &nanoseconds);

    return nanoseconds / 1000;
}

bool logPresentTiming(uint64_t sequence) {
    static unsigned period = 120;
    static bool configured = false;
    if (!configured) {
        PE_parse_boot_argn("t733-dpu-timing", &period, sizeof(period));
        configured = true;
    }

    return sequence <= 4 || (period && !(sequence % period));
}

IOMemoryMap *mapRegisters(uint64_t physical, uint64_t bytes) {
    IODeviceMemory *memory = IODeviceMemory::withRange(physical, bytes);
    if (!memory) {
        return nullptr;
    }

    IOMemoryMap *mapping = memory->map(kIOMapAnywhere | kIOMapInhibitCache);
    memory->release();

    return mapping;
}

uint32_t read32(IOMemoryMap *mapping, uint32_t offset) {
    const uint32_t value = *reinterpret_cast<volatile uint32_t *>(
        mapping->getVirtualAddress() + offset);
    __asm__ volatile("dsb ld" ::: "memory");

    return value;
}

uint64_t read64(IOMemoryMap *mapping, uint32_t offset) {
    const uint64_t value = *reinterpret_cast<volatile uint64_t *>(
        mapping->getVirtualAddress() + offset);
    __asm__ volatile("dsb ld" ::: "memory");

    return value;
}

void write32(IOMemoryMap *mapping, uint32_t offset, uint32_t value) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + offset) = value;
}

void write64(IOMemoryMap *mapping, uint32_t offset, uint64_t value) {
    __asm__ volatile("dmb oshst" ::: "memory");
    *reinterpret_cast<volatile uint64_t *>(mapping->getVirtualAddress() + offset) = value;
}

constexpr uint32_t PipeBases[NativeDpuPipeCount] = {0x5000, 0x25000, 0x27000, 0x29000};

// A pipe reads plain rows as the firmware set it up, or the GPU's compressed tiles (UBWC 3, what the GPU's setup says too:
// swizzle 6, bank bit 14): the pixels after their block table, whose bytes are always in RGBA order (dpu_hw_sspp_setup_format).
// A picture of the system (not the firmware's) is as large as zijin_canvas says; VIG0's scaler (QSEED3 "lite", dpu_hw_setup_scaler3)
// brings it to the panel's size, as an iPhone mini's display does with its 1125 pixels.
void writeScaler(uint32_t base, bool firmware) {
    uint32_t width, height;
    zijin_canvas(&width, &height);
    if (width == PanelWidth && height == PanelHeight) {
        return;
    }
    uint32_t outX = 0, outY = 0, outW = PanelWidth, outH = PanelHeight;
    if (firmware) {
        width = PanelWidth;
        height = PanelHeight;
    } else {
        zijin_display_viewport(&outX, &outY, &outW, &outH);
    }
    const uint32_t size = height << 16 | width, outSize = outH << 16 | outW, outXy = outY << 16 | outX;
    const uint32_t scaler = base + 0xa00;
    write32(state.mdp, base, size);
    write32(state.mdp, base + 0x0c, outSize);
    write32(state.mdp, base + 0x10, outXy);
    for (uint32_t color = 0x108; color <= 0x128; color += 0x10) {
        write32(state.mdp, base + color, size);
    }
    const uint32_t stepX = uint32_t((uint64_t(width) << 21) / outW), stepY = uint32_t((uint64_t(height) << 21) / outH);
    const uint32_t words[][2] = {{0x10, stepX}, {0x14, stepY}, {0x18, stepX}, {0x1c, stepY}, {0x20, 0x03040304}, {0x40, size}, {0x44, size},
        {0x48, outSize}, {0x90, 0}, {0x94, 0}, {0x98, 0}, {0x9c, 0},
        {0x04, firmware ? 0 : 1U << 31 | 3U << 16 | 1U << 14 | 1}}; // blend, bilinear, not 10 bits, on
    for (const auto &word : words) {
        write32(state.mdp, scaler + word[0], word[1]);
    }
    if (state.mixer && (outX || outY || outW != PanelWidth || outH != PanelHeight)) {
        write32(state.mdp, state.mixer + 0x08, 0);
        write32(state.mdp, state.mixer + 0x10, 0);
        const uint32_t layer = read32(state.mdp, state.control);
        if (!(layer & (1U << 24))) {
            write32(state.mdp, state.control, layer | (1U << 24));
        }
    }
}

void writePipes(uint32_t address, uint32_t stride, uint32_t metaBytes = 0) {
    static const struct { uint32_t offset, compressed; } words[] = {
        {0x34, 0x03010002}, {0x44, 0x40000016}, {0x48, 0x00040087}};
    static uint32_t plain[NativeDpuPipeCount][5];
    for (unsigned index = 0; index < NativeDpuPipeCount; ++index) {
        if (state.pipeMask & (1U << index)) {
            const uint32_t base = PipeBases[index];
            uint32_t *was = plain[index];
            if (!was[0]) {
                was[0] = read32(state.mdp, base + 0x30);
                was[1] = read32(state.mdp, base + 0x38);
                for (unsigned word = 0; word < 3; ++word) {
                    was[2 + word] = read32(state.mdp, base + words[word].offset);
                }
            }
            write32(state.mdp, base + 0x30, was[0] | (metaBytes ? 2U << 30 : 0));
            write32(state.mdp, base + 0x38, was[1] | (metaBytes ? 1 : 0));
            for (unsigned word = 0; word < 3; ++word) {
                write32(state.mdp, base + words[word].offset, metaBytes ? words[word].compressed : was[2 + word]);
            }
            if (!index) {
                writeScaler(base, address == state.firmwareAddress);
            }
            write32(state.mdp, base + 0x24, stride);
            write32(state.mdp, base + 0x28, metaBytes ? CompressedMetaStride : 0);
            write32(state.mdp, base + 0x1c, metaBytes ? address : 0);
            write32(state.mdp, base + 0x14, address + metaBytes);
            if (metaBytes) {
                // What the pipe could not decode since the last picture.
                const uint32_t error = read32(state.mdp, base + 0x138);
                static uint32_t errors;
                if (error && errors++ < 16) {
                    IOLog("T733 DPU surface: compressed picture not decoded: %08x\n", error);
                }
                write32(state.mdp, base + 0x138, 1U << 31);
            }
        }
    }
}

uint64_t *tablePage(unsigned index) {
    return state.tables + index * (PageBytes / sizeof(uint64_t));
}

uint64_t tableDescriptor(unsigned index) {
    return state.tablePhysical + index * PageBytes + 3;
}

uint64_t pageDescriptor(uint64_t physical, bool cached) {
    // AF, outer shareability, read-only access, PXN and UXN; MAIR 0 is NC and 1 is WB.
    return physical | UINT64_C(0x00600000000006c3) | (cached ? 4 : 0);
}

bool validPhysicalSpan(uint64_t physical, uint64_t bytes) {
    if (!physical || !bytes || (physical & (PageBytes - 1)) ||
        physical >= PhysicalLimit || bytes > PhysicalLimit - physical) {
        return false;
    }
    const uint64_t last = physical + bytes - PageBytes;
    for (uint64_t pa = physical; ; pa += PAGE_SIZE) {
        const uint64_t check = pa < last ? pa : last;
        if (!pmap_valid_page(static_cast<ppnum_t>(check >> PAGE_SHIFT))) {
            return false;
        }
        if (check == last) {
            break;
        }
    }
    return true;
}

uint64_t surfacePageDescriptor(uint64_t physical) {
    const unsigned attributes = pmap_cache_attributes(
        static_cast<ppnum_t>(physical >> PAGE_SHIFT)) & VM_WIMG_MASK;
    switch (attributes) {
        case VM_WIMG_COPYBACK:
        case VM_WIMG_INNERWBACK:
        case VM_WIMG_WTHRU:
            return pageDescriptor(physical, true);
        case VM_WIMG_WCOMB:
            return pageDescriptor(physical, false);
        case VM_WIMG_RT:
            return state.managedRtNormal ? pageDescriptor(physical, false) : 0;
        default:
            return 0;
    }
}

uint64_t *surfaceLeaves(unsigned slot) {
    return tablePage(3 + slot * SurfaceTablePages);
}

IOReturn synchronizeContext() {
    __asm__ volatile("dsb sy" ::: "memory");
    write32(state.smmu, state.context + 0x618, 0);
    write32(state.smmu, state.context + 0x7f0, UINT32_MAX);
    __asm__ volatile("dsb sy" ::: "memory");

    for (unsigned elapsed = 0; elapsed < 2000; ++elapsed) {
        if (!(read32(state.smmu, state.context + 0x7f4) & 1)) {
            __asm__ volatile("dsb sy" ::: "memory");
            return kIOReturnSuccess;
        }
        IODelay(1);
    }

    return kIOReturnTimeout;
}

IOReturn releaseBuffer(NativeDpuSurfaceBuffer &buffer) {
    if (buffer.prepared) {
        const IOReturn result = buffer.memory->complete(kIODirectionOut);
        if (result != kIOReturnSuccess) {
            return result;
        }
        buffer.prepared = false;
    }
    if (buffer.gpuRead) {
        native_adreno_surface_release_read(buffer.gpuRead);
        buffer.gpuRead = nullptr;
    }
    if (buffer.fence) {
        const IOReturn result = native_legacy_surface_fence_complete(buffer.fence, kIOReturnSuccess);
        if (result != kIOReturnSuccess) {
            return result;
        }
        OSSafeReleaseNULL(buffer.fence);
    }
    if (buffer.inUse) {
        native_legacy_surface_decrement_use(buffer.surface);
        buffer.inUse = false;
    }

    OSSafeReleaseNULL(buffer.memory);
    OSSafeReleaseNULL(buffer.surface);
    buffer = {};

    return kIOReturnSuccess;
}

void releaseInactiveTables() {
    if (state.contextEnabled) {
        return;
    }

    if (state.tablesPrepared) {
        const IOReturn result = state.tableMemory->complete();
        if (result != kIOReturnSuccess) {
            state.failed = true;
            IOLog("T733 DPU surface: table completion failed status=%x\n", result);
            return;
        }
    }
    OSSafeReleaseNULL(state.tableMemory);
    OSSafeReleaseNULL(state.smmu);
    OSSafeReleaseNULL(state.mdp);
    state.tables = nullptr;
    state.tablesPrepared = false;
}

IOReturn restoreBypassContext() {
    if (!state.smmu || !state.tableMemory) {
        return kIOReturnSuccess;
    }

    write32(state.smmu, state.context, state.savedContext.sctlr);
    __asm__ volatile("dsb sy" ::: "memory");
    if (read32(state.smmu, state.context) & 1) {
        return kIOReturnIOError;
    }

    const IOReturn result = synchronizeContext();
    if (result != kIOReturnSuccess) {
        return result;
    }

    write32(state.smmu, GlobalPage + 4 * state.bank, state.savedContext.cbar);
    write32(state.smmu, GlobalPage + 0x800 + 4 * state.bank, state.savedContext.cba2r);
    write32(state.smmu, state.context + 0x10, state.savedContext.tcr2);
    write32(state.smmu, state.context + 0x30, state.savedContext.tcr);
    write64(state.smmu, state.context + 0x20, state.savedContext.ttbr0);
    write64(state.smmu, state.context + 0x28, state.savedContext.ttbr1);
    write32(state.smmu, state.context + 0x38, state.savedContext.mair0);
    write32(state.smmu, state.context + 0x3c, state.savedContext.mair1);
    write32(state.smmu, state.context + 0x04, state.savedContext.actlr);
    write32(state.smmu, state.context + 0x58, FaultMask);
    __asm__ volatile("dsb sy" ::: "memory");
    state.contextEnabled = false;

    return kIOReturnSuccess;
}

IOReturn allocateTables() {
    const uint64_t firmwareTablePages =
        (state.firmwareBytes + SectionBytes - 1) / SectionBytes;
    const uint64_t tablePages = 3 + SurfaceCount * SurfaceTablePages + firmwareTablePages;
    state.tableBytes = tablePages * PageBytes;
    state.tableMemory = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone) | kIOMemoryPhysicallyContiguous |
        kIOMapCopybackCache,
        state.tableBytes, (PhysicalLimit - 1) & ~(PageBytes - 1));
    if (!state.tableMemory) {
        return kIOReturnNoMemory;
    }

    IOReturn result = state.tableMemory->prepare();
    if (result != kIOReturnSuccess) {
        return result;
    }
    state.tablesPrepared = true;
    state.tables = static_cast<uint64_t *>(state.tableMemory->getBytesNoCopy());
    IOByteCount length = 0;
    state.tablePhysical = state.tableMemory->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    if (!state.tables || length < state.tableBytes ||
        !validPhysicalSpan(state.tablePhysical, state.tableBytes)) {
        return kIOReturnUnsupported;
    }

    bzero(state.tables, state.tableBytes);
    tablePage(0)[SurfaceIova >> 30] = tableDescriptor(1);
    tablePage(0)[state.firmwareAddress >> 30] = tableDescriptor(2);

    for (unsigned slot = 0; slot < SurfaceCount; ++slot) {
        const uint32_t iova = SurfaceIova + slot * SurfaceBytes;
        for (unsigned section = 0; section < SurfaceTablePages; ++section) {
            tablePage(1)[((iova >> 21) & 511) + section] =
                tableDescriptor(3 + slot * SurfaceTablePages + section);
        }
    }

    const unsigned firmwareTable = 3 + SurfaceCount * SurfaceTablePages;
    for (unsigned section = 0; section < firmwareTablePages; ++section) {
        tablePage(2)[((state.firmwareAddress >> 21) & 511) + section] =
            tableDescriptor(firmwareTable + section);
    }

    uint64_t *firmwareLeaves = tablePage(firmwareTable);
    for (uint64_t offset = 0; offset < state.firmwareBytes; offset += PageBytes) {
        firmwareLeaves[offset / PageBytes] = pageDescriptor(state.firmwareAddress + offset, false);
    }

    __asm__ volatile("dsb oshst" ::: "memory");

    return kIOReturnSuccess;
}

uint32_t blockWord(const NativeDpuRegisterBlock &block, uint32_t offset) {
    for (uint32_t index = 0; index < block.count; ++index) {
        if (block.words[index].offset == offset) {
            return block.words[index].value;
        }
    }

    return 0;
}

// The pipes that read the framebuffer, the control path that drives them to INTF1, and the bypassing SMMU context of their stream.
IOReturn findPath(const NativeDpuSnapshot &captured) {
    const uint64_t bytes = captured.firmwareBytes;
    if (captured.firmwareWidth != PanelWidth || captured.firmwareHeight != PanelHeight || !captured.firmwarePipeMask ||
        captured.firmwareStride < 4320 || bytes > SurfaceBytes || (captured.firmwarePhysical & (PageBytes - 1)) ||
        captured.firmwarePhysical > UINT32_MAX - bytes ||
        captured.firmwarePhysical >> 30 != (captured.firmwarePhysical + bytes - 1) >> 30 ||
        captured.firmwarePhysical >> 30 == SurfaceIova >> 30) {
        return kIOReturnUnsupported;
    }

    uint32_t active = 0;
    state.pipeFlush = 0;
    for (unsigned index = 0; index < NativeDpuPipeCount; ++index) {
        if (!(captured.firmwarePipeMask & (1U << index))) {
            continue;
        }
        // 32-bit linear pixels in BGRA order: what the compositor's surfaces hold.
        const uint32_t format = blockWord(captured.pipes[index], 0x30);
        if (((format >> 9) & 3) != 3 || format >> 30 || blockWord(captured.pipes[index], 0x34) != 0x03020001) {
            IOLog("T733 DPU surface: pipe %u format=%08x\n", index, format);
            return kIOReturnUnsupported;
        }
        active |= PipeActive[index];
        state.pipeFlush |= PipeFlush[index];
    }
    state.pipeMask = captured.firmwarePipeMask;

    state.control = 0;
    state.mixer = 0;
    state.mixerFlush = 0;
    for (const NativeDpuRegisterBlock &control : captured.controls) {
        if (blockWord(control, 0xfc) == active && blockWord(control, 0xf4) == 2) {
            state.control = control.base;
            state.command = (blockWord(control, 0x14) & (1U << 17)) != 0;
            if (blockWord(control, 0x00) && blockWord(captured.mixers[0], 0x04) == ((PanelHeight << 16) | PanelWidth)) {
                state.mixer = captured.mixers[0].base;
                state.mixerFlush = 1U << 6;
            }
        }
    }
    if (!state.control || captured.contextCount != 1 || captured.contextStride != GlobalPage ||
        (captured.contexts[0].sctlr & 1) || captured.contexts[0].ttbr0 || captured.contexts[0].ttbr1) {
        return kIOReturnUnsupported;
    }
    state.bank = captured.contexts[0].bank;
    state.context = captured.contexts[0].offset;

    return kIOReturnSuccess;
}

// Flushes the pipes with the address they already have: the picture cannot change, and the bits clear at the next frame.
bool flushLatches() {
    writePipes(state.firmwareAddress, state.firmwareStride);
    __asm__ volatile("dsb sy" ::: "memory");
    write32(state.mdp, state.control + 0x18, state.pipeFlush);
    const uint64_t began = mach_absolute_time();
    for (unsigned waited = 0; waited < 100; ++waited) {
        if (!(read32(state.mdp, state.control + 0x18) & state.pipeFlush)) {
            IOLog("T733 DPU surface: pipes=%x control=%x command=%u context=%u latch=%lluus\n", state.pipeMask,
                state.control, state.command, state.bank, microseconds(mach_absolute_time() - began));
            return true;
        }
        IOSleep(1);
    }

    return false;
}

IOReturn initialize() {
    if (state.initialized) {
        return kIOReturnSuccess;
    }
    if (state.failed) {
        return kIOReturnNotResponding;
    }

    const NativeDpuSnapshot *captured = t733_dpu_capture_snapshot();
    const IOReturn found = captured ? findPath(*captured) : kIOReturnNotReady;
    if (found != kIOReturnSuccess) {
        IOLog("T733 DPU surface: the firmware scanout path is unsupported\n");
        return kIOReturnUnsupported;
    }

    state.firmwareAddress = static_cast<uint32_t>(captured->firmwarePhysical);
    state.firmwareStride = captured->firmwareStride;
    state.firmwareBytes = captured->firmwareBytes;
    state.savedContext = captured->contexts[0];
    unsigned managedRtNormal = 0;
    PE_parse_boot_argn("t733-managed-rt-normal", &managedRtNormal, sizeof(managedRtNormal));
    state.managedRtNormal = managedRtNormal == 1;
    state.mdp = mapRegisters(MdpPhysical, MdpBytes);
    state.smmu = mapRegisters(SmmuPhysical, SmmuBytes);
    if (!state.mdp || !state.smmu) {
        releaseInactiveTables();
        return kIOReturnNoMemory;
    }

    if ((read32(state.smmu, state.context) & 1) || !flushLatches()) {
        IOLog("T733 DPU surface: sctlr=%08x flush=%08x: not usable\n",
            read32(state.smmu, state.context), read32(state.mdp, state.control + 0x18));
        releaseInactiveTables();
        return kIOReturnUnsupported;
    }

    IOReturn result = allocateTables();
    if (result != kIOReturnSuccess) {
        releaseInactiveTables();
        return result;
    }

    // How memory is laid out for the decompressor (msm_mdss_setup_ubwc_dec_40, SC7280): as the GPU compresses.
    IOLog("T733 DPU surface: ubwc version=%08x static=%08x control=%08x prediction=%08x\n", read32(state.mdp, 0x58),
        read32(state.mdp, 0x144), read32(state.mdp, 0x150), read32(state.mdp, 0x154));
    write32(state.mdp, 0x144, 0x101e);
    write32(state.mdp, 0x150, 1);
    write32(state.mdp, 0x154, 0);

    // The early-map handoff enables translation while the identity-mapped
    // firmware framebuffer remains the current VIG0 source.
    IOLog("T733 DPU surface: enabling tables=%llx bytes=%llu firmware=%x\n",
        state.tablePhysical, state.tableBytes, state.firmwareAddress);
    write32(state.smmu, GlobalPage + 4 * state.bank, 0x0001f300);
    write32(state.smmu, GlobalPage + 0x800 + 4 * state.bank, 1);
    write32(state.smmu, state.context + 0x10, TranslationControl2);
    write32(state.smmu, state.context + 0x30, TranslationControl);
    write64(state.smmu, state.context + 0x20,
        state.tablePhysical | (static_cast<uint64_t>(state.bank + 1) << 48));
    write64(state.smmu, state.context + 0x28, static_cast<uint64_t>(state.bank + 1) << 48);
    write32(state.smmu, state.context + 0x38, 0x0000ff44);
    write32(state.smmu, state.context + 0x3c, 0);
    write32(state.smmu, state.context + 0x04, 0x00000103);
    write32(state.smmu, state.context + 0x58, FaultMask);

    result = synchronizeContext();
    if (result != kIOReturnSuccess) {
        releaseInactiveTables();
        state.failed = true;
        state.recoverableFailure = true;
        return result;
    }

    write32(state.smmu, state.context, ContextControl);
    __asm__ volatile("dsb sy" ::: "memory");
    state.contextEnabled = true;
    const uint32_t control = read32(state.smmu, state.context);
    if ((control & ~0x1000U) != (ContextControl & ~0x1000U) ||
        read64(state.smmu, state.context + 0x20) !=
            (state.tablePhysical | (static_cast<uint64_t>(state.bank + 1) << 48))) {
        (void)restoreBypassContext();
        releaseInactiveTables();
        state.failed = true;
        state.recoverableFailure = true;
        return kIOReturnIOError;
    }

    state.initialized = true;
    IOLog("T733 DPU surface: ready sctlr=%08x tcr=%08x ttbr0=%016llx actlr=%08x\n",
        control, read32(state.smmu, state.context + 0x30), read64(state.smmu, state.context + 0x20),
        read32(state.smmu, state.context + 4));

    return kIOReturnSuccess;
}

IOReturn mapBuffer(unsigned slot, OSObject *surface, IOMemoryDescriptor *memory,
    uint64_t stride, uint32_t width, uint32_t height, NativeDpuSurfaceTiming &timing) {
    const uint64_t began = mach_absolute_time();
    const uint64_t bytes = stride * height;
    uint64_t mappedBytes = (bytes + PageBytes - 1) & ~(PageBytes - 1);
    if (state.buffers[slot].memory || !surface || !memory || !bytes || mappedBytes > SurfaceBytes ||
        memory->getLength() < mappedBytes || stride > UINT16_MAX) {
        return kIOReturnBadArgument;
    }

    NativeDpuSurfaceBuffer &buffer = state.buffers[slot];
    surface->retain();
    memory->retain();
    buffer.surface = surface;
    buffer.memory = memory;
    buffer.stride = static_cast<uint32_t>(stride);

    IOReturn result = memory->prepare(kIODirectionOut);
    if (result != kIOReturnSuccess) {
        releaseBuffer(buffer);
        return result;
    }
    buffer.prepared = true;
    uint64_t tag = 0;
    const uint64_t compressed = compressedBytes(width, height);
    if (memory->getLength() >= compressed + sizeof(tag) &&
        memory->readBytes(compressed, &tag, sizeof(tag)) == sizeof(tag) && tag == CompressedTag) {
        buffer.metaBytes = compressedMetaBytes(height);
        buffer.stride = compressedStride(width);
        mappedBytes = compressed; // whole pages
    }
    native_legacy_surface_increment_use(surface);
    buffer.inUse = true;
    const uint64_t prepared = mach_absolute_time();
    timing.prepare = prepared - began;

    uint64_t *leaves = surfaceLeaves(slot);
    // A 16 KiB CPU page backs up to four 4 KiB DPU leaves. Reuse its cache
    // attributes only within this physical segment and this CPU page.
    for (uint64_t offset = 0; offset < mappedBytes;) {
        IOByteCount length = 0;
        const uint64_t physical = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        const uint64_t pageLeft = PAGE_SIZE - (physical & PAGE_MASK);
        const uint64_t run = length < pageLeft ? length : pageLeft;
        const uint64_t span = (run < mappedBytes - offset ? run : mappedBytes - offset) & ~(PageBytes - 1);
        if (!validPhysicalSpan(physical, span)) {
            bzero(leaves, SurfaceTablePages * PageBytes);
            releaseBuffer(buffer);
            return kIOReturnBadArgument;
        }
        const uint64_t descriptor = surfacePageDescriptor(physical);
        if (!descriptor) {
            bzero(leaves, SurfaceTablePages * PageBytes);
            releaseBuffer(buffer);
            return kIOReturnBadArgument;
        }
        if (!offset) {
            buffer.physical = physical;
        }
        for (uint64_t delta = 0; delta < span; delta += PageBytes) {
            uint64_t &leaf = leaves[(offset + delta) / PageBytes];
            if (leaf) {
                bzero(leaves, SurfaceTablePages * PageBytes);
                releaseBuffer(buffer);
                return kIOReturnBadArgument;
            }
            leaf = descriptor + delta;
        }
        offset += span;
    }
    const uint64_t pages = mach_absolute_time();
    timing.pages = pages - prepared;

    result = synchronizeContext();
    timing.tables = mach_absolute_time() - pages;

    return result;
}

// The DPU reads memory past the CPU's caches. A frame the GPU drew is in memory already; what the CPU drew (an app's launch
// picture, shown without composition) is partly still in its caches, and showed as short dashes at the end of the picture.
void cleanSurface(const NativeDpuSurfaceBuffer &buffer, uint64_t bytes) {
    const uint64_t began = mach_absolute_time();
    for (uint64_t offset = 0; offset < bytes; offset += PageBytes) {
        IOByteCount length = 0;
        const uint64_t physical = buffer.memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
        if (!physical || physical >= PhysicalLimit ||
            !pmap_valid_page(static_cast<ppnum_t>(physical >> PAGE_SHIFT))) {
            continue;
        }
        const uint64_t page = phystokv(physical);
        for (uint64_t line = page; line < page + PageBytes; line += 64) {
            __asm__ volatile("dc cvac, %0" :: "r"(line) : "memory");
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    static unsigned count;
    if (++count <= 4 || count % 256 == 0) {
        IOLog("T733 DPU surface: caches written back for %u frames, us=%llu\n", count,
            microseconds(mach_absolute_time() - began));
    }
}

IOReturn unmapBuffer(unsigned slot) {
    NativeDpuSurfaceBuffer &buffer = state.buffers[slot];
    if (!buffer.memory) {
        return kIOReturnSuccess;
    }

    uint64_t *leaves = surfaceLeaves(slot);
    bzero(leaves, SurfaceTablePages * PageBytes);
    const IOReturn result = synchronizeContext();
    if (result != kIOReturnSuccess) {
        return result;
    }

    return releaseBuffer(buffer);
}

void submitAddress(uint32_t address, uint32_t stride, uint32_t metaBytes = 0) {
    uint32_t outX = 0, outY = 0, outW = PanelWidth, outH = PanelHeight;
    zijin_display_viewport(&outX, &outY, &outW, &outH);
    const bool letterboxed = outX || outY || outW != PanelWidth || outH != PanelHeight;
    const uint32_t flushBits = state.pipeFlush | (letterboxed ? state.mixerFlush : 0);

    writePipes(address, stride, metaBytes);
    __asm__ volatile("dsb sy" ::: "memory");
    state.presentationLowerBound = mach_continuous_time();
    write32(state.mdp, state.control + 0x18, flushBits);
    __asm__ volatile("dsb sy" ::: "memory");
    (void)read32(state.mdp, state.control + 0x18);
    // After the write: a refresh whose interrupt came between the time and the write read clear bits, which were taken for this
    // picture's; the one before it was unmapped while the panel still read it.
    state.submittedTime = mach_continuous_time();
    state.pendingAddress = address;
    state.pendingFrame = read32(state.mdp, Interface + 0xac);
    state.pendingFault = false;
    state.pendingFaultNeedVblank = false;
    state.faultClearedTime = 0;
    state.faultClearedVblankSeq = 0;
    state.faultFrame = 0;
    state.waitBegan = mach_absolute_time();
    clock_interval_to_deadline(FlipMilliseconds, kMillisecondScale, &state.deadline);
}

}

static bool requested = false;

// The USB command `scanout`: the next frame goes to the DPU directly, without a restart.
extern "C" void t733_dpu_surface_request(void) {
    t733_dpu_capture_start();
    __atomic_store_n(&requested, true, __ATOMIC_RELEASE);
}

extern "C" bool t733_dpu_surface_enabled(void) {
    static unsigned enabled = 2;
    unsigned cur = __atomic_load_n(&enabled, __ATOMIC_ACQUIRE);
    if (cur == 2) {
        unsigned parsed = 0;
        PE_parse_boot_argn("t733-dpu-scanout", &parsed, sizeof(parsed));
        cur = parsed == 1 ? 1u : 0u;
        __atomic_store_n(&enabled, cur, __ATOMIC_RELEASE);
    }

    return cur == 1 || __atomic_load_n(&requested, __ATOMIC_ACQUIRE);
}

// While pictures go to the panel this way, the first one lights it and the last one taken away turns it off: the framebuffer family's own
// "on", said again after the last picture, would leave the panel lit for as long as the screen is locked.
extern "C" bool t733_dpu_surface_lights(void) {
    return t733_dpu_surface_enabled() && !state.failed;
}

extern "C" bool t733_dpu_surface_active(void) {
    return state.scanning >= 0;
}

extern "C" bool t733_dpu_surface_pending(void) {
    return state.operation != NoOperation;
}

extern "C" bool t733_dpu_surface_failed(void) {
    return state.failed;
}

extern "C" bool t733_dpu_surface_initialized(void) {
    return state.initialized;
}

// The panel refreshes itself from the firmware's autorefresh; INTF1's timing engine is off in command mode.
extern "C" bool t733_dpu_surface_timing_enabled(void) {
    return true;
}

extern "C" IOReturn t733_dpu_surface_begin(OSObject *surface,
    IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height,
    OSObject *fence, NativeAdrenoSurfaceRead *gpuRead, bool cpuDrawn) {
    zijin_display_wakes();
    if (!t733_dpu_surface_enabled()) {
        return kIOReturnUnsupported;
    }
    if (state.operation != NoOperation) {
        return kIOReturnBusy;
    }

    state.presentationValid = false;
    state.presentation = {};
    uint32_t canvasWidth, canvasHeight;
    zijin_canvas(&canvasWidth, &canvasHeight);
    if (width != canvasWidth || height != canvasHeight || stride < static_cast<uint64_t>(width) * 4 ||
        stride > SurfaceBytes / height || state.failed) {
        return state.failed ? kIOReturnNotResponding : kIOReturnBadArgument;
    }

    pendingTiming = {};
    state.presentBegan = mach_absolute_time();
    IOReturn result = initialize();
    if (result != kIOReturnSuccess) {
        return result;
    }
    pendingTiming.initialize = mach_absolute_time() - state.presentBegan;

    const unsigned next = state.scanning == 0 ? 1 : 0;
    result = mapBuffer(next, surface, memory, stride, width, height, pendingTiming);
    if (result != kIOReturnSuccess) {
        if (state.buffers[next].memory) {
            state.failed = true;
            state.recoverableFailure = true;
        }
        return result;
    }

    NativeDpuSurfaceBuffer &buffer = state.buffers[next];
    buffer.fence = fence;
    buffer.gpuRead = gpuRead;
    if (fence && buffer.inUse) {
        native_legacy_surface_decrement_use(buffer.surface);
        buffer.inUse = false;
    }

    if (cpuDrawn) {
        cleanSurface(buffer, stride * height);
    }

    state.pendingSlot = next;
    state.operation = SurfaceOperation;
    submitAddress(SurfaceIova + next * SurfaceBytes, buffer.stride, buffer.metaBytes);
    pendingTiming.frameBefore = state.pendingFrame;
    pendingTiming.submit = mach_absolute_time() - state.presentBegan;

    return kIOReturnSuccess;
}

// A flip or a restore waits for the panel's refresh: the panel must not go to sleep under it.
extern "C" bool zijin_display_busy(void) {
    return state.operation != NoOperation;
}

extern "C" IOReturn t733_dpu_surface_begin_restore(bool disableContext) {
    zijin_display_wakes();
    state.presentationValid = false;
    state.presentation = {};
    if (!state.initialized) {
        const IOReturn result = restoreBypassContext();
        if (result == kIOReturnSuccess) {
            releaseInactiveTables();
        }

        return result;
    }

    state.operation = FirmwareOperation;
    state.disableOnRestore = disableContext;
    submitAddress(state.firmwareAddress, state.firmwareStride);

    return kIOReturnSuccess;
}

// How long after the one before it each picture came to the screen, in the panel's refreshes: [1] is smooth, [0] came after a pause.
// submit: from there to the picture's hand-over, that is the time its drawing took; the USB command `display` says and clears it.
static struct { uint32_t after[7]; uint64_t last, drawing; } pace;

static uint32_t panelHz(void) {
    static uint32_t hz;
    if (!hz && (!PE_parse_boot_argn("sheng-vsync", &hz, sizeof(hz)) || !hz)) {
        hz = 60;
    }
    return hz;
}

static void paceCount(void) {
    const uint64_t now = mach_absolute_time();
    const uint64_t refresh = 1000000 / panelHz(), refreshes = (microseconds(now - pace.last) + refresh / 2) / refresh;
    if (refreshes < 7) {
        ++pace.after[refreshes ? refreshes : 1];
        pace.drawing += microseconds(state.presentBegan - pace.last);
    } else {
        ++pace.after[0];
    }
    pace.last = now;
}

extern "C" void t733_dpu_surface_pace(void) {
    uint32_t frames = 0, refreshes = 0;
    for (uint32_t i = 1; i < 7; ++i) {
        frames += pace.after[i];
        refreshes += pace.after[i] * i;
    }
    printf("T733 DPU pace: %u pictures at %u Hz; 1:%u 2:%u 3:%u 4:%u 5:%u 6:%u pauses:%u; drawing %llu us\n", frames,
        refreshes ? frames * panelHz() / refreshes : 0, pace.after[1], pace.after[2], pace.after[3], pace.after[4], pace.after[5],
        pace.after[6], pace.after[0], frames ? pace.drawing / frames : 0);
    bzero(pace.after, sizeof(pace.after));
    pace.drawing = 0;
}

static IOReturn observeSurface(const NativeDpuVblankSample *sample) {
    if (state.operation == NoOperation) {
        return kIOReturnSuccess;
    }
    if (sample && sample->observationBegan < state.submittedTime) {
        return kIOReturnNotReady;
    }

    const uint64_t began = mach_absolute_time();
    const uint64_t observationBegan = sample ? sample->observationBegan : mach_continuous_time();
    const uint32_t flush = sample ? sample->flush : read32(state.mdp, state.control + 0x18);
    const uint32_t frame = sample ? sample->frameCount : read32(state.mdp, Interface + 0xac);
    const uint32_t fault = read32(state.smmu, state.context + 0x58) & FaultMask;
    if (state.operation == SurfaceOperation && fault) {
        const uint64_t far = read64(state.smmu, state.context + 0x60);
        const uint32_t syn = read32(state.smmu, state.context + 0x68);
        static unsigned faults;
        const bool repeated = state.pendingFault;
        const bool expired = mach_absolute_time() >= state.deadline;
        if (repeated || expired || ++faults <= 16 || faults % 1024 == 0) {
            IOLog("T733 DPU surface: fault %u=%08x far=%016llx syn=%08x scan=%d pending=%u addr=%x frame=%u repeat=%u\n",
                faults, fault, far, syn, state.scanning, state.pendingSlot, state.pendingAddress, frame, repeated ? 1u : 0u);
        }
        write32(state.smmu, state.context + 0x58, fault);
        __asm__ volatile("dsb sy" ::: "memory");
        if (repeated || expired) {
            state.failed = true;
            state.recoverableFailure = true;
            state.presentationValid = false;
            return kIOReturnIOError;
        }
        // First fault on this flip: retain both mappings and fences, wait for a fresh
        // refresh/vblank confirmation within the existing 80 ms deadline before declaring success.
        state.pendingFault = true;
        state.pendingFaultNeedVblank = state.command && (sample != nullptr || zijin_panel_signal);
        state.faultClearedTime = mach_continuous_time();
        state.faultClearedVblankSeq = sample ? sample->sequence : 0;
        state.faultFrame = frame;
        pendingTiming.poll += mach_absolute_time() - began;
        return kIOReturnNotReady;
    }
    uint64_t refreshTicks = 0;
    if (state.operation == SurfaceOperation && state.pendingFault && state.command && !state.pendingFaultNeedVblank) {
        nanoseconds_to_absolutetime(1000000000ULL / panelHz(), &refreshTicks);
    }
    const bool faultWait = state.operation == SurfaceOperation && state.pendingFault &&
        ((state.pendingFaultNeedVblank &&
          (!sample || sample->observationBegan < state.faultClearedTime ||
           (state.faultClearedVblankSeq && sample->sequence <= state.faultClearedVblankSeq))) ||
         (state.command && !state.pendingFaultNeedVblank &&
          observationBegan < state.faultClearedTime + refreshTicks) ||
         (!state.command && frame == state.faultFrame));
    // Latched: the flush bits are clear and, where the timing engine runs, a frame has begun since.
    if (flush || (!state.command && frame == state.pendingFrame) || faultWait) {
        if (flush) {
            state.presentationLowerBound = observationBegan;
        }
        pendingTiming.poll += mach_absolute_time() - began;
        if (mach_absolute_time() < state.deadline) {
            return kIOReturnNotReady;
        }

        IOLog("T733 DPU surface: flip timeout addr=%x flush=%08x before=%u frame=%u line=%u faulted=%u\n",
            state.pendingAddress, flush, state.pendingFrame, frame,
            read32(state.mdp, Interface + 0xb0), state.pendingFault ? 1u : 0u);
        state.failed = true;
        state.recoverableFailure = (state.operation == SurfaceOperation);
        state.presentationValid = false;
        return kIOReturnTimeout;
    }

    if (state.operation == SurfaceOperation) {
        const NativeDpuPresentation presentation = {
            state.presentationLowerBound, sample ? sample->continuousTime : mach_continuous_time(),
            state.submittedTime, frame, sample ? NativeDpuPresentationVblank : NativeDpuPresentationPolled
        };
        pendingTiming.wait = began - state.waitBegan;
        pendingTiming.frameAfter = frame;
        const int previous = state.scanning;
        state.scanning = static_cast<int>(state.pendingSlot);
        state.operation = NoOperation;
        state.pendingFault = false;
        state.pendingFaultNeedVblank = false;
        if (previous >= 0) {
            const IOReturn result = unmapBuffer(static_cast<unsigned>(previous));
            if (result != kIOReturnSuccess) {
                state.failed = true;
                state.recoverableFailure = false;
                state.presentationValid = false;
                return result;
            }
        }
        state.recoverableFailure = false;
        state.retryInFlight = false;
        state.presentation = presentation;
        state.presentationValid = true;
        pendingTiming.release = mach_absolute_time() - began;
        pendingTiming.total = mach_absolute_time() - state.presentBegan;
        pendingTiming.poll += mach_absolute_time() - began;

        ++state.sequence;
        paceCount();
        t733_display_set_power(true);
        if (logPresentTiming(state.sequence)) {
            IOLog("T733 DPU surface: flip=%llu iova=%x stride=%u meta=%u frame=%u previous=%d asynchronous=1\n",
                state.sequence, state.pendingAddress, state.buffers[state.scanning].stride, state.buffers[state.scanning].metaBytes, frame, previous);
            IOLog("T733 DPU surface: us total=%llu submit=%llu poll=%llu init=%llu prepare=%llu pages=%llu tables=%llu wait=%llu release=%llu frames=%u,%u\n",
                microseconds(pendingTiming.total), microseconds(pendingTiming.submit), microseconds(pendingTiming.poll),
                microseconds(pendingTiming.initialize), microseconds(pendingTiming.prepare), microseconds(pendingTiming.pages),
                microseconds(pendingTiming.tables), microseconds(pendingTiming.wait),
                microseconds(pendingTiming.release), pendingTiming.frameBefore, pendingTiming.frameAfter);
        }

        return kIOReturnSuccess;
    }

    if (state.disableOnRestore) {
        const IOReturn result = restoreBypassContext();
        if (result != kIOReturnSuccess) {
            state.failed = true;
            state.recoverableFailure = false;
            return result;
        }
    }

    state.scanning = -1;
    state.operation = NoOperation;
    state.pendingFault = false;
    state.pendingFaultNeedVblank = false;
    for (unsigned slot = 0; slot < SurfaceCount; ++slot) {
        const IOReturn result = state.disableOnRestore ? releaseBuffer(state.buffers[slot]) : unmapBuffer(slot);
        if (result != kIOReturnSuccess) {
            state.failed = true;
            state.recoverableFailure = false;
            return result;
        }
    }
    t733_display_set_power(false);
    IOLog("T733 DPU surface: firmware restored addr=%x frame=%u\n",
        state.firmwareAddress, read32(state.mdp, Interface + 0xac));

    if (state.disableOnRestore) {
        state.initialized = false;
        releaseInactiveTables();
    }

    return kIOReturnSuccess;
}

extern "C" bool t733_dpu_surface_prepare_recovery(void) {
    if (!state.failed || !state.recoverableFailure || state.retryInFlight) {
        return false;
    }
    if (state.initialized || state.contextEnabled || state.tablesPrepared || state.tableMemory ||
        state.smmu || state.mdp || state.operation != NoOperation || state.scanning >= 0) {
        return false;
    }
    for (const NativeDpuSurfaceBuffer &buffer : state.buffers) {
        if (buffer.memory || buffer.surface || buffer.prepared || buffer.fence || buffer.gpuRead) {
            return false;
        }
    }
    state.failed = false;
    state.recoverableFailure = false;
    state.retryInFlight = true;
    IOLog("T733 DPU surface: recovery armed for one DPU re-initialization\n");
    return true;
}

extern "C" IOReturn t733_dpu_surface_poll(void) {
    return observeSurface(nullptr);
}

extern "C" IOReturn t733_dpu_surface_vblank(const NativeDpuVblankSample *sample) {
    if (!sample) {
        return kIOReturnBadArgument;
    }

    return observeSurface(sample);
}

extern "C" bool t733_dpu_surface_take_presentation(NativeDpuPresentation *result) {
    if (!result) {
        return false;
    }

    *result = {};
    if (!state.presentationValid) {
        return false;
    }

    *result = state.presentation;
    state.presentation = {};
    state.presentationValid = false;
    return true;
}

extern "C" NativeDpuTraceState t733_dpu_surface_trace_state(OSObject *surface,
    IOMemoryDescriptor *memory) {
    NativeDpuTraceState trace = {0, state.scanning,
        state.operation == SurfaceOperation ? int32_t(state.pendingSlot) : -1};
    for (const NativeDpuSurfaceBuffer &buffer : state.buffers) {
        if (buffer.prepared && buffer.surface == surface && buffer.memory == memory) {
            trace.physical = buffer.physical;
            break;
        }
    }
    return trace;
}

extern "C" vm_offset_t ml_io_map_unmappable(vm_offset_t physical, vm_size_t bytes, unsigned int flags);
extern "C" void ml_io_unmap(vm_offset_t address, vm_size_t bytes);

// The picture on the screen, every scale-th pixel of every scale-th line, as RGB bytes (the USB commands `shot`, `burst`).
// stale: how many 64-byte lines of it memory has otherwise than the CPU's caches: what a reader that does not ask them shows wrongly.
extern "C" int t733_dpu_surface_shot(uint8_t *rgb, uint32_t scale, uint32_t *stale) {
    static uint32_t row[2048];
    uint32_t width, height;
    zijin_canvas(&width, &height);
    IOMemoryDescriptor *memory = nullptr;
    uint32_t stride = 0;
    for (unsigned attempt = 0; attempt < 100 && !memory; ++attempt) {
        const int scanning = state.scanning;
        if (scanning >= 0 && state.operation == NoOperation && state.buffers[scanning].prepared) {
            stride = state.buffers[scanning].stride;
            memory = state.buffers[scanning].memory;
            memory->retain();
        } else {
            IOSleep(1);
        }
    }
    if (!memory) {
        return kIOReturnNotReady;
    }
    IOReturn result = memory->prepare(kIODirectionOut);
    if (result == kIOReturnSuccess) {
        if (stale) {
            uint32_t lines = 0, first = 0, last = 0;
            for (uint64_t offset = 0; offset < uint64_t(stride) * height; offset += PAGE_SIZE) {
                IOByteCount length = 0;
                const uint64_t physical = memory->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
                const vm_offset_t view = physical ? ml_io_map_unmappable(physical, PAGE_SIZE, VM_WIMG_WCOMB) : 0;
                if (!view) {
                    break;
                }
                static uint8_t page[16384], cached[16384];
                memcpy(page, reinterpret_cast<const void *>(view), PAGE_SIZE);
                memory->readBytes(offset, cached, PAGE_SIZE);
                ml_io_unmap(view, PAGE_SIZE);
                for (uint32_t line = 0; line < PAGE_SIZE; line += 64) {
                    if (memcmp(page + line, cached + line, 64)) {
                        last = uint32_t((offset + line) / stride);
                        first = lines++ ? first : last;
                    }
                }
            }
            *stale = lines;
            if (lines) {
                printf("T733 DPU surface: %u stale lines, rows %u to %u\n", lines, first, last);
            }
        }
        for (uint32_t y = 0; y < height / scale; ++y) {
            memory->readBytes(uint64_t(y) * scale * stride, row, width * 4);
            for (uint32_t x = 0; x < width / scale; ++x) {
                const uint32_t pixel = row[x * scale];
                *rgb++ = uint8_t(pixel >> 16);
                *rgb++ = uint8_t(pixel >> 8);
                *rgb++ = uint8_t(pixel);
            }
        }
        memory->complete(kIODirectionOut);
    }
    memory->release();
    return result;
}
