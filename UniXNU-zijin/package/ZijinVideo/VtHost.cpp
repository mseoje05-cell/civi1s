// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The host half of VideoToolbox's paravirtualized decoder, in the guest's own kernel: what a Mac running an Apple virtual machine
// answers, played over the phone's video processor as a stateful V4L2 decoder device (IrisMedia.cpp). From UniXNU/QcomIris's file of
// this name, without its encoder, VP9 and AV1, and for the guest half in iPadOS 17.7.11 (21H461), read in its shared cache:
// version 3 of the exchange (6 in iPadOS 27), Dfub's list under ,ui+ (not ,uu+), and a big sample in several dfrm (flag 0x10).
// VtParavirt.cpp is the transport (Apple's AppleVideoToolboxParavirtualizationDriver user client) and hands every message here:
//   decs   the decoder list: H.264 and HEVC. The guest registers each as "paravirtualized:<CMClassImplementationID>" (rating 400,
//          above its software ones).
//   +dec   a decoder instance (,cod the codec type, ,cid the ID): answered with ,err ,ver ,hin.
//   dset dcop dsup   properties: taken; the supported list (dsup) names UsingHardwareAcceleratedVideoDecoder alone, which dcop
//          answers true.
//   dsta   the session's format (,fds an ImageDescription with avcC or hvcC): a device session is opened, its OUTPUT queue set
//          up and streaming; the guest is told the pixel buffers it should allocate (Dpba, 420v of the coded size) before the
//          answer. What the device cannot decode (outside its frame sizes, not 4:2:0) is refused here, and VideoToolbox
//          takes its software decoder instead: refused later, frame by frame, it would not.
//   dfrm   a frame (,frm its ID, ,sbf the sample buffer): its NAL units, from length-prefixed to Annex B (the parameter sets
//          before the first), kept for the worker, which puts it in a free OUTPUT buffer with the frame ID as its timestamp;
//          answered at once, asynchronous (,inf 1).
//   dfin   answered by the worker once the frames given so far are handed over (at most two seconds later): a codec keeps
//          frames back (the codec holds even a lone IDR), so the decoder is drained (V4L2_DEC_CMD_STOP, until a LAST buffer
//          or EOS) and started again (V4L2_DEC_CMD_START); dinv tears the V4L2 session down; -dec forgets the instance.
// Nothing here waits, on the guest's thread, for anything the guest must answer first: VideoToolboxParavirtualizationSupport
// holds its lock across the whole send (selector 3), so a wait there for a Dbuf reply the guest cannot send would hang both.
// The session's worker thread takes the device's events: SOURCE_CHANGE sets the CAPTURE queue up (G_FMT, REQBUFS, every
// buffer queued, STREAMON); each decoded CAPTURE buffer asks the guest for a pixel buffer (Dbuf, the host's request; the guest's
// reply carries the pixel buffer's UUID and its IOSurface), copies the NV12 into that IOSurface, hands it over (Demt) and queues
// the CAPTURE buffer again.
//
// The IOSurface arrives as an ID. An IOSurfaceRootUserClient the kernel opens for the guest process looks it up (the process's
// own refuses surfaces it already holds; an IOUserClient2022's 2022 externalMethod; selector 4, IOSurface.framework's
// IOSurfaceClientLookup: a 0xc68-byte lock result whose fields IOSurfaceClientGet* read, at the client object's offsets less
// 0x70), which maps it into that process and reports where and how its planes lie; the copy goes through that mapping. The
// client is the session's: a lookup of a surface it already holds is refused, and the guest's pool hands the same few surfaces
// out again and again, so what each lookup found is kept by surface ID (the client's reference keeps the surface, and so its
// ID, alive), and closing the client at the session's end gives every reference and mapping back. A surface another process made
// (WebKit's) is found through a send right made by the process's own client (selectors 0x23, 0x22), as IOSurfaceLookupFromMachPort does.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <kern/thread.h>
#include <stdarg.h>
#include "VtWire.h"
#include "IrisMedia.h"
#include "VideoDevice.h"
#include <pexpert/pexpert.h>

using namespace vtwire;

extern "C" {

int proc_selfpid(void);
ipc_space_t get_task_ipcspace(task_t task);
kern_return_t mach_port_deallocate(ipc_space_t space, mach_port_name_t name);

// For the boot log: sessions made, frames given, frames emitted, errors; the last error's stage and value.
volatile uint32_t vt_host_sessions, vt_host_frames_in, vt_host_frames_out, vt_host_errors;
volatile uint32_t vt_host_frames_dropped;   // handed over as dropped (frame thinning), no pixels
volatile uint32_t vt_host_frames_skipped;   // of those, never given to the device (a temporal layer above the kept ones)
volatile uint32_t vt_host_error_stage;
volatile int32_t vt_host_error_value;
volatile uint32_t vt_host_replies, vt_host_unknown, vt_host_last_unknown;
// The host's last diagnostic lines, a ring of 64 (the kernel's message buffer turns over too fast to keep them).
char vt_host_trace[64][112];
volatile uint32_t vt_host_trace_count;
}

extern "C" { int zijin_vt_direct = -1; }    /* directMode() */

namespace {

void trace(const char *format, ...) __attribute__((format(printf, 1, 2)));
void trace(const char *format, ...) {
    const uint32_t n = __atomic_fetch_add(&vt_host_trace_count, 1, __ATOMIC_RELAXED);
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(vt_host_trace[n % 64], sizeof vt_host_trace[0], format, arguments);
    va_end(arguments);
}

// Every line the host writes to the kernel's message buffer is kept in the ring too: the buffer is gone at a reset, and the
// system log does not hold kernel messages of this kind.
#define IOLog(...) (trace(__VA_ARGS__), IOLog(__VA_ARGS__))

void failed(uint32_t stage, int32_t value) {
    vt_host_errors = vt_host_errors + 1;
    vt_host_error_stage = stage;
    vt_host_error_value = value;
    if (vt_host_errors < 40) IOLog("video: vt: stage %u failed: %d\n", stage, value);
}

// --- V4L2 over IrisMedia.cpp (64-bit Linux layouts) ----------------------------------------------------------------------------
enum : uint32_t {
    IocGFmt = 4, IocSFmt = 5, IocReqbufs = 8, IocQuerybuf = 9, IocQbuf = 15, IocStreamon = 18, IocStreamoff = 19,
    IocSParm = 22, IocGCtrl = 27, IocSCtrl = 28,
    IocEnumFramesizes = 74, IocEncoderCmd = 77, IocSubscribeEvent = 90, IocDecoderCmd = 96,
    TypeCaptureMplane = 9, TypeOutputMplane = 10, MemoryUserPtr = 2,
    EventEos = 2, EventSourceChange = 5,
    BufFlagKeyframe = 0x8, BufFlagLast = 0x00100000, BufFlagError = 0x40,
    CidMinBuffersForCapture = 0x00980927,
    CidVideoGopSize = 0x009909cb, CidVideoBitrate = 0x009909cf, CidForceKeyFrame = 0x009909e5,
    CidH264EntropyMode = 0x00990a65, CidH264Profile = 0x00990a6b, CidHevcProfile = 0x00990b67,
    CidDecDisplayDelay = 0x00990b8d, CidDecDisplayDelayEnable = 0x00990b8e,   // V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY(_ENABLE)
    DecCmdStart = 0, DecCmdStop = 1, EncCmdStart = 0, EncCmdStop = 1,
    MediaEvtError = 0, MediaEvtDqbuf = 1, MediaEvtEvent = 2,
};
struct V4l2Buffer {   // struct v4l2_buffer, then one struct v4l2_plane
    uint32_t index, type, bytesused, flags, field, pad0;
    int64_t sec, usec;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    uint64_t m;
    uint32_t length, reserved2, request_fd, pad1;
    struct { uint32_t bytesused, length; uint64_t m; uint32_t data_offset, reserved[11]; } plane;
};
static_assert(sizeof(V4l2Buffer) == 88 + 64, "v4l2_buffer + v4l2_plane");
struct V4l2Format {   // struct v4l2_format with v4l2_pix_format_mplane
    uint32_t type, pad;
    uint32_t width, height, pixelformat, field, colorspace;
    struct { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; } planes[8];
    uint8_t num_planes, flags, ycbcr, quantization, xfer, reserved[7];
    uint8_t rest[200 - 192];
};
static_assert(sizeof(V4l2Format) == 208, "v4l2_format");

constexpr unsigned OutputBuffers = 4, MaxCaptureBuffers = 32, MaxInputs = 4096, MaxEncodeFrames = 32;
constexpr uint32_t MaxGuestMessage = 16384;
// CAPTURE buffers queued at once: what the firmware asks for, but not fewer than the first nor more than the second (a 4K picture is
// 12.5 MB, in direct mode of the player's memory).
constexpr unsigned FewestCaptures = 6, MostCaptures = 20;
// Synchronous dfrms waiting for their frame (the guest sends the next only once one is answered: one at a time per thread).
constexpr unsigned MaxSyncReplies = 8;
// Asynchronous frames given and not handed over before a dfrm's reply waits (Apple's host: at most 3 in flight).
constexpr unsigned AsyncInFlight = 3;
constexpr uint32_t AsyncDemtMs = 2000;
constexpr uint32_t IdleCloseMs = 1000;   // workerMain: the lock screen's player opens a new session every 3 s or so
constexpr uint32_t GoesOnIdleCloseMs = 5000;   // workerMain: trial idle release for frame-by-frame dfin players when replayable
constexpr uint32_t FinishMs = 2000;   // a dfin with no frame coming out for this long drops what is left (answerFinish)
// Device sessions held at once (makeRoom). The lock screen's player starts a session for every clip and lets the old ones go
// only much later; each held a 4K decoder on the host (one of the reference decoder's eight) and, copying, 14 CAPTURE buffers of 26.7 MB in
// the guest -- five of them left VideoToolbox no memory for pixel buffers, its Dbuf answers stopped, no session's frames came
// out and none went quiet enough to be closed. A new session closes the least recently fed other
// one with every frame handed over once SoftDeviceSessions are open and that one has had no frame for EvictIdleMs, or whatever
// its age once HardDeviceSessions are (makeRoom); a session closed so starts again at its next sync sample, or from the frames
// since its last (MaxReplay).
constexpr unsigned SoftDeviceSessions = 2, HardDeviceSessions = 2;
// Little sessions may be more: with the firmware's own memory one of 1080p takes 100 to 200 MB, one of 4K up to 600.
constexpr unsigned SoftLightDeviceSessions = 4, HardLightDeviceSessions = 5;
constexpr uint64_t LightSessionPixelBudget = 8ULL * 1000 * 1000;

void sessionLimits(uint64_t activePixels, unsigned &softCap, unsigned &hardCap) {
    const bool light = activePixels <= LightSessionPixelBudget;
    softCap = light ? SoftLightDeviceSessions : SoftDeviceSessions;
    hardCap = light ? HardLightDeviceSessions : HardDeviceSessions;
}
constexpr uint32_t EvictIdleMs = 500;
// A session let go is drained first (its last frames, which the codec keeps for reordering till the stream ends, handed over with
// pixels): for at most EvictDrainMs, and only one with at most EvictFrames still to hand over. The player gives no dfin till much
// later, and these frames kept every session from counting as done: eight open, the aerials' pool surfaces 1.22 GB (11-04).
constexpr uint32_t EvictDrainMs = 500;
// A session given nothing for IdleDrainMs with frames still inside the codec is drained (workerMain): the codec keeps the last
// few back for reordering till more come, and the lock screen's player reads a clip in at once and lets the session go once it
// has what it waited for -- a frame handed over after that ended the session inside the Demt, under the decoder's lock, and its
// VTDecompressionSessionInvalidate took that lock again: os_unfair_lock_recursive_abort (11-04 on the reference device, v6). After the
// drain the device goes on (DEC_CMD_START) from the next frame, a few frames flagged ERROR (handed over dropped).
// IdleDrainMs, EvictDrainMs and MaxBacklog are for display order only (a device without the display delay control: the codec,
// a device without the control): in decode order every frame comes out as soon as decoded and a synchronous player waits for each (dfrm).
constexpr uint32_t IdleDrainMs = 200;
constexpr unsigned EvictFrames = 16;
// Frames waiting for an OUTPUT buffer (queueFrame): past MaxBacklog the session is behind (its worker waiting on the guest, the
// device slower than the stream) and sheds one more temporal layer (keptLayer), at most every ShedMs -- never a frame another
// refers to: the aerials' clips have one sync sample, their first frame, and a stretch dropped up to the next one was the rest
// of the clip black (11-04 on the reference device).
constexpr unsigned MaxBacklog = 32;
// The frames since the last sync sample kept to start a session let go again from (queueFrame): the next clip's session, opened
// ahead with its first frame, then let go for a third -- the clip's one sync sample gone with it, the clip was black (11-04).
constexpr unsigned MaxReplay = 16;
constexpr uint32_t MaxReplayBytes = 16 << 20;
constexpr uint32_t ShedMs = 500;
constexpr uint32_t DbufPauseMs = 500;
// vt-max-fps=N selects an explicit delivery limit. Sessions otherwise deliver
// decoded frames at the stream's rate. Reference pictures remain in the decoder.
constexpr unsigned FrameTimes = 256;   // frames given to the device and not yet out: OUTPUT + the codec's delay + CAPTURE
constexpr uint32_t OutputBytes = 2u << 20;   // of parameter sets, at most

// --- IOSurface, through the guest process's own IOSurfaceRootUserClient ----------------------------------------------------
struct SurfaceView {
    uint64_t base = 0, size = 0;
    uint32_t id = 0, format = 0, planes = 0;
    struct { uint64_t width, height, offset, bytesPerRow; } plane[2] = {};
};
constexpr uint32_t LockResultBytes = 0xc68;
constexpr uint32_t WireVersion = 3;    // of 21H461's guest half
constexpr uint32_t FlagMore = 0x10;    // a message whose sample goes on in the next

IOService *surfaceRoot() {
    static IOService *root;
    if (!root) {
        // by class: iPadOS names the service IOCoreSurfaceRoot, macOS leaves it the class's name
        OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
        IOService *found = matching ? IOService::waitForMatchingService(matching, 1000000000ULL) : nullptr;
        OSSafeReleaseNULL(matching);
        if (found && !OSCompareAndSwapPtr(nullptr, found, &root)) found->release();
    }
    return root;
}

// An IOSurfaceRootUserClient of the kernel's own for the guest process `task`, as IOSurface.framework opens one (type 0): the
// process's own client already holds the surfaces it made, and answers a lookup of one with kIOReturnBadArgument (the framework
// asks the kernel only for surfaces it does not know), while a second client of the same task looks any of them up.
IOUserClient *openSurfaceClient(task_t task) {
    IOService *root = surfaceRoot();
    if (!root) return nullptr;
    IOUserClient *client = nullptr;
    const IOReturn r = root->newUserClient(task, task, 0, nullptr, &client);
    trace("surface client: %#x %s", r, client ? client->getMetaClass()->getClassName() : "none");
    if (r != kIOReturnSuccess) { OSSafeReleaseNULL(client); return nullptr; }
    return client;
}

// IOSurface.framework's selectors and traps (IOSurfaceRootUserClient; the same in 21H461).
enum : uint32_t { SurfaceLookup = 4, SurfaceLookupFromPort = 0x22, SurfaceCreatePort = 0x23,
                  SurfaceTrapRelease = 4, SurfaceTrapDestroyMap = 5 };

IOReturn surfaceMethod(IOUserClient *client, uint32_t selector, const uint64_t *input, uint32_t inputCount, uint64_t *output,
                       uint32_t outputCount, void *structure, uint32_t structureSize) {
    IOExternalMethodArguments arguments = {};
    arguments.version = kIOExternalMethodArgumentsCurrentVersion;
    arguments.selector = selector;
    arguments.scalarInput = input;
    arguments.scalarInputCount = inputCount;
    arguments.scalarOutput = output;
    arguments.scalarOutputCount = outputCount;
    arguments.structureOutput = structure;
    arguments.structureOutputSize = structureSize;
    // IOSurfaceRootUserClient is an IOUserClient2022, whose legacy externalMethod panics; a client the kernel opened itself has
    // not been through is_io_service_open_extended, which tells callExternalMethod so, hence the 2022 method, directly.
    IOUserClient2022 *client2022 = OSDynamicCast(IOUserClient2022, client);
    return client2022 ? client2022->externalMethod(selector, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&arguments))
                      : client->callExternalMethod(selector, &arguments);
}

// The IOSurfaceRootUserClient the process `pid` opened itself (IOSurface.framework's), retained: the one that holds the surfaces
// the process was given by another (a frame to encode comes from the app, through XPC), which IOSurfaceRoot lets a client look
// up only when the client knows the surface already, it is global, or the client's task made it.
IOUserClient *processSurfaceClient(int pid) {
    IOService *root = surfaceRoot();
    OSIterator *clients = root ? root->getClientIterator() : nullptr;
    if (!clients) return nullptr;
    char prefix[24];
    snprintf(prefix, sizeof prefix, "pid %d,", pid);
    IOUserClient *found = nullptr;
    while (OSObject *object = clients->getNextObject()) {
        IOUserClient *client = OSDynamicCast(IOUserClient, object);
        OSString *creator = client ? OSDynamicCast(OSString, client->getProperty(kIOUserClientCreatorKey)) : nullptr;
        if (creator && !strncmp(creator->getCStringNoCopy(), prefix, strlen(prefix))) {
            found = client;
            found->retain();
            break;
        }
    }
    clients->release();
    return found;
}

IOReturn surfaceTrap(IOUserClient *client, uint32_t index, uint32_t id) {
    IOService *target = nullptr;
    IOExternalTrap *trap = client ? client->getTargetAndTrapForIndex(&target, index) : nullptr;
    if (!trap || !target || !trap->func) return kIOReturnUnsupported;
    IOTrap func = trap->func;
    return (target->*func)(reinterpret_cast<void *>(uintptr_t(id)), nullptr, nullptr, nullptr, nullptr, nullptr);
}

void releaseSurface(IOUserClient *client, uint32_t id) {
    if (client && id) {
        // IOSurfaceClientRelease in 21H461: IOConnectTrap1(4, id), then IOConnectTrap1(5, id).
        IOReturn r = surfaceTrap(client, SurfaceTrapRelease, id);
        if (r == kIOReturnSuccess) r = surfaceTrap(client, SurfaceTrapDestroyMap, id);
        if (r != kIOReturnSuccess) failed(43, r);
    }
}

bool lookupSurface(IOUserClient *client, uint32_t id, SurfaceView &view, IOUserClient *holder = nullptr,
                   IOReturn *outStatus = nullptr) {
    uint8_t *result = static_cast<uint8_t *>(IOMallocZero(LockResultBytes));
    if (!result) { if (outStatus) *outStatus = kIOReturnNoMemory; return false; }
    IOReturn status;
    if (holder) {
        // A surface this process was given: a send right to it made by the client that holds it, in the process (whose thread
        // this is), and looked up through that, as IOSurfaceLookupFromMachPort does; the right is the process's to drop.
        const uint64_t create[2] = {id, 0};
        uint64_t port = 0;
        status = surfaceMethod(holder, SurfaceCreatePort, create, 2, &port, 1, nullptr, 0);
        if (status == kIOReturnSuccess) {
            status = surfaceMethod(client, SurfaceLookupFromPort, &port, 1, nullptr, 0, result, LockResultBytes);
            mach_port_deallocate(get_task_ipcspace(current_task()), mach_port_name_t(port));
        } else {
            failed(42, status);
        }
    } else {
        const uint64_t input = id;
        status = surfaceMethod(client, SurfaceLookup, &input, 1, nullptr, 0, result, LockResultBytes);
    }
    if (outStatus) *outStatus = status;
    bool good = status == kIOReturnSuccess;
    if (good) {
        auto u64 = [&](uint32_t at) { uint64_t v; memcpy(&v, result + at, 8); return v; };
        auto u32 = [&](uint32_t at) { uint32_t v; memcpy(&v, result + at, 4); return v; };
        view.base = u64(0x00);
        view.id = u32(0x18);
        view.size = u64(0x20);
        view.format = u32(0x48);
        view.planes = u32(0x58);
        for (uint32_t p = 0; p < 2 && p < view.planes; ++p) {
            const uint32_t at = 0x88 + p * 0x98;
            view.plane[p] = {u64(at), u64(at + 0x08), u64(at + 0x18), u64(at + 0x20)};
        }
        good = view.id == id && view.base && view.size && view.planes == 2;
        if (!good) {
            failed(40, int32_t(view.planes));
            IOLog("video: vt lookup %u bad: fmt %c%c%c%c planes %u base %#llx size %#llx\n", id,
                  char(view.format >> 24), char(view.format >> 16), char(view.format >> 8), char(view.format),
                  view.planes, view.base, view.size);
            releaseSurface(client, id);
        }
    } else if (holder || status != kIOReturnNotPermitted) {
        failed(41, status);
    }
    trace("lookup %u: %#x planes %u base %#llx size %#llx", id, status, view.planes, view.base, view.size);
    IOFree(result, LockResultBytes);
    return good;
}


// --- Sessions ---------------------------------------------------------------------------------------------------------------
struct Client;

// A buffer of a queue: memory of ours, or a surface of the guest's, the device reads or writes in place (USERPTR).
struct Mapped {
    uint64_t length = 0;
    IOBufferMemoryDescriptor *buffer = nullptr;
    uint8_t *bytes = nullptr;
    bool queued = false;
    // A CAPTURE buffer that is one of the guest's pool surfaces (Session::direct): its pages in the guest process, wired; the
    // pixel buffer's UUID, which the frame decoded into it is handed over (Demt) with.
    IOMemoryDescriptor *memory = nullptr;
    uint32_t surfaceId = 0;
    uint8_t uuid[16] = {};
};

struct Event {
    uint32_t kind, type, index, bytesused, offset, flags;
    int64_t sec;
};

struct Session {
    Session *next = nullptr;
    Client *client = nullptr;
    uint8_t uuid[16] = {};
    uint32_t codec = 0, width = 0, height = 0;
    bool encoder = false;
    uint32_t nalLength = 4;
    // Temporal layers (hvcC's numTemporalLayers; 0 unknown, 1 none). The lock screen's aerials are five: TID 0-1 are 30 of the
    // 240 frames a second, and no frame of a lower layer refers to a higher one (any sub-layer cut is a stream), so the layers
    // above the ones that make about 30 a second are never given to the device: neither decoded nor copied (Z0).
    uint8_t temporalLayers = 0;
    int64_t lastInputUs = INT64_MIN, minStepUs = INT64_MAX;   // the frame period, the least step between two inputs' times
    unsigned steps = 0;
    bool skipLogged = false;
    uint8_t *parameterSets = nullptr;
    uint32_t parameterSetsSize = 0, parameterSetsCapacity = 0;
    ~Session() {
        if (parameterSets) IOFree(parameterSets, parameterSetsCapacity);
        if (pieces.bytes) IOFree(pieces.bytes, pieces.capacity);
    }
    bool parametersSent = false;

