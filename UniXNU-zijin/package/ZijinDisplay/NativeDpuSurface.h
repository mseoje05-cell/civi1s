// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOReturn.h>
#include <stdint.h>

class IOMemoryDescriptor;
class OSObject;
struct NativeAdrenoSurfaceRead;
struct NativeDpuVblankSample;

enum : uint32_t {
    NativeDpuPresentationPolled = 1,
    NativeDpuPresentationVblank = 2
};

// NativeDpuPresentation describes the CTL flush observed for one IOSurface.
// Both endpoints use mach_continuous_time. The upper endpoint is the first
// observation of a completed flush and advancing frame counter, before buffer
// reclamation. The display family pairs this value with its retained swap ID.
struct NativeDpuPresentation {
    uint64_t lowerBound; // A time before submission or a read of pending flush.
    uint64_t upperBound; // The software presentation estimate, not a hardware latch.
    uint64_t submittedTime; // A sample just after the CTL0 flush write.
    uint32_t frameCount;
    uint32_t source;
};

// NativeDpuTraceState contains identities already retained by the display
// slots. The display gate reads it without walking memory or reading MMIO.
struct NativeDpuTraceState {
    uint64_t physical;
    int32_t scanning;
    int32_t pending;
};

extern "C" NativeDpuTraceState t733_dpu_surface_trace_state(OSObject *, IOMemoryDescriptor *);

// The t733-dpu-scanout=1 boot argument enables the IOSurface scanout backend.
extern "C" bool t733_dpu_surface_enabled(void);

// The caller serializes all operations on the display work loop. Producer
// completion precedes begin. Success transfers the active IOSurfaceFence
// reference and the GPU read reservation to this module, then arms VIG0's
// address/CTL0 flush. The caller clears both transferred references before
// leaving the gate. A null fence uses a separate IOSurface use count. The
// descriptor and surface remain retained until hardware stops scanning them.
// cpuDrawn: no GPU work was writing the surface; the CPU's caches are written
// back first.
extern "C" IOReturn t733_dpu_surface_begin(OSObject *surface,
    IOMemoryDescriptor *memory, uint64_t stride, uint32_t width, uint32_t height,
    OSObject *fence, NativeAdrenoSurfaceRead *gpuRead, bool cpuDrawn);

// Poll performs one hardware observation. NotReady retains both buffers while
// the flush or next frame is pending. Success releases the replaced buffer and
// permits the display family to complete its request. Errors retain resources
// until a firmware restore confirms the hardware no longer scans them.
extern "C" IOReturn t733_dpu_surface_poll(void);

// The display work loop supplies the acknowledged vblank's flush and frame
// observation. A sample older than the current submission leaves it pending.
extern "C" IOReturn t733_dpu_surface_vblank(const NativeDpuVblankSample *sample);

// The display gate consumes each successful surface presentation once. A
// restore, failed operation or subsequent begin clears an unconsumed result.
extern "C" bool t733_dpu_surface_take_presentation(NativeDpuPresentation *result);

// Begin restore replaces any pending surface switch with the retained firmware
// framebuffer. Poll confirms that switch before releasing surfaces or fences.
// disableContext also restores CB4's bypass state and releases its tables.
extern "C" IOReturn t733_dpu_surface_begin_restore(bool disableContext);

// After a clean firmware restore of a recoverable surface failure, arm one
// DPU re-initialization attempt (cleared once a healthy frame latches).
extern "C" bool t733_dpu_surface_prepare_recovery(void);

// Canvas dimensions and active panel viewport (fullscreen by default, or
// centered aspect-preserving letterbox when canvas-aspect=1).
extern "C" void zijin_canvas(uint32_t *width, uint32_t *height);
extern "C" void zijin_display_viewport(uint32_t *outX, uint32_t *outY, uint32_t *outW, uint32_t *outH);

extern "C" bool t733_dpu_surface_active(void);
extern "C" bool t733_dpu_surface_pending(void);
extern "C" bool t733_dpu_surface_failed(void);
extern "C" bool t733_dpu_surface_initialized(void);
extern "C" bool t733_dpu_surface_timing_enabled(void);