    unsigned device = ~0u;
    uint32_t v4l2 = 0;
    bool open = false, outputStreaming = false, captureStreaming = false, fast = false;
    Mapped output[OutputBuffers];
    Mapped capture[MaxCaptureBuffers];
    unsigned captureCount = 0;
    uint32_t captureWidth = 0, captureHeight = 0, captureStride = 0;
    bool tenBit = false;        // by the hvcC: the guest's pixel buffers are x420
    bool captureP010 = false;   // by the device: x420's samples, not 420v's
    // P3: the CAPTURE buffers are the guest's own pool surfaces, taken ahead with Dbuf (which the guest answers from the pool,
    // whatever the frame), the device decoding into them in place: a decoded frame goes over with its buffer's UUID, no copy,
    // and the slot takes another surface; a frame thinned out keeps its surface. Unused ones go back with Dfub. Only where the
    // surface's planes lie as the device's single-plane layout has them (the luma rows the device pads to, the chroma right
    // after): Dpba asks for ExtendedPixelsBottom up to the padded height.
    bool direct = false;
    uint32_t extendBottom = 0;   // the ExtendedPixelsBottom the last Dpba asked for
    uint64_t surfaceAllocSize = 0;   // minimum IOSurfaceAllocSize requested for direct-mode tail padding

    IOLock *lock = nullptr;
    // Frames given (dfrm) and not yet in an OUTPUT buffer: Annex B, IOMalloc'd.
    // The frames sent and not yet given to the device. MaxInputs, not 128: the lock screen's video player sends 100-200 frames at
    // once when a session starts; refused at 128 (-12911), VideoToolbox opened another session without invalidating the first, every
    // few seconds, and each kept a 4K hardware decoder and its buffers on the host (500 MB apiece) until the host ran out of memory.
    struct Input { int64_t frame; uint8_t *bytes; uint32_t size, capacity; int64_t ptsUs; uint8_t tid; } inputs[MaxInputs];
    // The presentation times (microseconds, -1 unknown) of the frames given to the device, by frame % FrameTimes; and that of the
    // last frame handed over with pixels (INT64_MIN: none yet).
    struct FrameTime { int64_t frame = -1, ptsUs = -1; } frameTimes[FrameTimes];
    int64_t lastShownUs = INT64_MIN;
    uint32_t deliveryLimitFps = 0;
    unsigned inputHead = 0, inputTail = 0;
    // An outstanding dfin/ecfr: its request(s), answered when pendingFrames is 0 or at finishDeadline.
    struct FinishNode {
        uint64_t request = 0;
        FinishNode *next = nullptr;
    };
    static constexpr unsigned InlineExtraFinishes = 16;
    bool finishWanted = false, draining = false;
    uint64_t finishRequest = 0;
    uint64_t extraFinishRequests[InlineExtraFinishes] = {};
    unsigned extraFinishCount = 0;
    FinishNode *extraFinishOverflowHead = nullptr;
    FinishNode *extraFinishOverflowTail = nullptr;
    uint64_t finishDeadline = 0;
    uint32_t pendingAtDeadline = 0;   // pendingFrames when finishDeadline was last set: fewer since, the deadline moves on
    static constexpr unsigned MaxSessionEvents = 256;
    Event events[MaxSessionEvents];
    unsigned eventHead = 0, eventTail = 0;
    bool stopping = false, workerRunning = false;
    // The device session let go while VideoToolbox's lives on (workerMain): the dsta that started it, to start it again with.
    // goesOn: given frames again after a dfin. A player that waits for each frame so (FFmpeg: dfrm, dfin, dfrm, ...) has not come
    // to its stream's end.
    bool idleClosed = false, finished = false, goesOn = false;
    // evict: makeRoom (or a device error) asks the worker to let the device session go as when idle; resync: frames are
    // dropped until a sync sample, which (re)starts the device session if it was let go.
    bool evict = false, resync = false;
    uint64_t evictDrainUntil = 0;   // evicted with frames inside the codec: drained first, till then (evictNow)
    bool idleDrained = false;   // drained for having been given nothing for IdleDrainMs, since the last frame given
    // Decode order (the device's display delay 0, set at startSession): a frame out for every one given, as soon as it is
    // decoded -- what Apple's host does. Only then is a synchronous dfrm answered after its frame's Demt (syncReplies); in
    // display order the device keeps frames back till later ones come, and a player waiting on each would wait for ever.
    bool decodeOrder = false;
    // demt: its Demt's request, sent from the guest's message thread (not waited for there): the dfrm answered when the Demt is.
    // async: an asynchronous dfrm's, held while AsyncInFlight frames are out (releaseAsync), not tied to its frame.
    struct SyncReply { int64_t frame; uint64_t request, demt; bool async; } syncReplies[MaxSyncReplies];
    unsigned syncReplyCount = 0;
    // Demts of asynchronous frames sent and not yet answered by the guest (request, when sent): out still, as VideoToolbox sees
    // it (its queue behind). One unanswered for AsyncDemtMs no longer counts (an answer lost must not hold the player for ever).
    struct SentDemt { uint64_t request, at; } sentDemts[32];
    unsigned sentDemtCount = 0;
    bool dflLogged = false;
    // For the life log at its end (logEnd): frames given to the device, handed over with pixels, handed over dropped; when the
    // last went out with pixels.
    // A sample that comes in several dfrm, till its last (21H461 cuts one into pieces of 2 MB).
    struct { uint8_t *bytes; uint32_t size, capacity; int64_t frame; int32_t flags; } pieces = {};
    uint32_t statIn = 0, statOut = 0, statDropped = 0;
    uint64_t lastOutAt = 0;
    uint8_t shed = 0;          // temporal layers given up below keptLayer's own choice because the session fell behind
    uint64_t shedAfter = 0;    // the next shedding not before this (mach_absolute_time)
    uint64_t resumeAfter = 0;   // a start again the device refused: the next try not before this (mach_absolute_time)
    uint64_t dbufPauseUntil = 0;   // emitFrame: no Dbuf before this, after one went unanswered
    uint8_t *startMessage = nullptr;
    uint32_t startSize = 0;
    // The frames given to the device since the last sync sample (Annex B, no parameter sets), while MaxReplay and MaxReplayBytes
    // hold them all (replayable): a session let go with these behind it starts again from them, at any frame (queueFrame).
    struct Saved { int64_t frame; uint8_t *bytes; uint32_t size; int64_t ptsUs; uint8_t tid; } replay[MaxReplay];
    unsigned replayCount = 0;
    uint32_t replaySize = 0;
    bool replayable = false;
    uint64_t lastInputAt = 0;   // mach_absolute_time of the last dfrm queued
    thread_t worker = nullptr;
    uint32_t pendingFrames = 0;
    // The frames given and not yet handed over, by ID: at dfin's deadline each gets a Demt with an error, or VideoToolbox would
    // wait for it forever.
    int64_t outstanding[MaxInputs];
    unsigned outstandingCount = 0;

    // The session's IOSurfaceRootUserClient (opened at its first pixel buffer) and the surfaces it looked up, by ID.
    IOUserClient *surfaces = nullptr;
    IOUserClient *holder = nullptr;   // the process's own client (surfaces another process made)
    IOLock *surfaceLock = nullptr;
    struct { uint32_t id; SurfaceView view; uint32_t refs; } known[48];
    unsigned knownCount = 0;

    // Encoder state: VPU aligned NV12 geometry, guest-set properties, in-flight source frames, and parameter sets.
    uint32_t encCodedWidth = 0, encCodedHeight = 0;
    uint32_t encStride = 0, encScanline = 0, encInputBytes = 0;
    uint32_t encBitrate = 8000000, encFps = 30, encGop = 0, encGopSec = 0, encProfile = 4;
    bool encCabac = true, encIntraOnly = false, encFailed = false;
    int32_t finishError = 0;
    int64_t encOutputFrame[OutputBuffers] = {};
    struct Frame {
        int64_t frame = INT64_MIN;
        uint8_t uuid[16] = {};
        uint8_t pts[24] = {}, duration[24] = {};
        SurfaceView view = {};
        bool fed = false, forceKey = false, intraOnly = false;
    } frames[MaxEncodeFrames];
    uint32_t frameSurfaceIds[MaxEncodeFrames] = {};
    uint32_t encSurfaceInUse = 0;
    unsigned frameHead = 0, frameTail = 0;
    uint8_t vps[256] = {}, sps[256] = {}, pps[256] = {};
    uint32_t vpsSize = 0, spsSize = 0, ppsSize = 0;
    bool describedToGuest = false;

    // The host's own requests to the guest (Dbuf, Demt) and the guest's replies to them.
    uint64_t nextHostRequest = 100;
    uint64_t awaitedRequest = 0;
    bool replied = false;
    int32_t replyError = 0;
    bool replyHasUuid = false;
    uint8_t replyUuid[16] = {};
    bool replyHasSurface = false;
    SurfaceView replySurface;
};

struct Client {
    void *transport;
    bool (*send)(void *transport, const uint8_t *bytes, uint32_t size);
    task_t task;
    int pid;
    IOLock *lock;
    // The sessions list, against the guest's replies (vt_host_message), which come on another guest thread than its
    // requests and take no `lock` (a dinv holds that while its worker waits): a -dec freed the session a reply had found.
    IOLock *listLock;
    Session *sessions;
};

// Every session the device's events may name, by V4L2 session ID.
IOLock *gTableLock;
Session *gTable[32];

void registerSession(Session *s) {
    IOLockLock(gTableLock);
    for (Session *&slot : gTable) if (!slot) { slot = s; break; }
    IOLockUnlock(gTableLock);
}
void unregisterSession(Session *s) {
    IOLockLock(gTableLock);
    for (Session *&slot : gTable) if (slot == s) slot = nullptr;
    IOLockUnlock(gTableLock);
}

// The device's events (with its lock held): copied into their session's ring.
void mediaSink(void *context, const uint8_t *event, uint32_t size) {
    const unsigned device = unsigned(uintptr_t(context));
    if (size < 8) return;
    uint32_t kind, session;
    memcpy(&kind, event, 4);
    memcpy(&session, event + 4, 4);
    Event e = {kind, 0, 0, 0, 0, 0, 0};
    if (kind == MediaEvtDqbuf && size >= 8 + sizeof(V4l2Buffer)) {
        V4l2Buffer b;
        memcpy(&b, event + 8, 88);
        memcpy(&b.plane, event + 8 + 88, sizeof b.plane);
        e.type = b.type; e.index = b.index; e.bytesused = b.plane.bytesused; e.offset = b.plane.data_offset;
        e.flags = b.flags; e.sec = b.sec;
    } else if (kind == MediaEvtEvent && size >= 12) {
        memcpy(&e.type, event + 8, 4);
    }
    IOLockLock(gTableLock);
    for (Session *s : gTable) {
        if (!s || !s->open || s->device != device || s->v4l2 != session) continue;
        IOLockLock(s->lock);
        if (s->eventHead - s->eventTail < Session::MaxSessionEvents) s->events[s->eventHead++ % Session::MaxSessionEvents] = e;
        IOLockWakeup(s->lock, &s->events, false);
        IOLockUnlock(s->lock);
    }
    IOLockUnlock(gTableLock);
}

unsigned decoderDevice() {
    static bool sinkSet;
    if (!iris_media_is_up(IrisMediaDecoder)) return ~0u;
    if (!sinkSet) {
        sinkSet = true;
        iris_media_set_sink(IrisMediaDecoder, mediaSink, reinterpret_cast<void *>(uintptr_t(IrisMediaDecoder)));
    }
    return IrisMediaDecoder;
}

bool encoderOffered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-enc", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}

unsigned encoderDevice() {
    static bool sinkSet;
    if (!encoderOffered() || !iris_media_is_up(IrisMediaEncoder)) return ~0u;
    if (!sinkSet) {
        sinkSet = true;
        iris_media_set_sink(IrisMediaEncoder, mediaSink, reinterpret_cast<void *>(uintptr_t(IrisMediaEncoder)));
    }
    return IrisMediaEncoder;
}

bool findKnownSurface(Session *s, uint32_t id, SurfaceView &view) {
    for (unsigned i = 0; i < s->knownCount; ++i) {
        if (s->known[i].id == id) {
            view = s->known[i].view;
            if (i + 1 < s->knownCount) {
                const auto hit = s->known[i];
                memmove(&s->known[i], &s->known[i + 1], (s->knownCount - 1 - i) * sizeof s->known[0]);
                s->known[s->knownCount - 1] = hit;
            }
            return true;
        }
    }
    return false;
}

void rememberSurface(Session *s, uint32_t id, const SurfaceView &view, uint32_t initialRefs = 0) {
    constexpr unsigned cap = sizeof s->known / sizeof s->known[0];
    static_assert(MaxCaptureBuffers < cap, "known surface cache must exceed MaxCaptureBuffers");
    static_assert(MaxEncodeFrames + 1 < cap, "known surface cache must exceed MaxEncodeFrames + 1");
    if (s->knownCount >= cap) {
        unsigned victim = 0;
        for (; victim < s->knownCount; ++victim) {
            const uint32_t cand = s->known[victim].id;
            bool busy = s->known[victim].refs != 0;
            if (!busy && s->encoder) {
                busy = __atomic_load_n(&s->encSurfaceInUse, __ATOMIC_ACQUIRE) == cand;
                for (unsigned f = 0; f < MaxEncodeFrames && !busy; ++f)
                    busy = __atomic_load_n(&s->frameSurfaceIds[f], __ATOMIC_ACQUIRE) == cand;
            } else if (!busy) {
                for (unsigned c = 0; c < MaxCaptureBuffers && !busy; ++c)
                    busy = __atomic_load_n(&s->capture[c].surfaceId, __ATOMIC_ACQUIRE) == cand;
            }
            if (!busy) break;
        }
        if (victim < s->knownCount) {
            releaseSurface(s->surfaces, s->known[victim].id);
            memmove(&s->known[victim], &s->known[victim + 1], (s->knownCount - 1 - victim) * sizeof s->known[0]);
            --s->knownCount;
        }
    }
    if (s->knownCount < cap) s->known[s->knownCount++] = {id, view, initialRefs};
    else releaseSurface(s->surfaces, id);
}

void releaseEncoderSurface(Session *s, uint32_t id) {
    if (!s || !id) return;
    IOLockLock(s->surfaceLock);
    for (unsigned i = 0; i < s->knownCount; ++i) {
        if (s->known[i].id != id) continue;
        if (s->known[i].refs) --s->known[i].refs;
        if (!s->known[i].refs && s->surfaces) {
            releaseSurface(s->surfaces, id);
            memmove(&s->known[i], &s->known[i + 1], (s->knownCount - 1 - i) * sizeof s->known[0]);
            --s->knownCount;
        }
        break;
    }
    IOLockUnlock(s->surfaceLock);
}

int ioctl(Session *s, uint32_t code, void *payload, uint32_t out, uint32_t in) {
    return iris_media_ioctl(s->device, s->v4l2, code, payload, out, in);
}

void unmapBuffer(Session *s, Mapped &m) {
    if (m.buffer) { m.buffer->complete(); m.buffer->release(); }
    if (m.memory) { m.memory->complete(); m.memory->release(); }
    __atomic_store_n(&m.surfaceId, 0u, __ATOMIC_RELEASE);
    m = Mapped();
}

// Buffer `index` of the queue (after REQBUFS with USERPTR): as long as the device says (QUERYBUF's plane length, the queue's
// sizeimage, which a USERPTR buffer must give exactly), wired.
// Pageable kernel memory that prepare() wires: the wiring waits for the pageout daemon to reclaim and compress pages where few are
// free. A wired allocation (inTaskWithOptions without kIOMemoryPageable) does not: at the lock screen, with 20-50 MB free, every
// 4K buffer (13 MB capture, 6.6 MB bitstream) came back null, and VideoToolbox fell back to software decoding.
bool mapBuffer(Session *s, uint32_t type, uint32_t index, Mapped &m) {
    V4l2Buffer b = {};
    b.index = index; b.type = type; b.memory = MemoryUserPtr; b.length = 1;
    int r = ioctl(s, IocQuerybuf, &b, sizeof b, sizeof b);
    if (r || !b.plane.length) { failed(10, r ? r : -1); return false; }
    m.length = b.plane.length;
    m.buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable),
                                                           m.length, 16384);
    if (!m.buffer || m.buffer->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(m.buffer); failed(11, int32_t(m.length)); return false; }
    m.bytes = static_cast<uint8_t *>(m.buffer->getBytesNoCopy());
    return true;
}

// QBUF of a buffer of ours: the v4l2_buffer names it by its kernel address (the device only echoes it) and its memory goes along.
int queueBuffer(Session *s, V4l2Buffer &b, const Mapped &m) {
    b.memory = MemoryUserPtr;
    b.length = 1;
    b.plane.m = uint64_t(uintptr_t(m.bytes));
    b.plane.length = uint32_t(m.length);
    return iris_media_qbuf(s->device, s->v4l2, &b, m.buffer ? static_cast<IOMemoryDescriptor *>(m.buffer) : m.memory);
}

// The parameter sets of an avcC or hvcC, as Annex B, and the NAL length size.
bool parameterSets(Session *s, const ImageDescription &d) {
    s->temporalLayers = 0;
    Atom ext;
    const uint8_t start[4] = {0, 0, 0, 1};
    s->parameterSetsSize = 0;
    auto add = [&](const uint8_t *nal, uint32_t n) {
        if (s->parameterSetsSize > OutputBytes - 4 || n > OutputBytes - 4 - s->parameterSetsSize) return false;
        const uint32_t required = s->parameterSetsSize + 4 + n;
        if (required > s->parameterSetsCapacity) {
            uint32_t capacity = s->parameterSetsCapacity ? s->parameterSetsCapacity : 512;
            while (capacity < required) capacity = capacity > OutputBytes / 2 ? OutputBytes : capacity * 2;
            uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
            if (!bytes) return false;
            if (s->parameterSetsSize) memcpy(bytes, s->parameterSets, s->parameterSetsSize);
            if (s->parameterSets) IOFree(s->parameterSets, s->parameterSetsCapacity);
            s->parameterSets = bytes;
            s->parameterSetsCapacity = capacity;
        }
        memcpy(s->parameterSets + s->parameterSetsSize, start, 4);
        memcpy(s->parameterSets + s->parameterSetsSize + 4, nal, n);
        s->parameterSetsSize += 4 + n;
        return true;
    };
    if (find(d.extensions, d.extensionsSize, cc("avcC"), ext)) {
        const uint8_t *p = ext.body, *end = ext.body + ext.size;
        if (ext.size < 7) return false;
        s->nalLength = (p[4] & 3) + 1;
        unsigned count = p[5] & 0x1f;
        p += 6;
        for (int set = 0; set < 2; ++set) {
            for (unsigned i = 0; i < count; ++i) {
                if (end - p < 2) return false;
                const uint32_t n = be16(p);
                if (uint32_t(end - p) < 2 + n || !add(p + 2, n)) return false;
                p += 2 + n;
            }
            if (set == 0) { if (p >= end) return false; count = *p++; }
        }
        return true;
    }
    if (find(d.extensions, d.extensionsSize, cc("hvcC"), ext)) {
        const uint8_t *p = ext.body, *end = ext.body + ext.size;
        if (ext.size < 23) return false;
        s->nalLength = (p[21] & 3) + 1;
        s->tenBit = (p[17] & 7) != 0;
        s->temporalLayers = (p[21] >> 3) & 7;
        const unsigned arrays = p[22];
        p += 23;
        for (unsigned a = 0; a < arrays; ++a) {
            if (end - p < 3) return false;
            const unsigned count = be16(p + 1);
            p += 3;
            for (unsigned i = 0; i < count; ++i) {
                if (end - p < 2) return false;
                const uint32_t n = be16(p);
                if (uint32_t(end - p) < 2 + n || !add(p + 2, n)) return false;
                p += 2 + n;
            }
        }
        return true;
    }
    return false;
}

// --- Messages to the guest -----------------------------------------------------------------------------------------------
bool sendToGuest(Client *c, const Writer &w, const uint8_t *buffer) {
    if (!w.ok()) { failed(20, int32_t(w.size())); return false; }
    vt_host_replies = vt_host_replies + 1;
    return c->send(c->transport, buffer, w.size());
}

void replyStatus(Client *c, const Header &h, int32_t error) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof buffer);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), error);
    sendToGuest(c, w, buffer);
}

// A request of the host's (Dbuf, Demt) and the guest's reply to it (up to two seconds).
bool hostRequest(Session *s, Writer &w, const uint8_t *buffer, uint64_t request) {
    IOLockLock(s->lock);
    s->awaitedRequest = request;
    s->replied = false;
    s->replyHasUuid = false;
    s->replyHasSurface = false;
    IOLockUnlock(s->lock);
    if (!sendToGuest(s->client, w, buffer)) return false;
    IOLockLock(s->lock);
    AbsoluteTime deadline;
    clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
    while (!s->replied && !s->stopping && !s->evict)
        if (IOLockSleepDeadline(s->lock, &s->replied, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    const bool replied = s->replied;
    s->awaitedRequest = 0;
    IOLockUnlock(s->lock);
    if (!replied) failed(30, int32_t(request));
    return replied;
}

// --- P3: the guest's pool surfaces as CAPTURE buffers --------------------------------------------------------------------
void pixelBufferAttributes(Session *s);

// vt-direct=0: never (the pixel buffers as before P3 too, copied into); =2: P3's pixel buffers, copied into.
// (Also the third word of the USB command "video STEP DIRECT"; it counts from the next session on.)
int directMode() {
    if (zijin_vt_direct < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-direct", &value, sizeof value);
        zijin_vt_direct = value;
    }
    return zijin_vt_direct;
}
bool directAllowed() { return directMode() == 1; }
bool directLayout() { return directMode() != 0; }

// Whether a pool surface lies as the device's CAPTURE layout does: one plane of `length` bytes from the luma's first byte, the
// chroma at captureStride rows times captureHeight after it, both planes captureStride a row, page aligned.
bool surfaceFits(const Session *s, const SurfaceView &v, uint64_t length) {
    const bool format = s->captureP010 ? v.format == cc("x420") || v.format == cc("xf20")
                                       : v.format == 875704438 || v.format == 875704422;   // 420v, 420f
    return format && v.planes == 2 && v.plane[0].bytesPerRow == s->captureStride && v.plane[1].bytesPerRow == s->captureStride &&
           v.plane[1].offset == v.plane[0].offset + uint64_t(s->captureStride) * s->captureHeight &&
           v.plane[0].offset + length <= v.size && !((v.base + v.plane[0].offset) & 4095) && !(length & 4095);
}

// Dfub: the guest's pending pixel buffers `uuids` (taken with Dbuf, never handed over) back to its pool.
void forgetSurfaces(Session *s, const uint8_t (*uuids)[16], unsigned count) {
    if (!count) return;
    uint8_t message[64 + 16 * MaxCaptureBuffers];
    Writer w(message, sizeof message);
    w.header(cc("Dfub"), FlagHostRequest, s->uuid, __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED));
    w.uuids(cc(",ui+"), uuids[0], count);
    sendToGuest(s->client, w, message);
}

// A pool surface for CAPTURE slot `index` (its length already the device's): Dbuf, the layout checked, its pages wired. False, the surface given back, when it does not fit or anything fails.
bool takeSurface(Session *s, unsigned index) {
    Mapped &m = s->capture[index];
    uint8_t message[128];
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer w(message, sizeof message);
    w.header(cc("Dbuf"), FlagHostRequest, s->uuid, request);
    w.s64(cc(",frm"), 0);   // the guest answers from the pool whatever the frame (VTDecoderSessionCreatePixelBufferWithOptions)
    const bool replied = hostRequest(s, w, message, request);
    if (!replied || s->replyError || !s->replyHasSurface) {
        if (replied && !s->replyError && s->replyHasUuid) forgetSurfaces(s, &s->replyUuid, 1);
        failed(80, s->replyError);
        return false;
    }
    const SurfaceView view = s->replySurface;
    uint8_t uuid[16];
    memcpy(uuid, s->replyUuid, 16);
    if (!surfaceFits(s, view, m.length)) {
        static uint32_t told;
        if (told++ < 4)
            IOLog("video: vt %u surf %c%c%c%c %u %llu/%llu %llu/%llu %llu %#llx !fit %ux%u %u %llu\n", s->v4l2, char(view.format >> 24), char(view.format >> 16),
                  char(view.format >> 8), char(view.format), view.planes, view.plane[0].offset, view.plane[1].offset,
                  view.plane[0].bytesPerRow, view.plane[1].bytesPerRow, view.size, view.base, s->captureWidth, s->captureHeight,
                  s->captureStride, m.length);
        forgetSurfaces(s, &uuid, 1);
        return false;
    }
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(view.base + view.plane[0].offset, m.length,
                                                                       kIODirectionInOut, s->client->task);
    __atomic_store_n(&m.surfaceId, view.id, __ATOMIC_RELEASE);
    if (!memory || memory->prepare() != kIOReturnSuccess) {
        __atomic_store_n(&m.surfaceId, 0u, __ATOMIC_RELEASE);
        OSSafeReleaseNULL(memory);
        failed(81, 0);
        forgetSurfaces(s, &uuid, 1);
        return false;
    }
    m.memory = memory;
    // The device writes the pages by DMA, past the guest's caches: whatever lines of them the guest holds dirty (the pool's own
    // clearing, an earlier frame's reader) go to memory now, before the device's frame would be overwritten by their eviction.
    video_flush(memory, m.length);
    m.bytes = reinterpret_cast<uint8_t *>(uintptr_t(view.base + view.plane[0].offset));   // echoed by the device, never read here
    memcpy(m.uuid, uuid, 16);
    return true;
}

// Slot `index` without its surface (handed over, or going back): unwired.
void dropSurface(Mapped &m) {
    if (m.memory) { m.memory->complete(); m.memory->release(); m.memory = nullptr; }
    __atomic_store_n(&m.surfaceId, 0u, __ATOMIC_RELEASE);
    m.bytes = nullptr;
}

// Every surface the slots still hold, back to the guest's pool (the session's end).
void giveSurfacesBack(Session *s) {
    uint8_t uuids[MaxCaptureBuffers][16];
    unsigned count = 0;
    for (unsigned i = 0; i < s->captureCount; ++i)
        if (s->capture[i].memory) memcpy(uuids[count++], s->capture[i].uuid, 16);
    forgetSurfaces(s, uuids, count);
}

// The CAPTURE slots in direct mode: each with a pool surface, queued. Slot 0 decides: a surface that does not fit (or none)
// leaves the session copying into buffers of its own.
bool setUpDirect(Session *s) {
    // (x420 buffers for a stream of 8 bits, or the other way: its headers contradict each other.)
    if (!directAllowed() || s->captureP010 != s->tenBit) return false;
    const uint32_t extend = s->captureHeight > s->height ? s->captureHeight - s->height : 0;
    V4l2Buffer b0 = {};
    b0.index = 0; b0.type = TypeCaptureMplane; b0.memory = MemoryUserPtr; b0.length = 1;
    const int r0 = ioctl(s, IocQuerybuf, &b0, sizeof b0, sizeof b0);
    if (r0 || !b0.plane.length) { failed(10, r0 ? r0 : -1); return false; }
    const uint64_t needAlloc = 4096ULL + uint64_t(b0.plane.length);
    if (extend != s->extendBottom || needAlloc > s->surfaceAllocSize) {
        IOLog("video: vt %u pixel buffers again: bottom %u (was %u), alloc %llu (was %llu)\n",
              s->v4l2, extend, s->extendBottom,
              static_cast<unsigned long long>(needAlloc),
              static_cast<unsigned long long>(s->surfaceAllocSize));
        s->extendBottom = extend;
        s->surfaceAllocSize = needAlloc;
        pixelBufferAttributes(s);
    }
    for (unsigned i = 0; i < s->captureCount; ++i) {
        V4l2Buffer b = {};
        if (i == 0) {
            b = b0;
        } else {
            b.index = i; b.type = TypeCaptureMplane; b.memory = MemoryUserPtr; b.length = 1;
            const int r = ioctl(s, IocQuerybuf, &b, sizeof b, sizeof b);
            if (r || !b.plane.length) { failed(10, r ? r : -1); return false; }
        }
        Mapped &m = s->capture[i];
        m.length = b.plane.length;
        if (!takeSurface(s, i)) {
            if (i == 0) return false;
            giveSurfacesBack(s);
            for (unsigned j = 0; j < i; ++j) dropSurface(s->capture[j]);
            return false;
        }
    }
    s->direct = true;
    IOLog("video: vt %u direct, %u surfaces\n", s->v4l2, s->captureCount);
    return true;
}

// --- The worker: the device's events ---------------------------------------------------------------------------------------
bool setUpCapture(Session *s) {
    V4l2Format f = {};
    f.type = TypeCaptureMplane;
    int r = ioctl(s, IocGFmt, &f, sizeof f, sizeof f);
    if (r) { failed(50, r); return false; }
    s->captureWidth = f.width;
    s->captureHeight = f.height;
    s->captureStride = f.planes[0].bytesperline ? f.planes[0].bytesperline : f.width;
    s->captureP010 = f.pixelformat == cc("010P");
    uint32_t control[2] = {CidMinBuffersForCapture, 0};
    unsigned count = ioctl(s, IocGCtrl, control, sizeof control, sizeof control) ? 8 : control[1];
    count = count < FewestCaptures ? FewestCaptures : count > MostCaptures ? MostCaptures : count;
    uint32_t request[5] = {count, TypeCaptureMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || !request[0]) { failed(51, r); return false; }
    // The device says how many it would like; the ones above `count' are never queued, never given memory.
    s->captureCount = request[0] < count ? request[0] : count;
    const bool direct = setUpDirect(s);
    for (unsigned i = 0; i < s->captureCount; ++i) {
        if (!direct && !mapBuffer(s, TypeCaptureMplane, i, s->capture[i])) return false;
        V4l2Buffer b = {};
        b.index = i; b.type = TypeCaptureMplane;
        r = queueBuffer(s, b, s->capture[i]);
        if (r) { failed(52, r); return false; }
        s->capture[i].queued = true;
    }
    uint32_t type = TypeCaptureMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(53, r); return false; }
    s->captureStreaming = true;
    IOLog("video: vt: capture %ux%u stride %u, %u buffers%s\n", s->captureWidth, s->captureHeight, s->captureStride, s->captureCount,
          direct ? ", the guest's own" : ", copied from");
    return true;
}

void copyFrame(Session *s, const Mapped &from, const SurfaceView &to) {
    // Wired and mapped for this frame only: the pool frees a surface it no longer needs, and one the kernel still wired (kept
    // from frame to frame) took the player down when it did.
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(to.base, to.size, kIODirectionInOut, s->client->task);
    if (!memory || memory->prepare() != kIOReturnSuccess) { OSSafeReleaseNULL(memory); failed(60, 0); return; }
    IOMemoryMap *map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere);
    uint8_t *surface = map ? reinterpret_cast<uint8_t *>(map->getVirtualAddress()) : nullptr;
    if (!surface) failed(61, 0);
    if (surface) {
        const uint32_t samples = s->captureWidth < to.plane[0].width ? s->captureWidth : uint32_t(to.plane[0].width);
        const uint32_t height = s->captureHeight < to.plane[0].height ? s->captureHeight : uint32_t(to.plane[0].height);
        const uint8_t *luma = from.bytes, *chroma = from.bytes + uint64_t(s->captureStride) * s->captureHeight;
        const uint32_t chromaRows = (height + 1) / 2 < to.plane[1].height ? (height + 1) / 2 : uint32_t(to.plane[1].height);
        auto rows = [&](unsigned plane, const uint8_t *in, uint32_t count) {
            const uint64_t stride = to.plane[plane].bytesPerRow, width = uint64_t(samples) << s->captureP010;
            uint8_t *out = surface + to.plane[plane].offset;
            for (uint32_t y = 0; y < count; ++y) memcpy(out + y * stride, in + uint64_t(y) * s->captureStride, width < stride ? width : stride);
        };
        rows(0, luma, height);
        rows(1, chroma, chromaRows);
    }
    OSSafeReleaseNULL(map);
    memory->complete();
    memory->release();
}

void handOverDropped(Session *s, int64_t frame, bool wait = true);
bool syncFrame(Session *s, int64_t frame);
bool sendDemt(Session *s, Writer &e, const uint8_t *message, uint64_t request, int64_t frame, bool sync, bool wait = true);

// Returns whether the slot's pool surface went with the frame (direct): the slot then needs another.
bool emitFrame(Session *s, unsigned index, int64_t frame, uint32_t bytesused) {
    Mapped &buffer = s->capture[index];
    uint8_t message[256];
    const Session::FrameTime &time = s->frameTimes[uint64_t(frame) % FrameTimes];
    const int64_t pts = time.frame == frame ? time.ptsUs : -1;
    if (s->deliveryLimitFps && bytesused && pts >= 0) {
        const int64_t intervalUs = 1000000 / s->deliveryLimitFps;
        if (s->lastShownUs != INT64_MIN && pts >= s->lastShownUs && pts - s->lastShownUs < intervalUs) {
            handOverDropped(s, frame);
            return false;
        }
        s->lastShownUs = pts;
    }
    if (s->direct) {
        // Decoded in place: the surface goes as it is, once no line the guest's caches hold of it (prefetched while the device
        // wrote) can stand in for what the device put there.
        if (buffer.memory) video_flush(buffer.memory, buffer.length);
        const bool sync = syncFrame(s, frame);
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer e(message, sizeof message);
        e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
        e.s64(cc(",frm"), frame);
        e.s32(cc(",err"), 0);
        e.u32(cc(",inf"), sync ? 0 : 1);
        e.uuid(cc(",uui"), buffer.uuid);
        if (sendDemt(s, e, message, request, frame, sync)) vt_host_frames_out = vt_host_frames_out + 1;
        ++s->statOut;
        s->lastOutAt = mach_absolute_time();
        return true;
    }
    // Dbuf: a pixel buffer for the frame -- not while the guest is not answering (DbufPauseMs after one went unanswered: each
    // more would wait its two seconds behind the last in the guest's queue), the frame handed over dropped then.
    if (mach_absolute_time() < s->dbufPauseUntil) {
        handOverDropped(s, frame);
        return false;
    }
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer w(message, sizeof message);
    w.header(cc("Dbuf"), FlagHostRequest, s->uuid, request);
    w.s64(cc(",frm"), frame);
    const bool replied = hostRequest(s, w, message, request);
    if (!replied || s->replyError || !s->replyHasSurface) {
        if (replied && !s->replyError && s->replyHasUuid) forgetSurfaces(s, &s->replyUuid, 1);
        failed(31, s->replyError);
        if (!replied) {
            uint64_t pause;
            nanoseconds_to_absolutetime(uint64_t(DbufPauseMs) * 1000000, &pause);
            s->dbufPauseUntil = mach_absolute_time() + pause;
        }
        handOverDropped(s, frame);   // VideoToolbox waits for every frame given: one never handed over, it waited for forever
        return false;
    }
    uint8_t pixelBuffer[16];
    memcpy(pixelBuffer, s->replyUuid, 16);
    const SurfaceView surface = s->replySurface;
    if (bytesused) {
        // The VPU wrote the picture past this CPU's caches: the lines an earlier frame's copy left over the buffer are dropped
        // before it is read.
        if (buffer.buffer) video_flush(buffer.buffer, bytesused);
        copyFrame(s, buffer, surface);
    }
    // Demt: the frame, decoded into that pixel buffer.
    const bool sync = syncFrame(s, frame);
    const uint64_t emit = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer e(message, sizeof message);
    e.header(cc("Demt"), FlagHostRequest, s->uuid, emit);
    e.s64(cc(",frm"), frame);
    e.s32(cc(",err"), bytesused ? 0 : -12911);
    e.u32(cc(",inf"), sync ? 0 : 1);
    e.uuid(cc(",uui"), pixelBuffer);
    // An asynchronous frame's not waited for: the guest's answer to a Demt carries nothing this side uses (an answer no one
    // awaits is let go, see vt_host_message), and waiting for it was a round trip to the player's process for every
    // frame -- 40 ms a frame for the lock screen's (a background process), when it gave thousands of frames a second.
    if (sendDemt(s, e, message, emit, frame, sync)) vt_host_frames_out = vt_host_frames_out + 1;
    ++s->statOut;
    s->lastOutAt = mach_absolute_time();
    return false;
}

void forgetFrame(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->outstandingCount; ++i)
        if (s->outstanding[i] == frame) { s->outstanding[i] = s->outstanding[--s->outstandingCount]; break; }
    IOLockUnlock(s->lock);
}

// Whether VideoToolbox still waits for `frame`: a frame handed over already (failed at a dfin's deadline, dropped when the
// session fell behind or let its device session go) may still come out of the device, and must not be handed over twice.
bool isOutstanding(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    bool found = false;
    for (unsigned i = 0; i < s->outstandingCount && !found; ++i) found = s->outstanding[i] == frame;
    IOLockUnlock(s->lock);
    return found;
}

// --- Synchronous dfrm --------------------------------------------------------------------------------------------------------
// Apple's host answers a dfrm without ,dfl's asynchronous bit only once the frame is handed over: Dbuf, its answer, Demt, its
// answer, then the dfrm's reply (,err 0, ,inf 0). The guest's VTDecompressionSessionDecodeFrame waits for that reply before it
// gives the next frame: the player's pace. Answered at once instead, the lock screen's player gave 4000-5000 frames a second,
// and every session-lifecycle problem of 11-03/04 followed from it.

// Frames out as an asynchronous player sees them (the lock held): not handed over, and handed over in a Demt not yet answered.
unsigned asyncOut(Session *s) {
    uint64_t limit;
    nanoseconds_to_absolutetime(uint64_t(AsyncDemtMs) * 1000000, &limit);
    const uint64_t now = mach_absolute_time();
    unsigned n = s->outstandingCount;
    for (unsigned i = 0; i < s->sentDemtCount;)
        if (now - s->sentDemts[i].at >= limit) s->sentDemts[i] = s->sentDemts[--s->sentDemtCount];
        else { ++n; ++i; }
    return n;
}

// A dfrm's reply: ,inf 0 synchronous, 1 asynchronous, as Apple's.
void answerRequest(Session *s, uint64_t request, int32_t error, bool async) {
    uint8_t buffer[128];
    Writer w(buffer, sizeof buffer);
    w.header(cc("dfrm"), FlagReply, s->uuid, request);
    w.s32(cc(",err"), error);
    w.u32(cc(",inf"), async ? 1 : 0);
    sendToGuest(s->client, w, buffer);
}

void releaseAsync(Session *s, int32_t error = 0, bool all = false);

// Whether `frame` is a synchronous dfrm's, still unanswered.
bool syncFrame(Session *s, int64_t frame) {
    IOLockLock(s->lock);
    bool found = false;
    for (unsigned i = 0; i < s->syncReplyCount && !found; ++i) found = !s->syncReplies[i].async && s->syncReplies[i].frame == frame;
    IOLockUnlock(s->lock);
    return found;
}

// The dfrm's reply for `frame`, if it is a synchronous one still unanswered (,inf 0, as Apple's); with `demt`, the one whose
// Demt that is (its answer come).
void answerFrame(Session *s, int64_t frame, int32_t error, uint64_t demt = 0) {
    uint64_t request = 0;
    bool found = false;
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->syncReplyCount && !found; ++i)
        if (!s->syncReplies[i].async && (demt ? s->syncReplies[i].demt == demt : s->syncReplies[i].frame == frame)) {
            request = s->syncReplies[i].request;
            s->syncReplies[i] = s->syncReplies[--s->syncReplyCount];
            found = true;
        }
    IOLockUnlock(s->lock);
    if (found) answerRequest(s, request, error, false);
}

// The asynchronous dfrms held (the oldest first) answered while fewer than AsyncInFlight frames are out; `all`: every one.
void releaseAsync(Session *s, int32_t error, bool all) {
    for (;;) {
        uint64_t request = 0;
        bool found = false;
        IOLockLock(s->lock);
        if (all || asyncOut(s) <= AsyncInFlight) {
            unsigned oldest = s->syncReplyCount;
            for (unsigned i = 0; i < s->syncReplyCount; ++i)
                if (s->syncReplies[i].async && (oldest == s->syncReplyCount || s->syncReplies[i].request < s->syncReplies[oldest].request))
                    oldest = i;
            if (oldest < s->syncReplyCount) {
                request = s->syncReplies[oldest].request;
                s->syncReplies[oldest] = s->syncReplies[--s->syncReplyCount];
                found = true;
            }
        }
        IOLockUnlock(s->lock);
        if (!found) return;
        answerRequest(s, request, error, true);
    }
}

// Every synchronous dfrm still unanswered, answered (the session's device session ends: nothing more will come of them).
void answerAllFrames(Session *s, int32_t error) {
    releaseAsync(s, error, true);
    for (;;) {
        IOLockLock(s->lock);
        const bool any = s->syncReplyCount;
        const int64_t frame = any ? s->syncReplies[0].frame : 0;
        IOLockUnlock(s->lock);
        if (!any) return;
        answerFrame(s, frame, error);
    }
}

// An asynchronous frame's Demt answered (or never sent): out no more.
void forgetDemt(Session *s, uint64_t request) {
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->sentDemtCount; ++i)
        if (s->sentDemts[i].request == request) { s->sentDemts[i] = s->sentDemts[--s->sentDemtCount]; break; }
    IOLockUnlock(s->lock);
}

// A Demt: for a synchronous frame waited for (as Apple's host does: the dfrm's reply after the Demt's), then the dfrm answered;
// otherwise sent and not waited for (see emitFrame). Whether it went. `wait` false on the thread that takes the guest's
// messages (the dfrm's own): the Demt's answer comes on it, waiting there only ever times out -- sent, then the dfrm answered.
bool sendDemt(Session *s, Writer &e, const uint8_t *message, uint64_t request, int64_t frame, bool sync, bool wait) {
    if (!sync) {
        IOLockLock(s->lock);
        if (s->decodeOrder && s->sentDemtCount < 32) s->sentDemts[s->sentDemtCount++] = {request, mach_absolute_time()};
        IOLockUnlock(s->lock);
        const bool sent = sendToGuest(s->client, e, message);
        if (!sent) forgetDemt(s, request);
        releaseAsync(s);   // one frame fewer out (or none, till its Demt is answered)
        return sent;
    }
    // Answered when the Demt's answer comes (vt_host_message) if not here: a wait cut short (evict, stopping) too.
    IOLockLock(s->lock);
    for (unsigned i = 0; i < s->syncReplyCount; ++i)
        if (s->syncReplies[i].frame == frame) s->syncReplies[i].demt = request;
    IOLockUnlock(s->lock);
    const bool sent = wait ? hostRequest(s, e, message, request) : sendToGuest(s->client, e, message);
    if (sent == wait) answerFrame(s, frame, 0);   // waited and answered; or never went (sent without waiting: its answer will)
    return sent;
}

// A frame handed over as dropped, no pixels (a frame the session skipped: a temporal layer above the kept ones, a frame of a
// stretch the session fell behind on).
void handOverDropped(Session *s, int64_t frame, bool wait) {
    ++s->statDropped;
    const bool sync = syncFrame(s, frame);
    uint8_t message[160];
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    Writer e(message, sizeof message);
    e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
    e.s64(cc(",frm"), frame);
    e.s32(cc(",err"), 0);
    e.u32(cc(",inf"), (sync ? 0 : 1) | 2);   // kVTDecodeInfo_Asynchronous (an asynchronous frame's) | kVTDecodeInfo_FrameDropped
    if (sendDemt(s, e, message, request, frame, sync, wait)) vt_host_frames_dropped = vt_host_frames_dropped + 1;
}

// The frames that never came out (a codec that dropped them, a decoder too small for the stream, a device session let go): each
// handed over as dropped -- not failed: a failed frame kills the lock screen's player (11-04, an evicted session's). Not waited for, as emitFrame's Demt is not: each was a round trip to the player's process (40 ms for the lock screen's), and
// the guest's answers cannot come while its thread is in a send to this side (selector 3) waiting for the worker.
void dropOutstanding(Session *s) {
    for (;;) {
        IOLockLock(s->lock);
        if (!s->outstandingCount) { IOLockUnlock(s->lock); return; }
        const int64_t frame = s->outstanding[--s->outstandingCount];
        IOLockUnlock(s->lock);
        const bool sync = syncFrame(s, frame);
        uint8_t message[160];
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer e(message, sizeof message);
        e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
        e.s64(cc(",frm"), frame);
        e.s32(cc(",err"), 0);
        e.u32(cc(",inf"), (sync ? 0 : 1) | 2);   // kVTDecodeInfo_Asynchronous | kVTDecodeInfo_FrameDropped
        if (sendDemt(s, e, message, request, frame, sync)) vt_host_frames_dropped = vt_host_frames_dropped + 1;
        ++s->statDropped;
    }
}

// The frames waiting for an OUTPUT buffer, freed (the lock held); their IDs stay outstanding, for dropOutstanding or the caller.
unsigned discardInputs(Session *s, int64_t *frames, unsigned room) {
    unsigned n = 0;
    while (s->inputTail != s->inputHead) {
        const Session::Input &input = s->inputs[s->inputTail++ % MaxInputs];
        if (frames && n < room) frames[n] = input.frame;
        ++n;
        IOFree(input.bytes, input.capacity);
        if (s->pendingFrames) --s->pendingFrames;
    }
    return n;
}

int requeueCapture(Session *s, unsigned index) {
    V4l2Buffer b = {};
    b.index = index; b.type = TypeCaptureMplane;
    const int r = queueBuffer(s, b, s->capture[index]);
    if (r) failed(54, r);
    else s->capture[index].queued = true;
    return r;
}

// Select temporal layers from the requested delivery limit and measured period.
bool hevcSession(const Session *s) { return s->codec == cc("hvc1") || s->codec == cc("hev1"); }
unsigned keptLayer(const Session *s) {
    if (!hevcSession(s) || s->temporalLayers < 2) return 7;
    unsigned kept = s->temporalLayers - 1;
    if (s->deliveryLimitFps && s->steps >= 16 && s->minStepUs > 0 && s->minStepUs != INT64_MAX) {
        const int64_t rate = 1000000 / s->minStepUs;
        unsigned drop = 0;
        while (drop + 1 < s->temporalLayers && (rate >> (drop + 1)) >= s->deliveryLimitFps) ++drop;
        kept = s->temporalLayers - 1 - drop;
    }
    return kept > s->shed ? kept - s->shed : 0;
}

// The oldest kept frame into a free OUTPUT buffer, if both exist (the lock held, and released while the buffer is filled).
bool feedInput(Session *s) {
    if (s->inputHead == s->inputTail || s->draining) return false;   // after a drain's LAST (endDrain)
    // A frame to skip needs no OUTPUT buffer: one waiting for one would hold the 7 in 8 behind it that never go to the device.
    if (s->inputs[s->inputTail % MaxInputs].tid > keptLayer(s)) {
        const Session::Input input = s->inputs[s->inputTail++ % MaxInputs];
        // Z0: a frame of a temporal layer no kept frame refers to, handed over as dropped without the device seeing it -- if
        // VideoToolbox waits for it (not one replayed to start the session again, handed over long ago).
        bool given = false;
        for (unsigned i = 0; i < s->outstandingCount; ++i)
            if (s->outstanding[i] == input.frame) { s->outstanding[i] = s->outstanding[--s->outstandingCount]; given = true; break; }
        if (!given) {
            IOLockUnlock(s->lock);
            IOFree(input.bytes, input.capacity);
            IOLockLock(s->lock);
            return true;
        }
        if (s->pendingFrames) --s->pendingFrames;
        const bool first = !s->skipLogged;
        s->skipLogged = true;
        IOLockUnlock(s->lock);
        IOFree(input.bytes, input.capacity);
        if (first)
            IOLog("video: vt %u keeps layers 0-%u of %u (%lld us)\n", s->v4l2, keptLayer(s),
                  s->temporalLayers, s->minStepUs);
        uint8_t message[160];
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer e(message, sizeof message);
        e.header(cc("Demt"), FlagHostRequest, s->uuid, request);
        e.s64(cc(",frm"), input.frame);
        e.s32(cc(",err"), 0);
        e.u32(cc(",inf"), 1 | 2);   // kVTDecodeInfo_Asynchronous | kVTDecodeInfo_FrameDropped
        if (sendToGuest(s->client, e, message)) {
            vt_host_frames_dropped = vt_host_frames_dropped + 1;
            vt_host_frames_skipped = vt_host_frames_skipped + 1;
        }
        IOLockLock(s->lock);
        return true;
    }
    unsigned index = OutputBuffers;
    for (unsigned i = 0; i < OutputBuffers; ++i) if (!s->output[i].queued) { index = i; break; }
    if (index == OutputBuffers) return false;
    const Session::Input input = s->inputs[s->inputTail++ % MaxInputs];
    s->frameTimes[uint64_t(input.frame) % FrameTimes] = {input.frame, input.ptsUs};
    s->output[index].queued = true;
    IOLockUnlock(s->lock);
    Mapped &out = s->output[index];
    const uint32_t size = input.size < out.length ? input.size : uint32_t(out.length);
    memcpy(out.bytes, input.bytes, size);
    IOFree(input.bytes, input.capacity);
    V4l2Buffer b = {};
    b.index = index; b.type = TypeOutputMplane;
    b.sec = input.frame;
    b.plane.bytesused = size;
    const int r = queueBuffer(s, b, out);
    IOLockLock(s->lock);
    if (r) {
        failed(8, r);
        out.queued = false;
        if (s->pendingFrames) --s->pendingFrames;
    }
    return true;
}

// dfin's answer, once nothing given is still on its way (or at its deadline). The lock held.
int decoderCommand(Session *s, uint32_t command) {
    uint32_t cmd[18] = {command};
    return ioctl(s, IocDecoderCmd, cmd, sizeof cmd, sizeof cmd);
}

struct FinishBatch {
    bool active = false;
    Header h = {};
    uint64_t extra[Session::InlineExtraFinishes] = {};
    unsigned extraCount = 0;
    Session::FinishNode *overflow = nullptr;
};

void takeFinishBatchLocked(Session *s, uint32_t type, FinishBatch *out) {
    *out = {};
    out->active = s->finishWanted;
    out->h.type = type;
    memcpy(out->h.uuid, s->uuid, 16);
    out->h.request = s->finishRequest;
    out->extraCount = s->extraFinishCount;
    for (unsigned i = 0; i < out->extraCount; ++i) out->extra[i] = s->extraFinishRequests[i];
    out->overflow = s->extraFinishOverflowHead;
    s->finishWanted = false;
    s->extraFinishCount = 0;
    s->extraFinishOverflowHead = nullptr;
    s->extraFinishOverflowTail = nullptr;
}

void replyFinishBatch(Client *c, const FinishBatch &b, int32_t status) {
    if (c && b.active) {
        Header h = b.h;
        replyStatus(c, h, status);
        for (unsigned i = 0; i < b.extraCount; ++i) {
            h.request = b.extra[i];
            replyStatus(c, h, status);
        }
    }
    Session::FinishNode *node = b.overflow;
    while (node) {
        Session::FinishNode *next = node->next;
        if (c && b.active) {
            Header h = b.h;
            h.request = node->request;
            replyStatus(c, h, status);
        }
        IOFree(node, sizeof(Session::FinishNode));
        node = next;
    }
}

void enqueueExtraFinish(Session *s, Client *c, const Header &h, bool isEncoder) {
    IOLockLock(s->lock);
    const uint32_t pendingCount = isEncoder ? (s->frameHead - s->frameTail) : s->pendingFrames;
    if (!s->finishWanted) {
        s->finishWanted = true;
        s->finishRequest = h.request;
        clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
        s->pendingAtDeadline = pendingCount;
        if (isEncoder && s->encFailed && !s->finishError) s->finishError = -12911;
        IOLockWakeup(s->lock, &s->events, false);
        IOLockUnlock(s->lock);
        return;
    }
    if (s->extraFinishCount < Session::InlineExtraFinishes) {
        s->extraFinishRequests[s->extraFinishCount++] = h.request;
        if (isEncoder && s->encFailed && !s->finishError) s->finishError = -12911;
        IOLockWakeup(s->lock, &s->events, false);
        IOLockUnlock(s->lock);
        return;
    }
    IOLockUnlock(s->lock);

    auto *node = static_cast<Session::FinishNode *>(IOMalloc(sizeof(Session::FinishNode)));
    if (!node) {
        IOLog("zijin video: out of memory queuing concurrent %s request=%llu\n",
              isEncoder ? "ecfr" : "dfin", static_cast<unsigned long long>(h.request));
        replyStatus(c, h, -12903);
        return;
    }
    node->request = h.request;
    node->next = nullptr;

    bool freeNode = false;
    bool replyNow = false;
    int32_t immediateErr = 0;
    IOLockLock(s->lock);
    if (s->stopping || !s->workerRunning) {
        freeNode = true;
        replyNow = true;
        if (isEncoder) {
            immediateErr = s->encFailed ? -12911 : s->finishError;
            s->finishError = 0;
        }
    } else if (!s->finishWanted) {
        s->finishWanted = true;
        s->finishRequest = h.request;
        clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
        s->pendingAtDeadline = isEncoder ? (s->frameHead - s->frameTail) : s->pendingFrames;
        if (isEncoder && s->encFailed && !s->finishError) s->finishError = -12911;
        IOLockWakeup(s->lock, &s->events, false);
        freeNode = true;
    } else if (s->extraFinishCount < Session::InlineExtraFinishes) {
        s->extraFinishRequests[s->extraFinishCount++] = h.request;
        if (isEncoder && s->encFailed && !s->finishError) s->finishError = -12911;
        IOLockWakeup(s->lock, &s->events, false);
        freeNode = true;
    } else {
        if (s->extraFinishOverflowTail) s->extraFinishOverflowTail->next = node;
        else s->extraFinishOverflowHead = node;
        s->extraFinishOverflowTail = node;
        if (isEncoder && s->encFailed && !s->finishError) s->finishError = -12911;
        IOLockWakeup(s->lock, &s->events, false);
    }
    IOLockUnlock(s->lock);
    if (freeNode) IOFree(node, sizeof(Session::FinishNode));
    if (replyNow) replyStatus(c, h, immediateErr);
}

void answerFinish(Session *s) {
    if (!s->finishWanted) return;
    // Every given frame fed and some still inside the codec: drain it (once per dfin).
    if (s->pendingFrames && !s->draining && s->captureStreaming && s->inputHead == s->inputTail && mach_absolute_time() < s->finishDeadline) {
        s->draining = true;
        IOLockUnlock(s->lock);
        const int r = decoderCommand(s, DecCmdStop);
        IOLockLock(s->lock);
        if (r) { failed(55, r); s->draining = false; }
        return;
    }
    if (s->pendingFrames && mach_absolute_time() < s->finishDeadline) return;
    // The deadline is for a stuck device or guest, not a slow one: frames still coming out, another FinishMs. The player reads a
    // clip in at once and its dfin waits for the whole clip; the rest of it dropped at two seconds was the clip on screen cut.
    if (s->pendingFrames && s->pendingFrames < s->pendingAtDeadline) {
        s->pendingAtDeadline = s->pendingFrames;
        clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
        return;
    }
    if (s->pendingFrames && s->draining) s->evict = true;   // a drain that does not end: with another device session, then
    if (s->outstandingCount) {
        // Handed over failed, these frames are VideoToolbox's no more: those still waiting go too (isOutstanding keeps the
        // device's late ones from being handed over again).
        discardInputs(s, nullptr, 0);
        IOLockUnlock(s->lock);
        dropOutstanding(s);
        IOLockLock(s->lock);
        s->pendingFrames = 0;
    }
    FinishBatch batch;
    takeFinishBatchLocked(s, cc("dfin"), &batch);
    s->finished = true;
    IOLockUnlock(s->lock);
    replyFinishBatch(s->client, batch, 0);
    IOLockLock(s->lock);
}

// A drain's end (its LAST buffer, or EOS): the decoder takes frames again.
void endDrain(Session *s) {
    IOLockLock(s->lock);
    const bool draining = s->draining;
    s->draining = false;
    // What the drain did not bring out never will: handed over dropped now (not left for VideoToolbox to wait on); the frames
    // given since, still waiting to be fed, are what is pending.
    int64_t gone[64];
    unsigned goneCount = 0;
    if (draining) {
        for (unsigned i = 0; i < s->outstandingCount;) {
            bool waiting = false;
            for (unsigned at = s->inputTail; at != s->inputHead && !waiting; ++at)
                waiting = s->inputs[at % MaxInputs].frame == s->outstanding[i];
            if (waiting || goneCount == 64) { ++i; continue; }
            gone[goneCount++] = s->outstanding[i];
            s->outstanding[i] = s->outstanding[--s->outstandingCount];
        }
        s->pendingFrames = s->inputHead - s->inputTail;
    }
    IOLockUnlock(s->lock);
    for (unsigned i = 0; i < goneCount; ++i) handOverDropped(s, gone[i]);
    if (draining) {
        const int r = decoderCommand(s, DecCmdStart);
        if (r) failed(56, r);
    }
}

// Whether the session has nothing to do: no frame waiting to be fed, no dfin, no event. Frames may still be inside the codec,
// which keeps the last few of a stream until it is drained.
bool sessionQuiet(const Session *s) {
    return s->inputHead == s->inputTail && !s->finishWanted && !s->draining && s->eventHead == s->eventTail;
}

void closeDevice(Session *s);
void forgetStartMessage(Session *s);

// The life log's line for a session's end (dinv, -dec, let go): what was still VideoToolbox's then.
void logEnd(Session *s, const char *why) {
    const uint64_t now = mach_absolute_time();
    uint64_t ms;
    nanoseconds_to_absolutetime(1000000, &ms);
    IOLockLock(s->lock);
    const unsigned outstanding = s->outstandingCount, pending = s->pendingFrames, waiting = s->inputHead - s->inputTail;
    const uint64_t sinceIn = s->lastInputAt ? (now - s->lastInputAt) / ms : 0, sinceOut = s->lastOutAt ? (now - s->lastOutAt) / ms : 0;
    IOLockUnlock(s->lock);
    IOLog("video: vt %u %s: in %u out %u drop %u, %u left (%u pend, %u wait), in %llu out %llu ms ago\n", s->v4l2, why, s->statIn, s->statOut, s->statDropped, outstanding, pending, waiting, sinceIn, sinceOut);
}

// Whether an evicted session lets its device session go now (the lock held): not while a drain started for it brings its last
// frames out, for EvictDrainMs at most. In decode order (decodeOrder) nothing is kept back: at once.
bool evictNow(Session *s) {
    if (!s->evict) return false;
    if (s->decodeOrder) return true;
    if (!s->pendingFrames || s->inputHead != s->inputTail || !s->captureStreaming) return true;
    if (!s->evictDrainUntil) {
        uint64_t wait;
        nanoseconds_to_absolutetime(uint64_t(EvictDrainMs) * 1000000, &wait);
        s->evictDrainUntil = mach_absolute_time() + wait;
        if (!s->draining) {
            s->draining = true;
            IOLockUnlock(s->lock);
            const int r = decoderCommand(s, DecCmdStop);
            IOLockLock(s->lock);
            if (r) { failed(57, r); s->draining = false; return true; }
        }
    }
    return mach_absolute_time() >= s->evictDrainUntil;
}

void workerMain(void *argument, wait_result_t) {
    Session *s = static_cast<Session *>(argument);
    bool idle = false;
    for (;;) {
        IOLockLock(s->lock);
        for (;;) {
            if (s->stopping || evictNow(s) || s->eventHead != s->eventTail) break;
            if (feedInput(s)) continue;
            answerFinish(s);
            if (s->stopping || evictNow(s) || s->eventHead != s->eventTail) break;
            // The lock screen's player reads each clip to its end with a new session and lets the old one go only much later
            // (its -dec): each held its device session, some 300 MB of the host's memory and one of the reference decoder's eight, until
            // the host ran out (and the reference decoder refused the ninth). A session with every frame handed over after a dfin, or given
            // none for IdleCloseMs, let its device session go. Only the first now: the player opens the next clip's session ahead,
            // gives it its first frame (the clip's one sync sample) and nothing more for seconds -- closed then, it had nothing to
            // start again from (11-04). Sessions left open are makeRoom's. And only after IdleCloseMs, and not of a player that gives
            // more after a dfin: FFmpeg's sends one after every frame, and each frame then started the session again from the
            // last sync sample, until that was MaxReplay frames ago and nothing came out any more (PiliPlus, 12-30: green).
            uint64_t closeAfter;
            nanoseconds_to_absolutetime(uint64_t(s->goesOn ? GoesOnIdleCloseMs : IdleCloseMs) * 1000000, &closeAfter);
            const bool replayReady = s->startMessage && s->replayable && s->replayCount > 0;
            if (!s->encoder && sessionQuiet(s) && s->finished && !s->pendingFrames && !s->outstandingCount &&
                (!s->goesOn || replayReady) && mach_absolute_time() - s->lastInputAt >= closeAfter) {
                idle = true;
                break;
            }
            AbsoluteTime deadline;
            clock_interval_to_deadline(IdleCloseMs, kMillisecondScale, &deadline);
            if (!s->decodeOrder && sessionQuiet(s) && s->pendingFrames && s->captureStreaming && !s->idleDrained) {
                uint64_t idleFor;
                nanoseconds_to_absolutetime(uint64_t(IdleDrainMs) * 1000000, &idleFor);
                if (mach_absolute_time() - s->lastInputAt >= idleFor) {
                    s->idleDrained = s->draining = true;
                    const unsigned pending = s->pendingFrames, outstanding = s->outstandingCount;
                    IOLockUnlock(s->lock);
                    IOLog("video: vt %u idle drain (%u pending, %u outstanding)\n", s->v4l2, pending, outstanding);
                    const int r = decoderCommand(s, DecCmdStop);
                    IOLockLock(s->lock);
                    if (r) { failed(58, r); s->draining = false; }
                    continue;
                }
                if (s->lastInputAt + idleFor < deadline) deadline = s->lastInputAt + idleFor;
            }
            if (s->finishWanted && s->finishDeadline < deadline) deadline = s->finishDeadline;
            if (s->evictDrainUntil && s->evictDrainUntil < deadline) deadline = s->evictDrainUntil;
            IOLockSleepDeadline(s->lock, &s->events, deadline, THREAD_UNINT);
        }
        if (idle || (s->evict && !s->stopping && evictNow(s))) {
            // Let go: what still waits and what is inside the codec handed over (dropped), the device session closed. The next
            // frame that is a sync sample starts a new one (queueFrame); those before it are dropped.
            const bool evicted = !idle;
            discardInputs(s, nullptr, 0);
            if (s->outstandingCount) {
                IOLockUnlock(s->lock);
                dropOutstanding(s);
                IOLockLock(s->lock);
            }
            s->pendingFrames = 0;
            s->idleClosed = true;
            s->resync = true;
            s->evict = false;
            s->evictDrainUntil = 0;
            // A dfin still waiting: every frame is handed over now.
            FinishBatch batch;
            takeFinishBatchLocked(s, cc("dfin"), &batch);
            s->draining = false;
            IOLockUnlock(s->lock);
            replyFinishBatch(s->client, batch, 0);
            if (evicted) logEnd(s, "let go");
            closeDevice(s);
            IOLockLock(s->lock);
            break;
        }
        if (s->stopping) break;
        const Event e = s->events[s->eventTail++ % Session::MaxSessionEvents];
        IOLockUnlock(s->lock);
        if (e.kind == MediaEvtEvent && e.type == EventSourceChange) {
            if (!s->captureStreaming) setUpCapture(s);
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeOutputMplane && e.index < OutputBuffers) {
            IOLockLock(s->lock);
            s->output[e.index].queued = false;
            IOLockUnlock(s->lock);
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeCaptureMplane && e.index < s->captureCount) {
            s->capture[e.index].queued = false;
            bool handedOver = false;
            if (e.bytesused && !(e.flags & BufFlagError) && isOutstanding(s, e.sec)) {
                handedOver = emitFrame(s, e.index, e.sec, e.bytesused);
                forgetFrame(s, e.sec);
                IOLockLock(s->lock);
                if (s->pendingFrames) --s->pendingFrames;
                IOLockUnlock(s->lock);
            } else if ((e.flags & BufFlagError) && isOutstanding(s, e.sec)) {
                // The device could not decode it (after a drain: the references it let go): dropped, now.
                forgetFrame(s, e.sec);
                handOverDropped(s, e.sec);
                IOLockLock(s->lock);
                if (s->pendingFrames) --s->pendingFrames;
                IOLockUnlock(s->lock);
            }
            if (e.flags & BufFlagLast) endDrain(s);
            if (handedOver) dropSurface(s->capture[e.index]);
            if (!s->direct) {
                requeueCapture(s, e.index);
            } else {
                // Every slot without a surface (this one, or one an earlier Dbuf failed for) takes one and goes back.
                for (unsigned i = 0; i < s->captureCount; ++i) {
                    if (s->capture[i].queued) continue;
                    if (!s->capture[i].memory && !takeSurface(s, i)) { failed(82, int32_t(i)); continue; }
                    requeueCapture(s, i);
                }
            }
        } else if (e.kind == MediaEvtEvent && e.type == EventEos) {
            endDrain(s);
        } else if (e.kind == MediaEvtError) {
            // The device session is gone (the firmware failed it): let it go as when evicted, a new one at the next sync.
            failed(70, 0);
            IOLockLock(s->lock);
            s->evict = true;
            IOLockUnlock(s->lock);
        }
    }
    s->workerRunning = false;
    IOLockWakeup(s->lock, &s->workerRunning, false);
    IOLockUnlock(s->lock);
    thread_terminate(current_thread());
}

// --- The encoder ----------------------------------------------------------------------------------------------------------
// ParavirtualizedVideoEncoder exchange (verified against 21H461's VideoToolbox): encs, +enc, esup, eset/emul, esta (,vdi ->
// Epba), epfr, efrm (,frm ,pts ,dur optional ,fpr ,uui + IOSurface -> ,err ,inf 1), then Efds (,cod ,wdt ,hgt ,ext avcC/hvcC)
// and Eemt (,frm ,err ,efl ,uui ,sbf chunked with flag 0x10 above 16 KiB), ecfr (drain via V4L2_ENC_CMD_STOP), einv, -enc.
void teardown(Session *s);
bool makeRoom(Session *self, bool force = false);

// Atoms written as FigAtomWriter does: 32-bit big-endian size, type, body.
class AtomOut {
public:
    AtomOut(uint8_t *buffer, uint32_t capacity) : out(buffer), cap(capacity) {}
    uint32_t begin(uint32_t type) { const uint32_t at = len; uint8_t h[8] = {}; put32(h + 4, type); bytes(h, 8); return at; }
    void end(uint32_t at) { if (good) put32(out + at, len - at); }
    void leaf(uint32_t type, const void *data, uint32_t n) { const uint32_t at = begin(type); bytes(data, n); end(at); }
    void bytes(const void *data, uint32_t n) {
        if (!good || len + n > cap) { good = false; return; }
        memcpy(out + len, data, n);
        len += n;
    }
    bool ok() const { return good; }
    uint32_t size() const { return len; }
private:
    uint8_t *out;
    uint32_t cap, len = 0;
    bool good = true;
};

// A property list of one object (a bool, an ASCII string or data), as the atom leaves carry them.
uint32_t tinyPlist(uint8_t *out, uint32_t capacity, char kind, const void *data, uint32_t n) {
    uint32_t at = 0;
    auto put = [&](const void *src, uint32_t count) { if (at + count <= capacity) memcpy(out + at, src, count); at += count; };
    auto byte = [&](uint8_t b) { put(&b, 1); };
    put("bplist00", 8);
    if (kind == 'b') byte(n ? 0x09 : 0x08);
    else {
        const uint8_t high = kind == 's' ? 0x50 : 0x40;
        if (n < 15) byte(uint8_t(high | n));
        else if (n < 256) { byte(uint8_t(high | 0x0f)); byte(0x10); byte(uint8_t(n)); }
        else { byte(uint8_t(high | 0x0f)); byte(0x11); byte(uint8_t(n >> 8)); byte(uint8_t(n)); }
        put(data, n);
    }
    const uint32_t table = at;
    byte(8);   // the one object's offset
    uint8_t trailer[32] = {};
    trailer[6] = 1;
    trailer[7] = 1;
    put64(trailer + 8, 1);
    put64(trailer + 24, table);
    put(trailer, 32);
    return at <= capacity ? at : 0;
}

void plistLeaf(AtomOut &a, uint32_t type, char kind, const void *data, uint32_t n) {
    uint8_t buffer[1280];
    const uint32_t size = tinyPlist(buffer, sizeof buffer, kind, data, n);
    if (size) a.leaf(type, buffer, size);
    else a.leaf(type, nullptr, 0);
}
void stringKey(AtomOut &a, const char *key) { plistLeaf(a, cc("strk"), 's', key, uint32_t(strlen(key))); }

// A CMTime of a 'para' (value, timescale, flags, epoch; big endian) as CMTime's own memory (little endian).
void cmTimeLittle(const uint8_t *big, uint8_t *little) {
    const uint64_t value = be64(big), epoch = be64(big + 16);
    const uint32_t scale = be32(big + 8), flags = be32(big + 12);
    memcpy(little, &value, 8);
    memcpy(little + 8, &scale, 4);
    memcpy(little + 12, &flags, 4);
    memcpy(little + 16, &epoch, 8);
}

// The avcC or hvcC of the session's parameter sets.
uint32_t configurationRecord(const Session *s, uint8_t *out, uint32_t capacity) {
    if (!hevcSession(s)) {
        if (s->spsSize < 4 || !s->ppsSize || 11 + s->spsSize + s->ppsSize > capacity) return 0;
        uint32_t at = 0;
        out[at++] = 1; out[at++] = s->sps[1]; out[at++] = s->sps[2]; out[at++] = s->sps[3];
        out[at++] = 0xff;   // 4-byte NAL lengths
        out[at++] = 0xe1;   // one SPS
        out[at++] = uint8_t(s->spsSize >> 8); out[at++] = uint8_t(s->spsSize);
        memcpy(out + at, s->sps, s->spsSize); at += s->spsSize;
        out[at++] = 1;
        out[at++] = uint8_t(s->ppsSize >> 8); out[at++] = uint8_t(s->ppsSize);
        memcpy(out + at, s->pps, s->ppsSize); at += s->ppsSize;
        return at;
    }
    // hvcC: unescape RBSP emulation-prevention bytes (00 00 03) from the SPS's profile_tier_level (12 bytes after NAL header + IDs).
    uint8_t rbsp[16];
    uint32_t rlen = 0;
    for (uint32_t i = 0; i < s->spsSize && rlen < sizeof rbsp; ++i) {
        if (i >= 2 && s->sps[i] == 3 && s->sps[i - 1] == 0 && s->sps[i - 2] == 0) continue;
        rbsp[rlen++] = s->sps[i];
    }
    if (rlen < 15 || !s->vpsSize || !s->ppsSize || 23 + 15 + s->vpsSize + s->spsSize + s->ppsSize > capacity) return 0;
    uint32_t at = 0;
    out[at++] = 1;
    memcpy(out + at, rbsp + 3, 12); at += 12;      // profile space/tier/idc, compatibility flags, constraint flags, level
    out[at++] = 0xf0; out[at++] = 0x00;            // min_spatial_segmentation_idc 0
    out[at++] = 0xfc;                              // parallelismType 0
    out[at++] = 0xfd;                              // chroma_format_idc 1
    out[at++] = 0xf8;                              // bit_depth_luma 8
    out[at++] = 0xf8;                              // bit_depth_chroma 8
    out[at++] = 0; out[at++] = 0;                  // avgFrameRate 0
    out[at++] = 0x0f;                              // constantFrameRate 0, numTemporalLayers 1, temporalIdNested 1, length 4
    out[at++] = 3;
    const struct { uint8_t type; const uint8_t *nal; uint32_t size; } arrays[3] = {
        {32, s->vps, s->vpsSize}, {33, s->sps, s->spsSize}, {34, s->pps, s->ppsSize}};
    for (const auto &a : arrays) {
        out[at++] = uint8_t(0x80 | a.type);
        out[at++] = 0; out[at++] = 1;
        out[at++] = uint8_t(a.size >> 8); out[at++] = uint8_t(a.size);
        memcpy(out + at, a.nal, a.size); at += a.size;
    }
    return at;
}

// Efds: the guest makes the stream's format description (and answers with it, which this host does not need).
bool describeToGuest(Session *s) {
    uint8_t record[1024];
    const uint32_t recordSize = configurationRecord(s, record, sizeof record);
    if (!recordSize) { failed(80, int32_t(s->spsSize)); return false; }
    Plist *p = new Plist();
    uint8_t *message = static_cast<uint8_t *>(IOMallocZero(4096));
    bool sent = false;
    if (p && message) {
        const int atomKeys[1] = {p->string(hevcSession(s) ? "hvcC" : "avcC")};
        const int atomValues[1] = {p->data(record, recordSize)};
        const int keys[2] = {p->string("FormatName"), p->string("SampleDescriptionExtensionAtoms")};
        const int values[2] = {p->string(hevcSession(s) ? "HEVC" : "H.264"), p->dict(atomKeys, atomValues, 1)};
        const int extensions = p->dict(keys, values, 2);
        const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
        Writer w(message, 4096);
        w.header(cc("Efds"), FlagHostRequest, s->uuid, request);
        w.s32(cc(",cod"), int32_t(s->codec));
        w.s32(cc(",wdt"), int32_t(s->width));
        w.s32(cc(",hgt"), int32_t(s->height));
        w.plist(cc(",ext"), *p, extensions);
        sent = hostRequest(s, w, message, request) && !s->replyError;
        if (!sent) failed(81, s->replyError);
    }
    delete p;
    if (message) IOFree(message, 4096);
    return sent;
}

// Wait briefly for the guest to drain IOSharedDataQueue when a large multi-chunk keyframe fills the 256 KiB ring.
bool sendReliable(Session *s, const uint8_t *bytes, uint32_t length) {
    for (unsigned waited = 0;; ++waited) {
        if (s->client->send(s->client->transport, bytes, length)) return true;
        IOLockLock(s->lock);
        const bool stop = s->stopping || s->evict;
        IOLockUnlock(s->lock);
        if (stop || waited >= 500) return false;
        IOSleep(1);
    }
}

// Eemt: one coded frame (length-prefixed NAL units), or a frame dropped (data null).
void emitEncoded(Session *s, const Session::Frame &f, const uint8_t *data, uint32_t size, bool key, int32_t error) {
    const uint32_t capacity = size + 4096;
    uint8_t *sbuf = static_cast<uint8_t *>(IOMalloc(capacity));
    uint8_t *message = static_cast<uint8_t *>(IOMalloc(MaxGuestMessage));
    if (!sbuf || !message) { if (sbuf) IOFree(sbuf, capacity); if (message) IOFree(message, MaxGuestMessage); return; }
    uint32_t sbufSize = 0;
    if (data) {
        AtomOut a(sbuf, capacity);
        const uint32_t top = a.begin(cc("sbuf"));
        uint8_t pts[24], duration[24], timing[72] = {};
        cmTimeLittle(f.pts, pts);
        cmTimeLittle(f.duration, duration);
        a.leaf(cc("opts"), pts, 24);
        memcpy(timing, duration, 24);
        memcpy(timing + 24, pts, 24);   // decode time: invalid (no reordering)
        a.leaf(cc("stia"), timing, 72);
        a.leaf(cc("sdat"), data, size);
        const uint32_t one = 1;
        a.leaf(cc("nsmp"), &one, 4);
        a.leaf(cc("ssiz"), &size, 4);
        const uint32_t fdsc = a.begin(cc("fdsc"));
        const uint32_t media = cc("vide"), codec = s->codec;
        const int32_t dimensions[2] = {int32_t(s->width), int32_t(s->height)};
        a.leaf(cc("mdia"), &media, 4);   // little endian, as CoreMedia keeps a FourCC
        a.leaf(cc("vdim"), dimensions, 8);
        a.leaf(cc("codc"), &codec, 4);
        uint8_t record[1024];
        const uint32_t recordSize = configurationRecord(s, record, sizeof record);
        const uint32_t extn = a.begin(cc("extn"));
        const uint32_t dict = a.begin(cc("dict"));
        const uint32_t entry = a.begin(cc("keyv"));
        stringKey(a, "SampleDescriptionExtensionAtoms");
        const uint32_t atoms = a.begin(cc("dict"));
        const uint32_t atomEntry = a.begin(cc("keyv"));
        stringKey(a, hevcSession(s) ? "hvcC" : "avcC");
        plistLeaf(a, cc("datv"), 'd', record, recordSize);
        a.end(atomEntry);
        a.end(atoms);
        a.end(entry);
        a.end(dict);
        a.end(extn);
        a.end(fdsc);
        const uint32_t sary = a.begin(cc("sary"));
        const uint32_t array = a.begin(cc("aray"));
        // A sync sample has no NotSync at all (WebRTC and AVAssetWriter test for the key, not its value).
        const uint32_t attachments = a.begin(cc("dict"));
        if (!key) {
            const uint32_t notSync = a.begin(cc("keyv"));
            stringKey(a, "NotSync");
            plistLeaf(a, cc("bulv"), 'b', nullptr, 1);
            a.end(notSync);
        }
        const uint32_t depends = a.begin(cc("keyv"));
        stringKey(a, "DependsOnOthers");
        plistLeaf(a, cc("bulv"), 'b', nullptr, key ? 0 : 1);
        a.end(depends);
        a.end(attachments);
        a.end(array);
        a.end(sary);
        a.end(top);
        if (!a.ok()) { failed(82, int32_t(size)); error = -12902; }
        else sbufSize = a.size();
    }
    const uint64_t request = __atomic_fetch_add(&s->nextHostRequest, 1, __ATOMIC_RELAXED);
    uint32_t sent = 0;
    bool first = true;
    for (;;) {
        Writer w(message, MaxGuestMessage);
        const uint32_t room = first ? MaxGuestMessage - 48 - 24 - 20 - 20 - 32 - 16 : MaxGuestMessage - 48 - 16;
        const uint32_t chunk = sbufSize - sent < room ? sbufSize - sent : room;
        const bool last = sent + chunk == sbufSize;
        w.header(cc("Eemt"), last ? FlagHostRequest : FlagMore, s->uuid, last ? request : 0);
        if (first) {
            w.s64(cc(",frm"), f.frame);
            w.s32(cc(",err"), error);
            w.u32(cc(",efl"), error ? 3 : 1);   // kVTEncodeInfo_Asynchronous | FrameDropped
            w.uuid(cc(",uui"), f.uuid);
        }
        if (chunk) {
            uint8_t prefix[16];
            put32(prefix, 16 + chunk);
            put32(prefix + 4, cc("para"));
            put32(prefix + 8, cc(",sbf"));
            put32(prefix + 12, cc("=sbf"));
            if (w.size() + 16 + chunk <= MaxGuestMessage) {
                memcpy(message + w.size(), prefix, 16);
                memcpy(message + w.size() + 16, sbuf + sent, chunk);
            }
        }
        const uint32_t length = w.size() + (chunk ? 16 + chunk : 0);
        sent += chunk;
        first = false;
        if (last) {
            IOLockLock(s->lock);
            s->awaitedRequest = request;
            s->replied = false;
            IOLockUnlock(s->lock);
            vt_host_replies = vt_host_replies + 1;
            if (!sendReliable(s, message, length)) {
                IOLockLock(s->lock);
                s->awaitedRequest = 0;
                IOLockUnlock(s->lock);
                ++s->statDropped;
                failed(83, int32_t(request));
                break;
            }
            IOLockLock(s->lock);
            AbsoluteTime deadline;
            clock_interval_to_deadline(2000, kMillisecondScale, &deadline);
            while (!s->replied && !s->stopping)
                if (IOLockSleepDeadline(s->lock, &s->replied, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
            const bool replied = s->replied;
            s->awaitedRequest = 0;
            IOLockUnlock(s->lock);
            if (replied && !error) {
                vt_host_frames_out = vt_host_frames_out + 1;
                ++s->statOut;
                s->lastOutAt = mach_absolute_time();
            } else if (error) {
                ++s->statDropped;
            }
            if (!replied) failed(83, int32_t(request));
            break;
        }
        vt_host_replies = vt_host_replies + 1;
        if (!sendReliable(s, message, length)) {
            ++s->statDropped;
            failed(83, int32_t(request));
            break;
        }
    }
    IOFree(sbuf, capacity);
    IOFree(message, MaxGuestMessage);
}

// Take the result out of the ring before notifying the guest. Its callback can
// queue another frame while the worker is waiting for a reply.
void completeEncodeFrame(Session *s, Session::Frame *frame, const uint8_t *data, uint32_t size, bool key, int32_t error) {
    IOLockLock(s->lock);
    const unsigned slot = unsigned(frame - s->frames);
    const Session::Frame completed = *frame;
    frame->frame = INT64_MIN;
    frame->fed = frame->forceKey = frame->intraOnly = false;
    if (error && !s->finishError) s->finishError = error;
    __atomic_store_n(&s->frameSurfaceIds[slot], 0u, __ATOMIC_RELEASE);
    while (s->frameTail != s->frameHead && s->frames[s->frameTail % MaxEncodeFrames].frame == INT64_MIN) ++s->frameTail;
    IOLockUnlock(s->lock);
    emitEncoded(s, completed, data, size, key, error);
}

unsigned failEncodeFramesUntil(Session *s, unsigned untilHead, int32_t error) {
    unsigned failedCount = 0;
    for (;;) {
        IOLockLock(s->lock);
        Session::Frame completed;
        bool found = false;
        while (s->frameTail != untilHead && int32_t(untilHead - s->frameTail) > 0) {
            const unsigned slot = s->frameTail++ % MaxEncodeFrames;
            Session::Frame &cur = s->frames[slot];
            __atomic_store_n(&s->frameSurfaceIds[slot], 0u, __ATOMIC_RELEASE);
            if (cur.frame == INT64_MIN) continue;
            completed = cur;
            cur.frame = INT64_MIN;
            cur.fed = cur.forceKey = cur.intraOnly = false;
            if (error && !s->finishError) s->finishError = error;
            found = true;
            break;
        }
        IOLockUnlock(s->lock);
        if (!found) return failedCount;
        if (!completed.fed) releaseEncoderSurface(s, completed.view.id);
        emitEncoded(s, completed, nullptr, 0, false, error);
        ++failedCount;
    }
}

unsigned failFedEncodeFramesUntil(Session *s, unsigned untilHead, int32_t error) {
    unsigned failedCount = 0;
    for (;;) {
        IOLockLock(s->lock);
        Session::Frame completed;
        bool found = false;
        for (unsigned i = s->frameTail; i != untilHead && int32_t(untilHead - i) > 0; ++i) {
            const unsigned slot = i % MaxEncodeFrames;
            Session::Frame &cur = s->frames[slot];
            if (cur.frame == INT64_MIN || !cur.fed) continue;
            completed = cur;
            cur.frame = INT64_MIN;
            cur.fed = cur.forceKey = cur.intraOnly = false;
            if (error && !s->finishError) s->finishError = error;
            __atomic_store_n(&s->frameSurfaceIds[slot], 0u, __ATOMIC_RELEASE);
            while (s->frameTail != s->frameHead && s->frames[s->frameTail % MaxEncodeFrames].frame == INT64_MIN) ++s->frameTail;
            found = true;
            break;
        }
        IOLockUnlock(s->lock);
        if (!found) return failedCount;
        emitEncoded(s, completed, nullptr, 0, false, error);
        ++failedCount;
    }
}

void markEncoderFailedLocked(Session *s) {
    s->encFailed = true;
    s->draining = false;
    for (unsigned i = 0; i < OutputBuffers; ++i) {
        s->output[i].queued = false;
        s->encOutputFrame[i] = INT64_MIN;
    }
    for (unsigned i = 0; i < s->captureCount; ++i) s->capture[i].queued = false;
}

void failEncoderSession(Session *s) {
    IOLockLock(s->lock);
    markEncoderFailedLocked(s);
    const unsigned untilHead = s->frameHead;
    IOLockUnlock(s->lock);
    failEncodeFramesUntil(s, untilHead, -12911);
}

// The oldest frame not yet fed, into a free OUTPUT buffer at the VPU's aligned NV12 layout (stride 128, scanline 32).
bool feedFrame(Session *s) {
    if (s->encFailed) {
        if (s->frameTail == s->frameHead) return false;
        const unsigned untilHead = s->frameHead;
        IOLockUnlock(s->lock);
        failEncodeFramesUntil(s, untilHead, -12911);
        IOLockLock(s->lock);
        return true;
    }
    if (s->draining) return false;
    unsigned index = OutputBuffers;
    for (unsigned i = 0; i < OutputBuffers; ++i) if (!s->output[i].queued) { index = i; break; }
    if (index == OutputBuffers) return false;
    bool inFlight = false;
    Session::Frame *f = nullptr;
    unsigned slot = 0;
    for (unsigned i = s->frameTail; i != s->frameHead; ++i) {
        Session::Frame &cand = s->frames[i % MaxEncodeFrames];
        if (cand.frame == INT64_MIN) continue;
        if (cand.fed) {
            // VENC_REQUEST_SYNC_FRAME is session-scoped: serialize intra-only frames (e.g. HEIC tiles)
            // so each tile gets its own IDR even when AllowTemporalCompression=false arrives after esta.
            if (cand.intraOnly) return false;
            inFlight = true;
            continue;
        }
        if (cand.intraOnly && inFlight) return false;
        slot = i % MaxEncodeFrames;
        f = &cand;
        break;
    }
    if (!f) return false;
    f->fed = true;
    s->output[index].queued = true;
    s->encOutputFrame[index] = f->frame;
    const SurfaceView view = f->view;
    const int64_t frame = f->frame;
    const bool forceKey = f->forceKey;
    __atomic_store_n(&s->encSurfaceInUse, view.id, __ATOMIC_RELEASE);
    __atomic_store_n(&s->frameSurfaceIds[slot], 0u, __ATOMIC_RELEASE);
    IOLockUnlock(s->lock);
    Mapped &out = s->output[index];
    const uint32_t w = s->width, h = s->height, codedW = s->encCodedWidth ? s->encCodedWidth : w,
                   codedH = s->encCodedHeight ? s->encCodedHeight : h;
    const uint32_t stride = s->encStride, scanline = s->encScanline;
    const uint32_t need = s->encInputBytes;
    IOMemoryDescriptor *memory = IOMemoryDescriptor::withAddressRange(view.base, view.size, kIODirectionInOut, s->client->task);
    const bool prepared = memory && memory->prepare() == kIOReturnSuccess;
    IOMemoryMap *map = prepared ? memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere) : nullptr;
    const uint8_t *surface = map ? reinterpret_cast<const uint8_t *>(map->getVirtualAddress()) : nullptr;
    const bool boundsOk = surface && stride >= codedW && scanline >= codedH &&
                          uint64_t(stride) * (scanline + scanline / 2u) <= need && need <= out.length &&
                          view.plane[0].offset <= view.size && view.plane[1].offset <= view.size &&
                          view.plane[0].width > 0 && view.plane[1].width > 0 &&
                          view.plane[0].bytesPerRow > 0 && view.plane[1].bytesPerRow > 0;
    const bool copied = boundsOk;
    if (copied) {
        const uint64_t yEnd = (view.plane[1].offset >= view.plane[0].offset && view.plane[1].offset <= view.size)
                                  ? view.plane[1].offset : view.size;
        const uint64_t ySpan = yEnd - view.plane[0].offset;
        uint64_t yValidW = w < view.plane[0].width ? w : view.plane[0].width;
        if (view.plane[0].bytesPerRow < yValidW) yValidW = view.plane[0].bytesPerRow;
        const uint32_t copyW = uint32_t(yValidW);
        const uint64_t availYRows = (!copyW || copyW > ySpan) ? 0 : 1 + (ySpan - copyW) / view.plane[0].bytesPerRow;
        const uint64_t maxYRows = view.plane[0].height < availYRows ? view.plane[0].height : availYRows;
        const uint32_t copyH = h < maxYRows ? h : uint32_t(maxYRows);
        uint8_t *dstY = out.bytes;
        const uint8_t *srcY = surface + view.plane[0].offset;
        for (uint32_t y = 0; y < copyH; ++y) {
            uint8_t *row = dstY + uint64_t(y) * stride;
            memcpy(row, srcY + uint64_t(y) * view.plane[0].bytesPerRow, copyW);
            if (stride > copyW) memset(row + copyW, copyW ? row[copyW - 1] : 16, stride - copyW);
        }
        for (uint32_t y = copyH; y < scanline; ++y) {
            uint8_t *row = dstY + uint64_t(y) * stride;
            if (copyH) memcpy(row, dstY + uint64_t(copyH - 1) * stride, stride);
            else memset(row, 16, stride);
        }
        const uint32_t uvH = (h + 1u) / 2u, uvScan = scanline / 2u;
        const uint32_t uvW = ((w + 1u) / 2u) * 2u;
        const uint64_t uvSpan = view.size - view.plane[1].offset;
        uint64_t uvValidW = view.plane[1].width * 2u;
        if (uvW < uvValidW) uvValidW = uvW;
        if (view.plane[1].bytesPerRow < uvValidW) uvValidW = view.plane[1].bytesPerRow;
        const uint32_t copyUvW = uint32_t(uvValidW) & ~1u;
        const uint64_t availUvRows = (!copyUvW || copyUvW > uvSpan) ? 0 : 1 + (uvSpan - copyUvW) / view.plane[1].bytesPerRow;
        const uint64_t maxUvRows = view.plane[1].height < availUvRows ? view.plane[1].height : availUvRows;
        const uint32_t copyUvH = uvH < maxUvRows ? uvH : uint32_t(maxUvRows);
        uint8_t *dstUV = out.bytes + uint64_t(stride) * scanline;
        const uint8_t *srcUV = surface + view.plane[1].offset;
        for (uint32_t y = 0; y < copyUvH; ++y) {
            uint8_t *row = dstUV + uint64_t(y) * stride;
            memcpy(row, srcUV + uint64_t(y) * view.plane[1].bytesPerRow, copyUvW);
            if (stride > copyUvW) {
                const uint8_t cb = copyUvW >= 2 ? row[copyUvW - 2] : 128;
                const uint8_t cr = copyUvW >= 2 ? row[copyUvW - 1] : 128;
                for (uint32_t x = copyUvW; x + 1 < stride; x += 2) { row[x] = cb; row[x + 1] = cr; }
                if ((stride - copyUvW) & 1u) row[stride - 1] = cb;
            }
        }
        for (uint32_t y = copyUvH; y < uvScan; ++y) {
            uint8_t *row = dstUV + uint64_t(y) * stride;
            if (copyUvH) memcpy(row, dstUV + uint64_t(copyUvH - 1) * stride, stride);
            else memset(row, 128, stride);
        }
    } else {
        failed(84, int32_t(need));
    }
    OSSafeReleaseNULL(map);
    if (prepared) memory->complete();
    OSSafeReleaseNULL(memory);
    __atomic_store_n(&s->encSurfaceInUse, 0u, __ATOMIC_RELEASE);
    releaseEncoderSurface(s, view.id);
    bool submitted = copied;
    if (submitted && forceKey) {
        uint32_t control[2] = {CidForceKeyFrame, 1};
        const int r = ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
        if (r) {
            failed(99, r);
            submitted = false;
        }
    }
    if (submitted) {
        V4l2Buffer b = {};
        b.index = index; b.type = TypeOutputMplane;
        b.sec = frame;
        b.plane.bytesused = need;
        const int r = queueBuffer(s, b, out);
        if (r) {
            failed(85, r);
            submitted = false;
        }
    }
    if (!submitted) {
        IOLockLock(s->lock);
        out.queued = false;
        s->encOutputFrame[index] = INT64_MIN;
        IOLockUnlock(s->lock);
        completeEncodeFrame(s, f, nullptr, 0, false, -12911);
    }
    IOLockLock(s->lock);
    return true;
}

Session::Frame *findFedFrame(Session *s, int64_t frame) {
    for (unsigned i = s->frameTail; i != s->frameHead; ++i) {
        Session::Frame &cand = s->frames[i % MaxEncodeFrames];
        if (cand.frame == frame && cand.fed) return &cand;
    }
    return nullptr;
}

Session::Frame *oldestFedFrame(Session *s) {
    for (unsigned i = s->frameTail; i != s->frameHead; ++i) {
        Session::Frame &cand = s->frames[i % MaxEncodeFrames];
        if (cand.frame != INT64_MIN && cand.fed) return &cand;
    }
    return nullptr;
}

// A coded CAPTURE buffer: flush CPU cache lines first, save parameter sets, hand over length-prefixed NAL units.
void handleCoded(Session *s, unsigned index, uint32_t offset, uint32_t bytesused, uint32_t flags, int64_t frame) {
    Mapped &cap = s->capture[index];
    if (offset > cap.length || bytesused > cap.length - offset) {
        failed(103, int32_t(bytesused));
        IOLockLock(s->lock);
        Session::Frame *f = findFedFrame(s, frame);
        IOLockUnlock(s->lock);
        if (f) completeEncodeFrame(s, f, nullptr, 0, false, -12911);
        return;
    }
    if (cap.buffer) video_flush(cap.buffer, uint64_t(offset) + bytesused);
    const uint8_t *p = cap.bytes + offset, *end = p + bytesused;
    uint8_t *avcc = static_cast<uint8_t *>(IOMalloc(bytesused + 64));
    if (!avcc) {
        failed(104, int32_t(bytesused));
        IOLockLock(s->lock);
        Session::Frame *f = findFedFrame(s, frame);
        IOLockUnlock(s->lock);
        if (f) completeEncodeFrame(s, f, nullptr, 0, false, -12904);
        return;
    }
    uint32_t avccSize = 0;
    bool picture = false, sawParam = false, key = (flags & BufFlagKeyframe) != 0;
    const bool hevc = hevcSession(s);
    while (p < end) {
        const uint8_t *start = p;
        while (start + 3 <= end && !(start[0] == 0 && start[1] == 0 && start[2] == 1)) ++start;
        if (start + 3 > end) break;
        const uint8_t *nal = start + 3, *next = nal;
        while (next + 3 <= end && !(next[0] == 0 && next[1] == 0 && (next[2] == 1 || (next[2] == 0 && next + 3 < end && next[3] == 1)))) ++next;
        if (next + 3 > end) next = end;
        const uint32_t n = uint32_t(next - nal);
        p = next;
        if (!n) continue;
        const unsigned type = hevc ? (nal[0] >> 1) & 0x3f : nal[0] & 0x1f;
        uint8_t *set = nullptr;
        uint32_t *setSize = nullptr;
        if (hevc && type == 32) { set = s->vps; setSize = &s->vpsSize; }
        else if (hevc ? type == 33 : type == 7) { set = s->sps; setSize = &s->spsSize; }
        else if (hevc ? type == 34 : type == 8) { set = s->pps; setSize = &s->ppsSize; }
        if (set) {
            sawParam = true;
            if (n <= 256 && (n != *setSize || memcmp(set, nal, n))) {
                memcpy(set, nal, n);
                *setSize = n;
                s->describedToGuest = false;
            }
            continue;
        }
        if (hevc ? (type == 35) : (type == 9)) continue;   // access unit delimiters
        const bool vcl = hevc ? type < 32 : (type >= 1 && type <= 5);
        if (vcl) { picture = true; if (hevc ? (type >= 16 && type <= 21) : type == 5) key = true; }
        const uint8_t length[4] = {uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
        memcpy(avcc + avccSize, length, 4);
        memcpy(avcc + avccSize + 4, nal, n);
        avccSize += 4 + n;
    }
    IOLockLock(s->lock);
    Session::Frame *f = (picture || !sawParam) ? findFedFrame(s, frame) : nullptr;
    IOLockUnlock(s->lock);
    if (picture && !f) failed(86, int32_t(frame));
    if (f) {
        if (!picture) {
            failed(105, int32_t(frame));
            completeEncodeFrame(s, f, nullptr, 0, false, -12911);
        } else if (f->forceKey && !key) {
            failed(100, int32_t(frame));
            completeEncodeFrame(s, f, nullptr, 0, false, -12911);
        } else {
            if (!s->describedToGuest) s->describedToGuest = describeToGuest(s);
            if (s->describedToGuest) completeEncodeFrame(s, f, avcc, avccSize, key, 0);
            else completeEncodeFrame(s, f, nullptr, 0, false, -12902);
        }
    }
    IOFree(avcc, bytesused + 64);
}

int encoderCommand(Session *s, uint32_t command) {
    uint32_t cmd[10] = {command};
    return ioctl(s, IocEncoderCmd, cmd, sizeof cmd, sizeof cmd);
}

// ecfr's answer, once every frame given is handed over: drain with V4L2_ENC_CMD_STOP; at deadline drop what remains.
// Returns true whenever s->lock was released so the worker re-checks queued frames and events before sleeping.
bool answerEncodeFinish(Session *s) {
    if (!s->finishWanted) return false;
    bool fedAll = true;
    unsigned pendingCount = 0;
    for (unsigned i = s->frameTail; i != s->frameHead; ++i) {
        if (s->frames[i % MaxEncodeFrames].frame != INT64_MIN) {
            ++pendingCount;
            if (!s->frames[i % MaxEncodeFrames].fed) fedAll = false;
        }
    }
    if (!s->encFailed && pendingCount && fedAll && !s->draining && mach_absolute_time() < s->finishDeadline) {
        s->draining = true;
        IOLockUnlock(s->lock);
        const int r = encoderCommand(s, EncCmdStop);
        IOLockLock(s->lock);
        if (r) {
            failed(87, r);
            markEncoderFailedLocked(s);
        }
        return true;
    }
    const bool needWait = pendingCount != 0 || s->draining;
    if (!s->encFailed && needWait && mach_absolute_time() < s->finishDeadline) return false;
    if (!s->encFailed && needWait && pendingCount < s->pendingAtDeadline) {
        s->pendingAtDeadline = pendingCount;
        clock_interval_to_deadline(FinishMs, kMillisecondScale, &s->finishDeadline);
        return false;
    }
    const bool timedOut = !s->encFailed && needWait;
    if (timedOut) {
        failed(106, int32_t(pendingCount));
        markEncoderFailedLocked(s);
    }
    const int32_t finishError = (s->encFailed || timedOut) ? -12911 : s->finishError;
    const unsigned untilHead = s->frameHead;
    FinishBatch batch;
    takeFinishBatchLocked(s, cc("ecfr"), &batch);
    s->finishError = 0;
    IOLockUnlock(s->lock);
    if (finishError) failEncodeFramesUntil(s, untilHead, -12911);
    replyFinishBatch(s->client, batch, finishError);
    IOLockLock(s->lock);
    return true;
}

void endEncodeDrain(Session *s) {
    IOLockLock(s->lock);
    const bool draining = s->draining;
    const bool encFailed = s->encFailed;
    const unsigned untilHead = s->frameHead;
    s->draining = false;
    IOLockUnlock(s->lock);
    if (draining && !encFailed) {
        // Any fed frame not emitted before drain completion will never arrive.
        const unsigned dropped = failFedEncodeFramesUntil(s, untilHead, -12911);
        if (dropped) {
            IOLockLock(s->lock);
            if (!s->finishError) s->finishError = -12911;
            IOLockUnlock(s->lock);
        }
        const int r = encoderCommand(s, EncCmdStart);
        if (r) {
            failed(88, r);
            failEncoderSession(s);
        }
    }
}

void encoderWorkerMain(void *argument, wait_result_t) {
    Session *s = static_cast<Session *>(argument);
    for (;;) {
        IOLockLock(s->lock);
        for (;;) {
            if (s->stopping || s->eventHead != s->eventTail) break;
            if (feedFrame(s)) continue;
            if (answerEncodeFinish(s)) continue;
            if (s->stopping || s->eventHead != s->eventTail) break;
            if (s->finishWanted) IOLockSleepDeadline(s->lock, &s->events, s->finishDeadline, THREAD_UNINT);
            else IOLockSleep(s->lock, &s->events, THREAD_UNINT);
        }
        if (s->stopping) break;
        const Event e = s->events[s->eventTail++ % Session::MaxSessionEvents];
        IOLockUnlock(s->lock);
        if (e.kind == MediaEvtDqbuf && e.type == TypeOutputMplane && e.index < OutputBuffers) {
            IOLockLock(s->lock);
            s->output[e.index].queued = false;
            const int64_t frame = s->encOutputFrame[e.index];
            s->encOutputFrame[e.index] = INT64_MIN;
            const int64_t matchFrame = frame != INT64_MIN ? frame : e.sec;
            Session::Frame *f = (e.flags & BufFlagError) ? findFedFrame(s, matchFrame) : nullptr;
            IOLockUnlock(s->lock);
            if (e.flags & BufFlagError) {
                failed(101, int32_t(matchFrame));
                if (f) completeEncodeFrame(s, f, nullptr, 0, false, -12911);
            }
        } else if (e.kind == MediaEvtDqbuf && e.type == TypeCaptureMplane && e.index < s->captureCount) {
            s->capture[e.index].queued = false;
            if (e.bytesused && !(e.flags & BufFlagError)) {
                handleCoded(s, e.index, e.offset, e.bytesused, e.flags, e.sec);
            } else if (e.flags & BufFlagError) {
                failed(102, int32_t(e.sec));
                IOLockLock(s->lock);
                Session::Frame *f = findFedFrame(s, e.sec);
                if (!f && !e.sec) f = oldestFedFrame(s);
                IOLockUnlock(s->lock);
                if (f) completeEncodeFrame(s, f, nullptr, 0, false, -12911);
            } else if (!e.bytesused && !(e.flags & BufFlagLast)) {
                failed(107, int32_t(e.sec));
                IOLockLock(s->lock);
                Session::Frame *f = findFedFrame(s, e.sec);
                if (!f && !e.sec) f = oldestFedFrame(s);
                IOLockUnlock(s->lock);
                if (f) completeEncodeFrame(s, f, nullptr, 0, false, -12911);
            }
            if (e.flags & BufFlagLast) endEncodeDrain(s);
            IOLockLock(s->lock);
            const bool encFailed = s->encFailed;
            IOLockUnlock(s->lock);
            if (!encFailed && requeueCapture(s, e.index) == 5) failEncoderSession(s);
        } else if (e.kind == MediaEvtEvent && e.type == EventEos) {
            endEncodeDrain(s);
        } else if (e.kind == MediaEvtError) {
            failed(89, 0);
            failEncoderSession(s);
        }
    }
    s->workerRunning = false;
    IOLockWakeup(s->lock, &s->workerRunning, false);
    IOLockUnlock(s->lock);
    thread_terminate(current_thread());
}

// Epba: the pixel buffers the encoder takes (420v or 420f of the session's size, 128-byte stride alignment).
void encoderPixelBufferAttributes(Session *s) {
    Plist *p = new Plist();
    uint8_t buffer[512];
    if (!p) return;
    const int formats[2] = {p->integer(875704438), p->integer(875704422)};   // '420v', '420f'
    const int keys[6] = {p->string("Width"), p->string("Height"), p->string("PixelFormatType"), p->string("BytesPerRowAlignment"),
                         p->string("PlaneAlignment"), p->string("IOSurfaceProperties")};
    const int values[6] = {p->integer(s->width), p->integer(s->height), p->array(formats, 2), p->integer(128), p->integer(64),
                           p->dict(nullptr, nullptr, 0)};
    const int attributes = p->dict(keys, values, 6);
    Writer w(buffer, sizeof buffer);
    w.header(cc("Epba"), 0, s->uuid, 0);
    w.plist(cc(",pba"), *p, attributes);
    sendToGuest(s->client, w, buffer);
    delete p;
}

bool hasSubstr(const char *hay, const char *needle) {
    const size_t n = strlen(needle);
    for (; *hay; ++hay) if (!strncmp(hay, needle, n)) return true;
    return false;
}

void setEncoderProperty(Session *s, const uint8_t *m, uint32_t n) {
    Param key, val;
    char name[96] = "", sval[96] = "";
    if (!s || !param(m, n, cc(",key"), key) || !plistString(key.value, key.size, name, sizeof name)) return;
    const bool hasVal = param(m, n, cc(",val"), val);
    int64_t num = 0;
    if (!strcmp(name, "AverageBitRate")) {
        if (hasVal && plistInt64(val.value, val.size, num) && num > 0) {
            s->encBitrate = num > 100000000 ? 100000000u : uint32_t(num);
            if (s->open && s->encoder && s->outputStreaming) {
                uint32_t control[2] = {CidVideoBitrate, s->encBitrate};
                ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
            }
        }
    } else if (!strcmp(name, "ExpectedFrameRate")) {
        if (hasVal && plistInt64(val.value, val.size, num) && num > 0)
            s->encFps = num > 120 ? 120u : uint32_t(num);
    } else if (!strcmp(name, "MaxKeyFrameInterval")) {
        if (hasVal && plistInt64(val.value, val.size, num) && num >= 0)
            s->encGop = num > 65535 ? 65535u : uint32_t(num);
    } else if (!strcmp(name, "MaxKeyFrameIntervalDuration")) {
        if (hasVal && plistInt64(val.value, val.size, num) && num > 0)
            s->encGopSec = num > 600 ? 600u : uint32_t(num);
    } else if (!strcmp(name, "ProfileLevel")) {
        if (hasVal && plistString(val.value, val.size, sval, sizeof sval)) {
            if (hasSubstr(sval, "Baseline")) s->encProfile = 0;
            else if (hasSubstr(sval, "Main")) s->encProfile = 2;
            else if (hasSubstr(sval, "High")) s->encProfile = 4;
        }
    } else if (!strcmp(name, "AllowTemporalCompression")) {
        bool allow = true;
        if (hasVal && plistBool(val.value, val.size, allow))
            s->encIntraOnly = !allow;
    } else if (!strcmp(name, "H264EntropyMode")) {
        if (hasVal && plistString(val.value, val.size, sval, sizeof sval)) {
            if (hasSubstr(sval, "CAVLC")) s->encCabac = false;
            else if (hasSubstr(sval, "CABAC")) s->encCabac = true;
        }
    } else {
        trace("vt eset %s", name);
    }
}

// esta: the encoder's iris media session, both queues streaming.
int startEncoderImpl(Session *s, const uint8_t *m, uint32_t n, uint32_t &reqWidth, uint32_t &reqHeight) {
    if (!encoderOffered()) return -12906;
    Param size;
    if (!param(m, n, cc(",vdi"), size) || size.size < 8) return -12902;
    const uint32_t width = be32(size.value), height = be32(size.value + 4);
    reqWidth = width;
    reqHeight = height;
    if (!width || !height) return -12902;
    const uint32_t codedWidth = (width + 1u) & ~1u, codedHeight = (height + 1u) & ~1u;
    teardown(s);
    s->lastInputAt = mach_absolute_time();
    s->width = width;
    s->height = height;
    s->encCodedWidth = codedWidth;
    s->encCodedHeight = codedHeight;
    s->spsSize = s->ppsSize = s->vpsSize = 0;
    s->describedToGuest = false;
    s->encFailed = false;
    s->finishError = 0;
    s->frameHead = s->frameTail = 0;
    for (int64_t &id : s->encOutputFrame) id = INT64_MIN;
    s->device = encoderDevice();
    if (s->device == ~0u) return -12908;
    makeRoom(s);
    int r = iris_media_open(s->device, &s->v4l2);
    if (r) { failed(90, r); return -12911; }
    s->open = true;
    auto refuse = [s](int error) { closeDevice(s); return error; };
    registerSession(s);
    s->fast = true;
    uint32_t subscription[8] = {EventEos, 0, 0, 0, 0, 0, 0, 0};
    ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    V4l2Format f = {};
    f.type = TypeCaptureMplane;
    f.width = codedWidth;
    f.height = codedHeight;
    f.pixelformat = hevcSession(s) ? cc("CVEH") : cc("462H");
    f.num_planes = 1;
    r = ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
    if (r) { failed(91, r); return refuse(-12911); }
    f = {};
    f.type = TypeOutputMplane;
    f.width = codedWidth;
    f.height = codedHeight;
    f.pixelformat = cc("21VN");   // V4L2_PIX_FMT_NV12
    f.num_planes = 1;
    r = ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
    if (r) { failed(92, r); return refuse(-12911); }
    f = {};
    f.type = TypeOutputMplane;
    r = ioctl(s, IocGFmt, &f, sizeof f, sizeof f);
    if (r || !f.planes[0].bytesperline || !f.planes[0].sizeimage) { failed(92, r ? r : -1); return refuse(-12911); }
    s->encStride = f.planes[0].bytesperline;
    s->encScanline = f.height;
    s->encInputBytes = f.planes[0].sizeimage;
    const uint32_t fps = s->encFps ? s->encFps : 30;
    uint32_t parm[5] = {TypeOutputMplane, 0, 0, 1, fps};
    ioctl(s, IocSParm, parm, sizeof parm, sizeof parm);
    uint32_t control[2] = {CidVideoBitrate, s->encBitrate ? s->encBitrate : 8000000u};
    ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    const uint32_t gop = s->encIntraOnly ? 1u : (s->encGop ? s->encGop : (s->encGopSec ? s->encGopSec * fps : fps * 2));
    control[0] = CidVideoGopSize; control[1] = gop;
    ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    if (hevcSession(s)) {
        control[0] = CidHevcProfile; control[1] = 0;
        ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    } else {
        control[0] = CidH264Profile; control[1] = s->encProfile;
        ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
        control[0] = CidH264EntropyMode; control[1] = s->encCabac ? 1 : 0;
        ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    }
    uint32_t request[5] = {OutputBuffers, TypeOutputMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || request[0] < OutputBuffers) { failed(93, r ? r : int32_t(request[0])); return refuse(-12904); }
    for (unsigned i = 0; i < OutputBuffers; ++i)
        if (!mapBuffer(s, TypeOutputMplane, i, s->output[i])) return refuse(-12904);
    uint32_t captures[5] = {6, TypeCaptureMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, captures, sizeof captures, sizeof captures);
    if (r || !captures[0]) { failed(94, r); return refuse(-12904); }
    s->captureCount = captures[0] < MaxCaptureBuffers ? captures[0] : MaxCaptureBuffers;
    for (unsigned i = 0; i < s->captureCount; ++i) {
        if (!mapBuffer(s, TypeCaptureMplane, i, s->capture[i])) return refuse(-12904);
        requeueCapture(s, i);
    }
    uint32_t type = TypeOutputMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(95, r); return refuse(-12911); }
    s->outputStreaming = true;
    type = TypeCaptureMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) { failed(96, r); return refuse(-12911); }
    s->captureStreaming = true;
    s->stopping = false;
    s->workerRunning = true;
    if (kernel_thread_start(encoderWorkerMain, s, &s->worker) != KERN_SUCCESS) { s->workerRunning = false; return refuse(-12904); }
    thread_deallocate(s->worker);
    encoderPixelBufferAttributes(s);
    IOLog("video: vt: encoder %u %ux%u (stride %u x %u) %c%c%c%c %u bps %u fps gop %u\n", s->v4l2, width, height,
          s->encStride, s->encScanline, s->codec >> 24, s->codec >> 16, s->codec >> 8, s->codec,
          s->encBitrate, fps, gop);
    return 0;
}

int startEncoder(Session *s, const uint8_t *m, uint32_t n) {
    uint32_t reqWidth = 0, reqHeight = 0;
    const int status = startEncoderImpl(s, m, n, reqWidth, reqHeight);
    IOLog("video: vt: encoder request pid=%d %ux%u %c%c%c%c status=%d\n",
          s->client ? s->client->pid : -1, reqWidth, reqHeight,
          s->codec >> 24, s->codec >> 16, s->codec >> 8, s->codec, status);
    return status;
}

// efrm: the frame's IOSurface looked up on the guest's thread, the copy left to the worker.
int queueEncodeFrame(Session *s, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount) {
    if (!encoderOffered()) return -12903;
    int64_t frame = 0;
    Param pts, duration, uuid, fpr;
    if (!s->outputStreaming || !surfaceCount || !paramS64(m, n, cc(",frm"), frame) || !param(m, n, cc(",pts"), pts) || pts.size < 24 ||
        !param(m, n, cc(",uui"), uuid) || uuid.size < 16) return -12902;
    const bool intraOnly = s->encIntraOnly || s->encGop == 1;
    bool forceKey = intraOnly;
    if (param(m, n, cc(",fpr"), fpr)) {
        bool reqKey = false;
        if (plistDictBool(fpr.value, fpr.size, "ForceKeyFrame", reqKey) && reqKey) forceKey = true;
    }
    SurfaceView view;
    bool surface = false;
    IOLockLock(s->surfaceLock);
    surface = findKnownSurface(s, surfaces[0], view);
    if (surface) {
        ++s->known[s->knownCount - 1].refs;
    } else {
        if (!s->surfaces) s->surfaces = openSurfaceClient(s->client->task);
        IOReturn lookupErr = kIOReturnSuccess;
        surface = s->surfaces && lookupSurface(s->surfaces, surfaces[0], view, nullptr, &lookupErr);
        // ReplayKit also returns BadArgument for an imported surface. Resolve it
        // using the sending process's own IOSurface client and send right.
        if (!surface && s->surfaces && (lookupErr == kIOReturnNotPermitted || lookupErr == kIOReturnBadArgument)) {
            if (!s->holder) s->holder = processSurfaceClient(s->client->pid);
            IOReturn portErr = kIOReturnNotFound;
            surface = s->holder && lookupSurface(s->surfaces, surfaces[0], view, s->holder, &portErr);
            if (!surface) {
                static unsigned reports;
                if (reports++ < 5) IOLog("video: enc surface %u pid %d lookup %#x holder %d port %#x\n",
                    surfaces[0], s->client->pid, lookupErr, !!s->holder, portErr);
            }
        }
        if (surface) rememberSurface(s, surfaces[0], view, 1);
    }
    IOLockUnlock(s->surfaceLock);
    if (!surface) { failed(97, int32_t(surfaces[0])); return -12902; }
    IOLockLock(s->lock);
    s->lastInputAt = mach_absolute_time();
    if (s->encFailed) { IOLockUnlock(s->lock); releaseEncoderSurface(s, view.id); return -12911; }
    if (s->frameHead - s->frameTail >= MaxEncodeFrames) { IOLockUnlock(s->lock); releaseEncoderSurface(s, view.id); failed(98, 0); return -12911; }
    const unsigned slot = s->frameHead++ % MaxEncodeFrames;
    Session::Frame &f = s->frames[slot];
    f.frame = frame;
    memcpy(f.uuid, uuid.value, 16);
    memcpy(f.pts, pts.value, 24);
    if (param(m, n, cc(",dur"), duration) && duration.size >= 24) memcpy(f.duration, duration.value, 24);
    else memset(f.duration, 0, 24);
    f.view = view;
    f.fed = false;
    f.forceKey = forceKey;
    f.intraOnly = intraOnly;
    __atomic_store_n(&s->frameSurfaceIds[slot], view.id, __ATOMIC_RELEASE);
    ++s->statIn;
    IOLockWakeup(s->lock, &s->events, false);
    IOLockUnlock(s->lock);
    vt_host_frames_in = vt_host_frames_in + 1;
    return 0;
}

// --- Requests from the guest -----------------------------------------------------------------------------------------------
Session *findSession(Client *c, const uint8_t *uuid) {
    for (Session *s = c->sessions; s; s = s->next)
        if (!memcmp(s->uuid, uuid, 16)) return s;
    return nullptr;
}

// The iris media session and everything of the device's the session holds (teardown, or its worker when the session idles).
void closeDevice(Session *s) {
    if (s->open) {
        uint32_t type = TypeOutputMplane;
        if (s->outputStreaming) ioctl(s, IocStreamoff, &type, 4, 0);
        type = TypeCaptureMplane;
        if (s->captureStreaming) ioctl(s, IocStreamoff, &type, 4, 0);
        for (Mapped &m : s->output) unmapBuffer(s, m);
        if (s->direct) giveSurfacesBack(s);
        for (Mapped &m : s->capture) unmapBuffer(s, m);
        unregisterSession(s);
        iris_media_close(s->device, s->v4l2);
    }
    s->open = s->outputStreaming = s->captureStreaming = s->fast = s->direct = false;
    s->captureCount = 0;
    // Drop cached IOSurface references when a decoder session idles out without dinv so lingering
    // aerial sessions do not pin retired 4K pool surfaces; resume re-opens s->surfaces on demand.
    if (s->surfaces) {
        IOLockLock(s->surfaceLock);
        s->surfaces->clientClose();
        OSSafeReleaseNULL(s->surfaces);
        s->knownCount = 0;
        IOLockUnlock(s->surfaceLock);
    }
}

void teardown(Session *s) {
    if (s->workerRunning) {
        IOLockLock(s->lock);
        s->stopping = true;
        IOLockWakeup(s->lock, &s->events, false);
        IOLockWakeup(s->lock, &s->replied, false);
        while (s->workerRunning) IOLockSleep(s->lock, &s->workerRunning, THREAD_UNINT);
        IOLockUnlock(s->lock);
        s->stopping = false;
    }
    closeDevice(s);
    s->decodeOrder = false;
    s->sentDemtCount = 0;
    s->idleClosed = s->finished = s->evict = s->resync = false;
    s->evictDrainUntil = 0;
    s->idleDrained = false;
    s->statIn = s->statOut = s->statDropped = 0;
    s->lastOutAt = 0;
    s->shed = 0;
    s->shedAfter = 0;
    while (s->inputTail != s->inputHead) {
        const Session::Input &input = s->inputs[s->inputTail++ % MaxInputs];
        IOFree(input.bytes, input.capacity);
    }
    s->pendingFrames = 0;
    s->outstandingCount = 0;
    s->lastShownUs = INT64_MIN;
    for (Session::FrameTime &t : s->frameTimes) t = {-1, -1};
    s->lastInputUs = INT64_MIN;
    s->minStepUs = INT64_MAX;
    s->steps = 0;
    s->skipLogged = false;
    s->frameHead = s->frameTail = 0;
    s->encFailed = false;
    s->finishError = 0;
    s->encCodedWidth = s->encCodedHeight = 0;
    for (int64_t &id : s->encOutputFrame) id = INT64_MIN;
    s->vpsSize = s->spsSize = s->ppsSize = 0;
    s->describedToGuest = false;
    for (uint32_t &id : s->frameSurfaceIds) __atomic_store_n(&id, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&s->encSurfaceInUse, 0u, __ATOMIC_RELEASE);
    FinishBatch staleFinish;
    IOLockLock(s->lock);
    takeFinishBatchLocked(s, s->encoder ? cc("ecfr") : cc("dfin"), &staleFinish);
    s->draining = false;
    IOLockUnlock(s->lock);
    replyFinishBatch(s->client, staleFinish, -12903);
    if (s->surfaces) {
        IOLockLock(s->surfaceLock);
        s->surfaces->clientClose();
        OSSafeReleaseNULL(s->surfaces);
        s->knownCount = 0;
        IOLockUnlock(s->surfaceLock);
    }
    OSSafeReleaseNULL(s->holder);
}

// dsup/esup: the properties the codec handles, by name, each {PropertyType, ReadWriteStatus}.
void supportedProperties(Client *c, const Header &h) {
    Plist *p = new Plist();
    uint8_t buffer[2048];
    if (!p) return;
    int supported = -1;
    const int kType = p->string("PropertyType"), kRw = p->string("ReadWriteStatus");
    const int tBool = p->string("Boolean"), sRo = p->string("ReadOnly");
    const int typeKeys[2] = {kType, kRw};
    const int boolRoVals[2] = {tBool, sRo};
    const int boolRo = p->dict(typeKeys, boolRoVals, 2);
    if (h.type == cc("dsup")) {
        const int names[1] = {p->string("UsingHardwareAcceleratedVideoDecoder")};
        const int values[1] = {boolRo};
        supported = p->dict(names, values, 1);
    } else {
        const int sRw = p->string("ReadWrite");
        const int tNum = p->string("Number"), tEnum = p->string("Enumeration");
        const int boolRwVals[2] = {tBool, sRw};
        const int numRwVals[2] = {tNum, sRw};
        const int enumRwVals[2] = {tEnum, sRw};
        const int boolRw = p->dict(typeKeys, boolRwVals, 2);
        const int numRw = p->dict(typeKeys, numRwVals, 2);
        const int enumRw = p->dict(typeKeys, enumRwVals, 2);
        const int names[11] = {
            p->string("UsingHardwareAcceleratedVideoEncoder"),
            p->string("AverageBitRate"),
            p->string("MaxKeyFrameInterval"),
            p->string("MaxKeyFrameIntervalDuration"),
            p->string("ExpectedFrameRate"),
            p->string("ProfileLevel"),
            p->string("AllowFrameReordering"),
            p->string("AllowTemporalCompression"),
            p->string("RealTime"),
            p->string("PrioritizeEncodingSpeedOverQuality"),
            p->string("H264EntropyMode"),
        };
        const int values[11] = {boolRo, numRw, numRw, numRw, numRw, enumRw, boolRw, boolRw, boolRw, boolRw, enumRw};
        supported = p->dict(names, values, 11);
    }
    Writer w(buffer, sizeof buffer);
    w.header(h.type, FlagReply, h.uuid, h.request);
    w.s32(cc(",err"), 0);
    w.plist(cc(",sup"), *p, supported);
    sendToGuest(c, w, buffer);
    delete p;
}

bool hevcOffered() {
    static int offered = -1;
    if (offered < 0) {
        int value = 1;
        PE_parse_boot_argn("vt-hevc", &value, sizeof value);
        offered = value != 0;
    }
    return offered != 0;
}

void decoderList(Client *c, const Header &h) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(4096));
    if (p && buffer) {
        static const char *const codecs[2][3] = {
            {"avc1", "com.unixnu.videodecoder.iris.avc", "UniXNU Video Decoder - AVC (iris)"},
            {"hvc1", "com.unixnu.videodecoder.iris.hevc", "UniXNU Video Decoder - HEVC (iris)"},
        };
        int entries[2], count = 0;
        const int offered = decoderDevice() == ~0u ? 0 : hevcOffered() ? 2 : 1;
        for (; count < offered; ++count) {
            const int type = p->string(codecs[count][0]);
            const int keys[5] = {p->string("VTCodecType"), p->string("CMClassImplementationName"), p->string("IsPreferredInternalPlugin"),
                                 p->string("VTRating"), p->string("CMClassImplementationID")};
            const int values[5] = {p->array(&type, 1), p->string(codecs[count][2]), p->boolean(false), p->integer(400), p->string(codecs[count][1])};
            entries[count] = p->dict(keys, values, 5);
        }
        const int list = p->array(entries, count);
        Writer w(buffer, 4096);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",dec"), *p, list);
        w.u32(cc(",ver"), WireVersion);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, 4096);
}

void encoderList(Client *c, const Header &h) {
    Plist *p = new Plist();
    uint8_t *buffer = static_cast<uint8_t *>(IOMallocZero(4096));
    if (p && buffer) {
        static const struct { uint32_t type; const char *name, *id, *description; } codecs[2] = {
            {cc("avc1"), "H.264", "com.unixnu.videoencoder.iris.avc", "UniXNU Video Encoder - AVC (iris)"},
            {cc("hvc1"), "HEVC", "com.unixnu.videoencoder.iris.hevc", "UniXNU Video Encoder - HEVC (iris)"},
        };
        int entries[2] = {};
        const uint32_t offered = encoderDevice() == ~0u ? 0u : hevcOffered() ? 2u : 1u;
        for (uint32_t i = 0; i < offered; ++i) {
            const int keys[5] = {p->string("VTCodecType"), p->string("VTCodecName"), p->string("CMClassImplementationName"),
                                 p->string("VTRating"), p->string("CMClassImplementationID")};
            const int values[5] = {p->integer(codecs[i].type), p->string(codecs[i].name), p->string(codecs[i].description),
                                   p->integer(400), p->string(codecs[i].id)};
            entries[i] = p->dict(keys, values, 5);
        }
        const int list = p->array(entries, offered);
        Writer w(buffer, 4096);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.plist(cc(",enc"), *p, list);
        w.u32(cc(",ver"), WireVersion);
        sendToGuest(c, w, buffer);
    }
    delete p;
    if (buffer) IOFree(buffer, 4096);
}

void createDecoder(Client *c, const Header &h, const uint8_t *m, uint32_t n) {
    int32_t codec = 0;
    paramS32(m, n, cc(",cod"), codec);
    Session *s = findSession(c, h.uuid);
    if (!s) {
        s = new Session();
        if (!s || !(s->lock = IOLockAlloc()) || !(s->surfaceLock = IOLockAlloc())) {
            if (s && s->lock) IOLockFree(s->lock);
            delete s;
            replyStatus(c, h, -12904);
            return;
        }
        s->client = c;
        PE_parse_boot_argn("vt-max-fps", &s->deliveryLimitFps, sizeof s->deliveryLimitFps);
        if (s->deliveryLimitFps > 1000) s->deliveryLimitFps = 0;
        memcpy(s->uuid, h.uuid, 16);
        IOLockLock(c->listLock);
        s->next = c->sessions;
        c->sessions = s;
        IOLockUnlock(c->listLock);
        vt_host_sessions = vt_host_sessions + 1;
    }
    s->codec = uint32_t(codec);
    s->encoder = h.type == cc("+enc");
    Plist *p = new Plist();
    uint8_t buffer[256];
    if (p) {
        const int keys[1] = {p->string("VTHostBuildVersion")};
        const int values[1] = {p->string("UniXNU iris")};
        const int info = p->dict(keys, values, 1);
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), 0);
        w.u32(cc(",ver"), WireVersion);
        w.plist(cc(",hin"), *p, info);
        sendToGuest(c, w, buffer);
    }
    delete p;
}

// Dpba: the pixel buffers the guest should make for this session's frames.
void pixelBufferAttributes(Session *s) {
    Plist *p = new Plist();
    uint8_t buffer[640];
    if (!p) return;
    const int format = p->integer(s->tenBit ? int64_t(cc("x420")) : 875704438);   // 420v
    int ioProps = -1;
    if (directLayout() && s->surfaceAllocSize != 0) {
        const int ioKey = p->string("IOSurfaceAllocSize");
        const int ioVal = p->integer(int64_t(s->surfaceAllocSize));
        ioProps = p->dict(&ioKey, &ioVal, 1);
    } else {
        ioProps = p->dict(nullptr, nullptr, 0);
    }
    const int keys[7] = {p->string("Width"), p->string("Height"), p->string("PixelFormatType"), p->string("BytesPerRowAlignment"),
                         p->string("PlaneAlignment"), p->string("IOSurfaceProperties"), p->string("ExtendedPixelsBottom")};
    // Direct (directLayout): CoreVideo puts the luma 512 bytes into the surface at a plane alignment of 256, and the device takes only
    // page-aligned memory; at 4096 the luma starts at 4096 and the chroma right after its padded rows. IOSurfaceAllocSize guarantees
    // trailing space required by the device without changing visible dimensions, stride, or chroma plane offset.
    const int values[7] = {p->integer(s->width), p->integer(s->height), p->array(&format, 1), p->integer(s->tenBit ? 256 : 128),
                           p->integer(directLayout() ? 4096 : 256),
                           ioProps, p->integer(s->extendBottom)};
    const int attributes = p->dict(keys, values, s->extendBottom ? 7 : 6);
    Writer w(buffer, sizeof buffer);
    w.header(cc("Dpba"), 0, s->uuid, 0);
    w.plist(cc(",pba"), *p, attributes);
    sendToGuest(s->client, w, buffer);
    delete p;
}

// What the decoder is not given, so that VideoToolbox decodes it in software instead: a picture outside the device's sizes, or a
// stream that is not 4:2:0 of 8 bits, or HEVC of 10 (by the avcC's profile, the hvcC's chroma format and bit depths).
bool decodableFormat(const ImageDescription &d) {
    Atom record;
    if (find(d.extensions, d.extensionsSize, cc("avcC"), record)) {
        if (record.size < 4) return false;
        const uint8_t profile = record.body[1];
        return profile == 66 || profile == 77 || profile == 100;   // Baseline, Main, High
    }
    if (find(d.extensions, d.extensionsSize, cc("hvcC"), record)) {
        if (record.size < 23) return false;
        const uint8_t chroma = record.body[16] & 3, lumaDepth = (record.body[17] & 7) + 8, chromaDepth = (record.body[18] & 7) + 8;
        return chroma == 1 && lumaDepth == chromaDepth && (lumaDepth == 8 || lumaDepth == 10);
    }
    return false;
}

bool decodableSize(Session *s, uint32_t pixelformat) {
    uint32_t sizes[11] = {0, pixelformat};   // struct v4l2_frmsizeenum: index, pixel_format, type, stepwise, reserved
    const int r = ioctl(s, IocEnumFramesizes, sizes, sizeof sizes, sizeof sizes);
    if (r) return true;   // a device that does not say lets the codec decide
    const uint32_t minWidth = sizes[3], maxWidth = sizes[4], minHeight = sizes[6], maxHeight = sizes[7];
    const bool fits = s->width >= minWidth && s->width <= maxWidth && s->height >= minHeight && s->height <= maxHeight &&
                      s->width * s->height <= 4096 * 2176;
    if (!fits) trace("%ux%u outside %u..%u x %u..%u", s->width, s->height, minWidth, maxWidth, minHeight, maxHeight);
    return fits;
}

void clearReplay(Session *s) {
    for (unsigned i = 0; i < s->replayCount; ++i) IOFree(s->replay[i].bytes, s->replay[i].size);
    s->replayCount = 0;
    s->replaySize = 0;
    s->replayable = false;
}

// The saved frames given to the device again ahead of the next (the lock held, the device session just started again): decoded
// for the frames after them to refer to, none handed over (not outstanding, emitFrame and feedInput pass them by).
void replayInputs(Session *s) {
    for (unsigned i = 0; i < s->replayCount; ++i) {
        const Session::Saved &saved = s->replay[i];
        const uint32_t prefix = s->parametersSent ? 0 : s->parameterSetsSize;
        uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(prefix + saved.size));
        if (!bytes) return;
        memcpy(bytes, s->parameterSets, prefix);
        memcpy(bytes + prefix, saved.bytes, saved.size);
        s->parametersSent = true;
        s->inputs[s->inputHead++ % MaxInputs] = {saved.frame, bytes, prefix + saved.size, prefix + saved.size, saved.ptsUs, saved.tid};
    }
}

void forgetStartMessage(Session *s) {
    clearReplay(s);
    if (s->startMessage) IOFree(s->startMessage, s->startSize);
    s->startMessage = nullptr;
    s->startSize = 0;
}

void keepStartMessage(Session *s, const uint8_t *m, uint32_t n) {
    if (s->startMessage == m) return;
    forgetStartMessage(s);
    if (!(s->startMessage = static_cast<uint8_t *>(IOMalloc(n)))) return;
    memcpy(s->startMessage, m, n);
    s->startSize = n;
}

int startSession(Session *s, const uint8_t *m, uint32_t n, bool fresh = true);

// A frame for a session whose device session went idle (workerMain): a new one, started as the last dsta did. A stream goes on
// from a sync sample after a dfin (a seek, a loop); a frame before one decodes wrong until the next.
void resumeSession(Session *s) {
    if (!s->startMessage) return;
    // The same stream: the layers kept stay as they were (frames above them were never given, and nothing can refer to them).
    const int64_t minStepUs = s->minStepUs, lastInputUs = s->lastInputUs;
    const unsigned steps = s->steps;
    const int error = startSession(s, s->startMessage, s->startSize, false);
    if (error) failed(90, error);
    s->minStepUs = minStepUs;
    s->lastInputUs = lastInputUs;
    s->steps = steps;
}

// Room for `self`'s device session (SoftDeviceSessions, HardDeviceSessions): the least recently fed other sessions told to let
// theirs go, and waited for -- briefly, and by looking in gTable only: the session may be another process's, gone at any time
// outside gTableLock. Its worker lets go at its next turn and waits on nothing of this thread's. `force`: the device refused
// `self`, the least recently fed other session goes whatever the counts. Whether any went.
bool makeRoom(Session *self, bool force) {
    bool any = false;
    uint64_t idleTicks;
    nanoseconds_to_absolutetime(uint64_t(EvictIdleMs) * 1000000, &idleTicks);
    for (;;) {
        const uint64_t now = mach_absolute_time();
        IOLockLock(gTableLock);
        unsigned open = 0;
        uint64_t activePixels = uint64_t(self->width) * self->height;
        Session *oldest = nullptr, *oldestIdle = nullptr, *oldestDone = nullptr;
        for (Session *s : gTable) {
            if (!s || s == self || !s->open || !s->workerRunning || s->evict) continue;
            ++open;
            activePixels += uint64_t(s->width) * s->height;
            if (s->encoder) continue;   // never evict an active encoder (screen recording)
            if (!oldest || s->lastInputAt < oldest->lastInputAt) oldest = s;
            const bool drainable = s->outstandingCount <= EvictFrames && s->inputHead == s->inputTail;
            if (drainable && (!oldestDone || s->lastInputAt < oldestDone->lastInputAt)) oldestDone = s;
            // Of those idle for EvictIdleMs with every frame fed and at most EvictFrames to come out (drained before it goes),
            // one whose stream finished (dfin) first, then the least recently fed. Not one with more: the player reads a clip in
            // at once and shows it over seconds -- the clip on screen, cut (11-04: its frames failed, the player killed).
            if (now - s->lastInputAt >= idleTicks && drainable &&
                (!oldestIdle || (s->finished && !oldestIdle->finished) ||
                 (s->finished == oldestIdle->finished && s->lastInputAt < oldestIdle->lastInputAt)))
                oldestIdle = s;
        }
        unsigned softCap = SoftDeviceSessions, hardCap = HardDeviceSessions;
        sessionLimits(activePixels, softCap, hardCap);
        // Never one with more than EvictFrames still to hand over, but for a device refusal: the player shows a clip seconds
        // after reading it in, and a clip on screen whose frames all came back without pixels killed it (11-04 on the reference device, v3:
        // dropped or failed alike). Past hardCap, the least recently fed of those, idle or not (it starts again).
        Session *victim = force && !any ? oldest : open >= hardCap ? oldestDone : open >= softCap ? oldestIdle : nullptr;
        if (victim) {
            IOLockLock(victim->lock);
            victim->evict = true;
            IOLockWakeup(victim->lock, &victim->events, false);
            IOLockWakeup(victim->lock, &victim->replied, false);
            IOLockUnlock(victim->lock);
            IOLog("video: vt %u let go (%u open, last %llu ms)\n", victim->v4l2, open,
                  (now - victim->lastInputAt) * EvictIdleMs / idleTicks);
        }
        IOLockUnlock(gTableLock);
        if (!victim) return any;
        any = true;
        for (unsigned waited = 0; waited < 500 + EvictDrainMs; waited += 2) {
            bool registered = false;
            IOLockLock(gTableLock);
            for (Session *s : gTable) registered = registered || s == victim;
            IOLockUnlock(gTableLock);
            if (!registered) break;
            IOSleep(2);
        }
    }
}

// `fresh`: a dsta's (a device refusal then makes room by force, once); not a session started again after it was let go, which
// would take the device from another as often as both get a sync sample.
int startSession(Session *s, const uint8_t *m, uint32_t n, bool fresh) {
    Param fds;
    ImageDescription d;
    if (!param(m, n, cc(",fds"), fds) || !imageDescription(fds.value, fds.size, d)) return -12902;
    if (d.codec != cc("avc1") && d.codec != cc("hvc1") && d.codec != cc("hev1")) return -12906;
    if ((d.codec == cc("hvc1") || d.codec == cc("hev1")) && !hevcOffered()) return -12906;
    if (!decodableFormat(d)) return -12910;   // kVTVideoDecoderUnsupportedDataFormatErr
    if (!parameterSets(s, d)) {
        trace("vt configuration refused: codec %08x extensions %u copied %u capacity %u",
              d.codec, d.extensionsSize, s->parameterSetsSize, s->parameterSetsCapacity);
        return -12909;
    }
    trace("vt configuration: codec %08x NAL bytes %u length %u temporal layers %u delivery limit %u",
          d.codec, s->parameterSetsSize, s->nalLength, s->temporalLayers, s->deliveryLimitFps);
    teardown(s);
    if (fresh) s->goesOn = false;
    s->lastInputAt = mach_absolute_time();
    s->width = d.width;
    s->height = d.height;
    s->parametersSent = false;
    s->pendingFrames = 0;
    s->device = decoderDevice();
    if (s->device == ~0u) return -12906;
    makeRoom(s);
    int r = iris_media_open(s->device, &s->v4l2);
    if (r) { failed(1, r); return -12911; }
    s->open = true;
    // A session that does not start lets its device session go at once (VideoToolbox decodes in software then; held, it was a
    // device session no one would close until the dinv).
    auto refuse = [s](int error) { closeDevice(s); return error; };
    registerSession(s);
    s->fast = true;
    const uint32_t v4l2Codec = d.codec == cc("avc1") ? cc("462H") : cc("CVEH");
    if (!decodableSize(s, v4l2Codec)) { teardown(s); return -12910; }
    uint32_t subscription[8] = {EventSourceChange, 0, 0, 0, 0, 0, 0, 0};
    r = ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    if (r) failed(2, r);
    subscription[0] = EventEos;
    ioctl(s, IocSubscribeEvent, subscription, sizeof subscription, 0);
    V4l2Format f = {};
    f.type = TypeOutputMplane;
    f.width = d.width;
    f.height = d.height;
    f.pixelformat = v4l2Codec;   // V4L2_PIX_FMT_H264 'H264', _HEVC 'HEVC' (little endian)
    f.num_planes = 1;
    f.planes[0].sizeimage = IrisInputBytes;
    r = ioctl(s, IocSFmt, &f, sizeof f, sizeof f);
    if (r) { failed(3, r); return refuse(-12911); }
    // Decode order (display delay 0): every frame out as soon as decoded, as Apple's host gives them (a device without it says
    // EINVAL: display order, every dfrm answered at once as before).
    // vt-order=0 keeps the device's display order (pictures held back until later ones arrive, the tail out at a drain).
    int order = 1;
    PE_parse_boot_argn("vt-order", &order, sizeof order);
    uint32_t control[2] = {CidDecDisplayDelayEnable, 1};
    s->decodeOrder = order && !ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    control[0] = CidDecDisplayDelay;
    control[1] = 0;
    if (s->decodeOrder) s->decodeOrder = !ioctl(s, IocSCtrl, control, sizeof control, sizeof control);
    uint32_t request[5] = {OutputBuffers, TypeOutputMplane, MemoryUserPtr, 0, 0};
    r = ioctl(s, IocReqbufs, request, sizeof request, sizeof request);
    if (r || request[0] < OutputBuffers) { failed(4, r ? r : int32_t(request[0])); return refuse(-12904); }
    for (unsigned i = 0; i < OutputBuffers; ++i)
        if (!mapBuffer(s, TypeOutputMplane, i, s->output[i])) return refuse(-12904);
    uint32_t type = TypeOutputMplane;
    r = ioctl(s, IocStreamon, &type, 4, 0);
    if (r) {
        failed(5, r);
        refuse(0);
        if (fresh && makeRoom(s, true)) return startSession(s, m, n, false);
        return -12911;
    }
    s->outputStreaming = true;
    s->stopping = false;
    s->workerRunning = true;
    if (kernel_thread_start(workerMain, s, &s->worker) != KERN_SUCCESS) { s->workerRunning = false; return refuse(-12904); }
    thread_deallocate(s->worker);
    s->extendBottom = directLayout() ? ((s->height + 31) & ~31u) - s->height : 0;
    if (directLayout()) {
        const uint32_t rowAlign = s->tenBit ? 256u : 128u;
        const uint32_t estStride = ((s->width << s->tenBit) + rowAlign - 1) & ~(rowAlign - 1);
        const uint32_t estHeight = s->height + s->extendBottom;
        const uint64_t estRaw = (uint64_t(estStride) * estHeight * 3) / 2;
        s->surfaceAllocSize = 4096ULL + ((estRaw + 4095ULL) & ~4095ULL);
    } else {
        s->surfaceAllocSize = 0;
    }
    pixelBufferAttributes(s);
    IOLog("video: vt: session %u %ux%u %c%c%c%c\n", s->v4l2, s->width, s->height, d.codec >> 24, d.codec >> 16, d.codec >> 8, d.codec);
    return 0;
}

// The presentation time of a sample buffer's first sample, in microseconds, from its stia (CMSampleTimingInfo: duration,
// presentation and decode CMTime, each value int64, timescale int32, flags uint32, epoch int64, little endian); -1 if none.
int64_t presentationUs(const Atom &sbuf) {
    Atom stia;
    if (!find(sbuf.body, sbuf.size, cc("stia"), stia) || stia.size < 48) return -1;
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    memcpy(&value, stia.body + 24, 8);
    memcpy(&timescale, stia.body + 32, 4);
    memcpy(&flags, stia.body + 36, 4);
    if (!(flags & 1) || timescale <= 0 || value < 0) return -1;   // kCMTimeFlags_Valid
    return value / timescale * 1000000 + value % timescale * 1000000 / timescale;
}

// Whether a sample is a sync sample: its first VCL NAL unit an HEVC IRAP picture (types 16-23) or an H.264 IDR one (5).
bool syncSample(const Session *s, const uint8_t *p, const uint8_t *end) {
    while (uint32_t(end - p) > s->nalLength) {
        uint32_t length = 0;
        for (uint32_t i = 0; i < s->nalLength; ++i) length = length << 8 | p[i];
        p += s->nalLength;
        if (!length || length > uint32_t(end - p)) return false;
        if (hevcSession(s)) {
            const unsigned type = (p[0] >> 1) & 0x3f;
            if (type < 32) return type >= 16 && type <= 23;
        } else {
            const unsigned type = p[0] & 0x1f;
            if (type >= 1 && type <= 5) return type == 5;
        }
        p += length;
    }
    return false;
}

// dfrm: the frame's NAL units as Annex B, kept for the worker (selector 3 never waits for an OUTPUT buffer). `sample`: what ,sbf has.
int queueFrame(Session *s, int64_t frame, const uint8_t *sample, uint32_t size);

// A dfrm: a synchronous one, in decode order, answered after its frame's Demt (answerFrame: Deferred); otherwise answered by the
// caller with what queueFrame says, at once.
constexpr int Deferred = 1;
int queueFrameAnswered(Session *s, int64_t frame, const uint8_t *sample, uint32_t size, uint64_t request, bool sync) {
    IOLockLock(s->lock);
    const bool deferred = sync && s->decodeOrder && s->syncReplyCount < MaxSyncReplies;
    if (deferred) s->syncReplies[s->syncReplyCount++] = {frame, request, 0, false};
    IOLockUnlock(s->lock);
    const int error = queueFrame(s, frame, sample, size);
    if (!deferred && !sync && !error) {
        // Asynchronous: answered once fewer than AsyncInFlight of the session's frames are out.
        IOLockLock(s->lock);
        const bool held = s->decodeOrder && asyncOut(s) > AsyncInFlight && s->syncReplyCount < MaxSyncReplies;
        if (held) s->syncReplies[s->syncReplyCount++] = {frame, request, 0, true};
        IOLockUnlock(s->lock);
        if (!held) return 0;
        releaseAsync(s);   // a frame handed over meanwhile
        return Deferred;
    }
    if (!deferred) return error;
    if (error) answerFrame(s, frame, error);   // never queued: answered now (nothing if a Demt answered it already)
    return Deferred;
}

// A piece of a sample that comes in several dfrm: the first has the frame's ID and flags, all of them bytes of ,sbf's.
int32_t takePiece(Session *s, const uint8_t *m, uint32_t n) {
    auto &whole = s->pieces;
    Param sbf;
    if (!param(m, n, cc(",sbf"), sbf)) return -12902;
    if (!whole.size) {
        paramS64(m, n, cc(",frm"), whole.frame);
        paramS32(m, n, cc(",dfl"), whole.flags);
    }
    if (sbf.size > (16u << 20) - whole.size) return -12902;
    if (whole.size + sbf.size > whole.capacity) {
        const uint32_t capacity = whole.size + sbf.size + (4u << 20);
        uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
        if (!bytes) return -12904;
        if (whole.size) memcpy(bytes, whole.bytes, whole.size);
        if (whole.bytes) IOFree(whole.bytes, whole.capacity);
        whole.bytes = bytes;
        whole.capacity = capacity;
    }
    memcpy(whole.bytes + whole.size, sbf.value, sbf.size);
    whole.size += sbf.size;
    return 0;
}
void forgetPieces(Session *s) {
    if (s->pieces.bytes) IOFree(s->pieces.bytes, s->pieces.capacity);
    s->pieces = {};
}

int queueFrame(Session *s, int64_t frame, const uint8_t *sample, uint32_t size) {
    IOLockLock(s->lock);   // the worker's idle close reads them
    s->lastInputAt = mach_absolute_time();
    if (s->finished) s->goesOn = true;
    s->finished = false;
    s->idleDrained = false;
    IOLockUnlock(s->lock);
    Atom sbuf, sdat;
    if (!sample || !find(sample, size, cc("sbuf"), sbuf) || !find(sbuf.body, sbuf.size, cc("sdat"), sdat)) return -12902;
    const bool sync = syncSample(s, sdat.body, sdat.body + sdat.size);
    // Its device session let go, or behind: nothing till a sync sample, which (re)starts the device session as the dsta did.
    // A session let go with every frame since its last sync sample kept starts again at any frame, from those.
    if (s->resync) {
        if (!sync && !(s->idleClosed && s->replayable && s->replayCount)) {
            handOverDropped(s, frame, false);
            vt_host_frames_in = vt_host_frames_in + 1;
            return 0;
        }
        if (s->idleClosed) {
            if (s->lastInputAt >= s->resumeAfter) resumeSession(s);
            if (!s->outputStreaming) {   // the device would not: a sync sample a second later tries again
                s->idleClosed = s->resync = true;
                if (s->lastInputAt >= s->resumeAfter) {
                    uint64_t second;
                    nanoseconds_to_absolutetime(1000000000ULL, &second);
                    s->resumeAfter = s->lastInputAt + second;
                }
                handOverDropped(s, frame, false);
                vt_host_frames_in = vt_host_frames_in + 1;
                return 0;
            }
            if (!sync) {
                IOLockLock(s->lock);
                replayInputs(s);
                IOLockUnlock(s->lock);
            }
            IOLog("video: vt %u again at %lld (%u replayed)\n", s->v4l2, frame,
                  sync ? 0 : s->replayCount);
        }
        s->resync = false;
    }
    if (!s->outputStreaming) return -12902;
    const uint32_t capacity = sdat.size + (s->nalLength < 4 ? sdat.size : 0) + (s->parametersSent ? 0 : s->parameterSetsSize) + 64;
    uint8_t *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
    if (!bytes) return -12904;
    uint32_t at = 0;
    const uint8_t start[4] = {0, 0, 0, 1};
    if (!s->parametersSent) {
        memcpy(bytes, s->parameterSets, s->parameterSetsSize);
        at = s->parameterSetsSize;
        s->parametersSent = true;
    }
    const uint32_t prefix = at;
    const uint8_t *p = sdat.body, *end = sdat.body + sdat.size;
    // The temporal layer of the frame's first VCL NAL unit (HEVC types 0-31; nuh_temporal_id_plus1 the low 3 bits of byte 2).
    uint8_t tid = 0;
    bool vcl = !hevcSession(s);
    while (uint32_t(end - p) > s->nalLength) {
        uint32_t length = 0;
        for (uint32_t i = 0; i < s->nalLength; ++i) length = length << 8 | p[i];
        p += s->nalLength;
        if (length > uint32_t(end - p) || at + 4 + length > capacity) { failed(7, int32_t(length)); break; }
        if (!vcl && length >= 2 && ((p[0] >> 1) & 0x3f) < 32) { vcl = true; tid = (p[1] & 7) ? uint8_t((p[1] & 7) - 1) : 0; }
        memcpy(bytes + at, start, 4);
        memcpy(bytes + at + 4, p, length);
        at += 4 + length;
        p += length;
    }
    IOLockLock(s->lock);
    const int64_t ptsUs = presentationUs(sbuf);
    if (ptsUs >= 0 && s->lastInputUs != INT64_MIN) {
        const int64_t step = ptsUs > s->lastInputUs ? ptsUs - s->lastInputUs : s->lastInputUs - ptsUs;
        if (step > 0 && step < 1000000) { if (step < s->minStepUs) s->minStepUs = step; ++s->steps; }
    }
    if (ptsUs >= 0) s->lastInputUs = ptsUs;
    if (tid > keptLayer(s)) {
        // Z0 here and now: handed over as dropped on the player's own thread, which is held back by it -- queued, the 7 in 8
        // the device never sees outran the worker and filled MaxInputs (-12911) at the player's 4000-5000 frames a second.
        // VideoToolbox takes frames back in any order (decode order is not output order).
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        handOverDropped(s, frame, false);
        vt_host_frames_skipped = vt_host_frames_skipped + 1;
        vt_host_frames_in = vt_host_frames_in + 1;
        return 0;
    }
    if (!s->decodeOrder && s->inputHead - s->inputTail >= MaxBacklog && hevcSession(s) && s->temporalLayers >= 2 && keptLayer(s) > 0 &&
        s->lastInputAt >= s->shedAfter) {
        // Behind: one temporal layer more given up; feedInput hands over the frames of it already waiting, as dropped.
        ++s->shed;
        uint64_t wait;
        nanoseconds_to_absolutetime(uint64_t(ShedMs) * 1000000, &wait);
        s->shedAfter = s->lastInputAt + wait;
        const unsigned kept = keptLayer(s), waiting = s->inputHead - s->inputTail;
        IOLockUnlock(s->lock);
        IOLog("video: vt %u behind (%u): keeps layers 0-%u\n", s->v4l2, waiting, kept);
        IOLockLock(s->lock);
    }
    if (s->inputHead - s->inputTail >= MaxInputs) {
        IOLockUnlock(s->lock);
        IOFree(bytes, capacity);
        failed(6, 0);
        return -12911;
    }
    // Kept for a start again: from a sync sample on, while all fit.
    if (sync) { clearReplay(s); s->replayable = true; }
    if (s->replayable) {
        uint8_t *copy = nullptr;
        if (s->replayCount < MaxReplay && s->replaySize + (at - prefix) <= MaxReplayBytes &&
            (copy = static_cast<uint8_t *>(IOMalloc(at - prefix)))) {
            memcpy(copy, bytes + prefix, at - prefix);
            s->replay[s->replayCount++] = {frame, copy, at - prefix, ptsUs, tid};
            s->replaySize += at - prefix;
        } else {
            clearReplay(s);
        }
    }
    s->inputs[s->inputHead++ % MaxInputs] = {frame, bytes, at, capacity, ptsUs, tid};
    ++s->pendingFrames;
    ++s->statIn;
    if (s->outstandingCount < MaxInputs) s->outstanding[s->outstandingCount++] = frame;
    IOLockWakeup(s->lock, &s->events, false);
    IOLockUnlock(s->lock);
    vt_host_frames_in = vt_host_frames_in + 1;
    return 0;
}

}  // namespace

extern "C" {

// Whether there is a decoder or encoder: the transport publishes Apple's driver only then.
bool vt_host_available(void) { return decoderDevice() != ~0u || encoderDevice() != ~0u; }

void *vt_host_client_open(void *transport, bool (*send)(void *, const uint8_t *, uint32_t), task_t task, int pid) {
    if (!gTableLock) {
        IOLock *lock = IOLockAlloc();
        if (!OSCompareAndSwapPtr(nullptr, lock, &gTableLock)) IOLockFree(lock);
    }
    Client *c = new Client();
    if (!c) return nullptr;
    c->transport = transport;
    c->send = send;
    c->task = task;
    c->pid = pid;
    c->lock = IOLockAlloc();
    c->listLock = IOLockAlloc();
    c->sessions = nullptr;
    return c;
}

void vt_host_client_close(void *host) {
    Client *c = static_cast<Client *>(host);
    if (!c) return;
    for (;;) {
        IOLockLock(c->listLock);
        Session *s = c->sessions;
        if (s) c->sessions = s->next;
        IOLockUnlock(c->listLock);
        if (!s) break;
        teardown(s);
        answerAllFrames(s, -12903);
        IOLockFree(s->lock);
        IOLockFree(s->surfaceLock);
        forgetStartMessage(s);
        delete s;
    }
    if (c->lock) IOLockFree(c->lock);
    if (c->listLock) IOLockFree(c->listLock);
    delete c;
}

// One message from the guest, on the guest's thread, with the IDs of the IOSurfaces that came with it.
int vt_host_message(void *host, const uint8_t *m, uint32_t n, const uint32_t *surfaces, unsigned surfaceCount) {
    Client *c = static_cast<Client *>(host);
    Header h;
    if (!c || !header(m, n, h)) return -1;
    // The guest's replies to the host's requests (Dbuf, Demt).
    if (h.flags & FlagGuestReply) {
        IOLockLock(c->listLock);
        Session *s = findSession(c, h.uuid);
        if (!s) { IOLockUnlock(c->listLock); return 0; }
        int32_t error = 0;
        paramS32(m, n, cc(",err"), error);
        Param uuid;
        SurfaceView view;
        bool surface = false;
        const bool hasUuid = h.type == cc("Dbuf") && !error && param(m, n, cc(",uui"), uuid) && uuid.size >= 16;
        if (hasUuid && surfaceCount) {
            IOLockLock(s->surfaceLock);
            surface = findKnownSurface(s, surfaces[0], view);
            if (!surface) {
                if (!s->surfaces) s->surfaces = openSurfaceClient(c->task);
                IOReturn lookupErr = kIOReturnSuccess;
                surface = s->surfaces && lookupSurface(s->surfaces, surfaces[0], view, nullptr, &lookupErr);
                // A pool another process made (WebKit's: the task may not look it up by ID, kIOReturnNotPermitted): through the
                // process's own client, as an efrm's frame.
                if (!surface && s->surfaces && (lookupErr == kIOReturnNotPermitted || lookupErr == kIOReturnBadArgument)) {
                    if (!s->holder) s->holder = processSurfaceClient(c->pid);
                    surface = s->holder && lookupSurface(s->surfaces, surfaces[0], view, s->holder);
                }
                if (surface) rememberSurface(s, surfaces[0], view);
            }
            IOLockUnlock(s->surfaceLock);
            if (!surface) failed(42, int32_t(surfaces[0]));
        }
        bool matched = false;
        IOLockLock(s->lock);
        if (s->awaitedRequest == h.request) {
            s->replyError = error;
            s->replyHasUuid = hasUuid;
            s->replyHasSurface = surface;
            if (hasUuid) memcpy(s->replyUuid, uuid.value, 16);
            if (surface) s->replySurface = view;
            s->replied = true;
            matched = true;
            IOLockWakeup(s->lock, &s->replied, false);
        }
        IOLockUnlock(s->lock);
        if (!matched && hasUuid) {
            uint8_t lateUuid[16];
            memcpy(lateUuid, uuid.value, 16);
            forgetSurfaces(s, &lateUuid, 1);
        }
        if (h.type == cc("Demt")) {
            answerFrame(s, 0, 0, h.request);   // a dropped frame's sent from here (sendDemt)
            forgetDemt(s, h.request);
            releaseAsync(s);
        }
        IOLockUnlock(c->listLock);
        return 0;
    }
    IOLockLock(c->lock);
    Session *s = findSession(c, h.uuid);
    switch (h.type) {
    case cc("decs"): decoderList(c, h); break;
    case cc("encs"): encoderList(c, h); break;
    case cc("+enc"): createDecoder(c, h, m, n); break;
    case cc("eset"):
        if (s) setEncoderProperty(s, m, n);
        replyStatus(c, h, 0);
        break;
    case cc("emul"): case cc("epfr"):
        replyStatus(c, h, 0);
        break;
    case cc("esta"): replyStatus(c, h, s ? startEncoder(s, m, n) : -12903); break;
    case cc("efrm"): {
        const int error = s ? queueEncodeFrame(s, m, n, surfaces, surfaceCount) : -12903;
        uint8_t buffer[128];
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), error);
        w.u32(cc(",inf"), 1);
        sendToGuest(c, w, buffer);
        break;
    }
    case cc("ecfr"):
        if (s && s->workerRunning) {
            enqueueExtraFinish(s, c, h, true);
        } else {
            int32_t err = 0;
            if (s) {
                IOLockLock(s->lock);
                err = s->encFailed ? -12911 : s->finishError;
                s->finishError = 0;
                IOLockUnlock(s->lock);
            }
            replyStatus(c, h, err);
        }
        break;
    case cc("einv"):
        if (s) logEnd(s, "einv");
        if (s) teardown(s);
        replyStatus(c, h, 0);
        break;
    case cc("-enc"):
        if (s) {
            logEnd(s, "-enc");
            teardown(s);
            IOLockLock(c->listLock);
            for (Session **at = &c->sessions; *at; at = &(*at)->next)
                if (*at == s) { *at = s->next; break; }
            IOLockUnlock(c->listLock);
            IOLockFree(s->lock);
            IOLockFree(s->surfaceLock);
            forgetStartMessage(s);
            delete s;
        }
        break;
    case cc("+dec"): createDecoder(c, h, m, n); break;
    case cc("dset"): replyStatus(c, h, 0); break;
    case cc("dmul"): replyStatus(c, h, 0); break;
    case cc("dsta"): {
        const int error = s ? startSession(s, m, n) : -12903;
        if (!error) keepStartMessage(s, m, n);
        replyStatus(c, h, error);
        break;
    }
    case cc("dsup"): case cc("esup"):
        supportedProperties(c, h);
        break;
    case cc("dcop"): case cc("ecop"): {
        Param key;
        char name[96] = "";
        if (param(m, n, cc(",key"), key)) plistString(key.value, key.size, name, sizeof name);
        Plist *p = new Plist();
        uint8_t buffer[192];
        int val = -1;
        if (p) {
            if (!strcmp(name, h.type == cc("dcop") ? "UsingHardwareAcceleratedVideoDecoder" : "UsingHardwareAcceleratedVideoEncoder"))
                val = p->boolean(true);
            else if (h.type == cc("ecop") && !strcmp(name, "AllowFrameReordering"))
                val = p->boolean(false);
            else if (h.type == cc("ecop") && s && !strcmp(name, "AllowTemporalCompression"))
                val = p->boolean(!s->encIntraOnly);
            else if (h.type == cc("ecop") && s && !strcmp(name, "AverageBitRate"))
                val = p->integer(s->encBitrate);
            else if (h.type == cc("ecop") && s && !strcmp(name, "ExpectedFrameRate"))
                val = p->integer(s->encFps);
        }
        if (p && val >= 0) {
            Writer w(buffer, sizeof buffer);
            w.header(h.type, FlagReply, h.uuid, h.request);
            w.s32(cc(",err"), 0);
            w.plist(cc(",val"), *p, val);
            sendToGuest(c, w, buffer);
        } else {
            replyStatus(c, h, -12900);
        }
        delete p;
        break;
    }
    case cc("dfrm"): {
        // ,dfl: kVTDecodeFrame_EnableAsynchronousDecompression the low bit; absent, 0 (synchronous).
        int64_t frame = 0;
        int32_t flags = 0;
        Param sample;
        if (s && ((h.flags & FlagMore) || s->pieces.size)) {
            const int32_t lost = takePiece(s, m, n);
            if (lost) { forgetPieces(s); failed(9, lost); }
            if (h.flags & FlagMore) break;           // (nothing awaits an answer to it)
            frame = s->pieces.frame;
            flags = s->pieces.flags;
            sample.value = s->pieces.bytes;
            sample.size = s->pieces.size;
        } else {
            paramS64(m, n, cc(",frm"), frame);
            paramS32(m, n, cc(",dfl"), flags);
            param(m, n, cc(",sbf"), sample);
        }
        const bool sync = !(flags & 1);
        if (s && !s->dflLogged) {
            s->dflLogged = true;
            IOLog("video: vt %u first dfrm ,dfl %d (%s, %s order)\n", s->v4l2, flags, sync ? "sync" : "async",
                  s->decodeOrder ? "decode" : "display");
        }
        const int error = s ? queueFrameAnswered(s, frame, sample.value, sample.size, h.request, sync) : -12903;
        if (s) forgetPieces(s);
        if (error == Deferred) break;
        uint8_t buffer[128];
        Writer w(buffer, sizeof buffer);
        w.header(h.type, FlagReply, h.uuid, h.request);
        w.s32(cc(",err"), error);
        w.u32(cc(",inf"), sync ? 0 : 1);
        sendToGuest(c, w, buffer);
        break;
    }
    case cc("dfin"):
        if (s && s->workerRunning) {
            enqueueExtraFinish(s, c, h, false);
        } else {
            replyStatus(c, h, 0);
        }
        break;
    case cc("dinv"):
        if (s) logEnd(s, "dinv");
        if (s) teardown(s);
        if (s) answerAllFrames(s, -12903);   // kVTInvalidSessionErr: never coming (not at startSession's teardown: a resume's)
        replyStatus(c, h, 0);
        break;
    case cc("-dec"):
        if (s) {
            logEnd(s, "-dec");
            teardown(s);
            answerAllFrames(s, -12903);
            IOLockLock(c->listLock);
            for (Session **at = &c->sessions; *at; at = &(*at)->next)
                if (*at == s) { *at = s->next; break; }
            IOLockUnlock(c->listLock);
            IOLockFree(s->lock);
            IOLockFree(s->surfaceLock);
            forgetStartMessage(s);
            delete s;
        }
        break;
    default:
        vt_host_unknown = vt_host_unknown + 1;
        vt_host_last_unknown = h.type;
        if (h.flags & FlagRequest) replyStatus(c, h, -12900);
        break;
    }
    IOLockUnlock(c->lock);
    return 0;
}

}  // extern "C"
