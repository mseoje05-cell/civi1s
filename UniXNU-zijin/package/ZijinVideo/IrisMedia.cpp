/* SPDX-License-Identifier: GPL-2.0-only */
/* The decoder as a stateful V4L2 decoder device (IrisMedia.h), after UniXNU/QcomIris's file of this name. One table of sessions
 * under the device's lock (video_lock), which every session call needs. The firmware's callbacks arrive with that lock held, so they
 * only note what happened in a ring; the event thread hands the ring's entries to the sink with no lock held, which lets the sink
 * take the client's own locks and the client call back in. */
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <string.h>
#include "VideoDevice.h"
#include "IrisMedia.h"

namespace {
enum : uint32_t {
    IocGFmt = 4, IocSFmt = 5, IocReqbufs = 8, IocQuerybuf = 9, IocQbuf = 15, IocStreamon = 18, IocStreamoff = 19, IocGCtrl = 27,
    IocSCtrl = 28, IocEnumFramesizes = 74, IocSubscribeEvent = 90, IocDecoderCmd = 96,
    TypeCaptureMplane = 9, TypeOutputMplane = 10, MemoryUserPtr = 2,
    EventEos = 2, EventSourceChange = 5,
    BufFlagKeyframe = 0x8, BufFlagError = 0x40, BufFlagLast = 0x00100000,
    CidMinBuffersForCapture = 0x00980927, CidDisplayDelay = 0x00990b8d, CidDisplayDelayEnable = 0x00990b8e,
    DecCmdStart = 0, DecCmdStop = 1,
    EvtError = 0, EvtDqbuf = 1, EvtEvent = 2,
    FourccH264 = 0x34363248, FourccHevc = 0x43564548, FourccNv12 = 0x3231564e, FourccP010 = 0x30313050,
    FrmsizeStepwise = 3,
};
/* Linux errno values, as the ioctls return them. */
enum : int { Enoent = 2, Eio = 5, Enomem = 12, Ebusy = 16, Enodev = 19, Einval = 22, Enotty = 25 };


struct V4l2Buffer {   /* struct v4l2_buffer, then one struct v4l2_plane */
    uint32_t index, type, bytesused, flags, field, pad0;
    int64_t sec, usec;
    uint8_t timecode[16];
    uint32_t sequence, memory;
    uint64_t m;
    uint32_t length, reserved2, request_fd, pad1;
    struct { uint32_t bytesused, length; uint64_t m; uint32_t data_offset, reserved[11]; } plane;
};
static_assert(sizeof(V4l2Buffer) == 88 + 64, "v4l2_buffer + v4l2_plane");
struct V4l2Format {   /* struct v4l2_format with v4l2_pix_format_mplane */
    uint32_t type, pad;
    uint32_t width, height, pixelformat, field, colorspace;
    struct { uint32_t sizeimage, bytesperline; uint16_t reserved[6]; } planes[8];
    uint8_t num_planes, flags, ycbcr, quantization, xfer, reserved[7];
    uint8_t rest[200 - 192];
};
static_assert(sizeof(V4l2Format) == 208, "v4l2_format");

constexpr unsigned MaxSessions = 8, MaxInputs = 8, MaxCaptures = 32, RingSize = 256;
/* linux: venus/hfi_platform_v6.c, iris_platform_gen1.c: up to 4096x2176, or as many pixels upright */
constexpr uint32_t MinSide = 128, MaxSide = 4096, MaxPixels = 4096 * 2176;

struct Slot {
    VideoBuffer map;             /* the client's memory in the video processor's address space */
    uint64_t user;               /* the client's plane address, echoed when the buffer comes back */
    uint32_t length;
    bool queued;
};
struct Media {
    struct iris_session iris;    /* first: ofIris() */
    bool used, entered, failed, delayEnabled;
    uint32_t delay, id;
    enum iris_codec codec;
    bool inputOn, outputOn, haveInfo;
    uint32_t inCount, outCount;
    Slot in[MaxInputs], out[MaxCaptures];
};
struct Note {   /* what the event thread hands to the sink */
    uint32_t kind, session;
    V4l2Buffer buffer;
    uint32_t event;
};

Media gTable[MaxSessions];
uint32_t gNextId = 1;
Note gRing[RingSize];
uint32_t gHead, gTail;          /* under the device's lock */
bool gThreadStarted;
void (*gSink)(void *, const uint8_t *, uint32_t);
void *gSinkContext;

IOLock *lock() { return video_lock(); }
Media *find(uint32_t id) {
    for (Media &m : gTable) if (m.used && m.id == id) return &m;
    return nullptr;
}
Media *ofIris(struct iris_session *is) { return reinterpret_cast<Media *>(is); }

/* The lock held: a note for the event thread. A full ring drops the note and fails the session, which the client then closes. */
void note(const Note &n) {
    if (gHead - gTail >= RingSize) {
        Media *m = find(n.session);
        if (m) m->failed = true;
        return;
    }
    gRing[gHead++ % RingSize] = n;
    IOLockWakeup(lock(), &gRing, true);
}
void noteEvent(Media *m, uint32_t kind, uint32_t event) {
    Note n = {};
    n.kind = kind; n.session = m->id; n.event = event;
    note(n);
}
void noteBuffer(Media *m, uint32_t type, uint32_t index, const Slot &slot, uint32_t bytesused, uint32_t flags, uint64_t timestamp) {
    Note n = {};
    n.kind = EvtDqbuf; n.session = m->id;
    V4l2Buffer &b = n.buffer;
    b.index = index; b.type = type; b.flags = flags; b.memory = MemoryUserPtr; b.length = 1;
    b.sec = int64_t(timestamp);
    b.plane.bytesused = bytesused; b.plane.length = slot.length; b.plane.m = slot.user;
    note(n);
}

void eventThread(void *, wait_result_t) {
    IOLock *l = lock();
    IOLockLock(l);
    for (;;) {
        while (gHead == gTail) IOLockSleep(l, &gRing, THREAD_UNINT);
        const Note n = gRing[gTail++ % RingSize];
        void (*sink)(void *, const uint8_t *, uint32_t) = gSink;
        void *context = gSinkContext;
        IOLockUnlock(l);
        if (sink) {
            uint8_t bytes[8 + sizeof(V4l2Buffer)];
            memcpy(bytes, &n.kind, 4);
            memcpy(bytes + 4, &n.session, 4);
            uint32_t size = 8;
            if (n.kind == EvtDqbuf) {
                memcpy(bytes + 8, &n.buffer, sizeof n.buffer);
                size += sizeof n.buffer;
            }
            else if (n.kind == EvtEvent) { memcpy(bytes + 8, &n.event, 4); size += 4; }
            sink(context, bytes, size);
        }
        IOLockLock(l);
    }
}

void unmapSlot(Slot &slot) {
    video_unmap(&slot.map);
    slot = Slot();
}
void unmapQueue(Media *m, bool input) {
    Slot *slots = input ? m->in : m->out;
    const unsigned count = input ? MaxInputs : MaxCaptures;
    for (unsigned i = 0; i < count; ++i) unmapSlot(slots[i]);
}

void closeIris(Media *m) {
    if (!m->entered) return;
    iris_session_close(&m->iris);
    video_leave(&m->iris);
    m->entered = false;
}

/* ---- the ioctls (the lock held) ---- */
int setFormat(Media *m, V4l2Format *f) {
    if (f->type != TypeOutputMplane) return Einval;   /* the CAPTURE format is the firmware's (NV12 at its alignment) */
    if (m->entered) return Ebusy;
    if (f->pixelformat == FourccH264) m->codec = IrisH264;
    else if (f->pixelformat == FourccHevc) m->codec = IrisHevc;
    else return Einval;
    if (f->width < MinSide || f->height < MinSide || f->width > MaxSide || f->height > MaxSide || f->width * f->height > MaxPixels) return Einval;
    if (!video_enter(&m->iris)) return Ebusy;
    m->entered = true;
    /* (its messages are found by its number, also while it is being opened) */
    if (iris_session_open(&m->iris, m->id, m->codec, f->width, f->height)) { closeIris(m); return Eio; }
    f->num_planes = 1;
    f->planes[0].sizeimage = IrisInputBytes;
    f->planes[0].bytesperline = 0;
    return 0;
}
int getFormat(Media *m, V4l2Format *f) {
    const uint32_t type = f->type;
    memset(f, 0, sizeof *f);
    f->type = type;
    f->num_planes = 1;
    if (type != TypeCaptureMplane || !m->haveInfo) return Einval;
    f->width = m->iris.stream.output_width;      /* the width aligned to 128, as the stride is */
    f->height = m->iris.stream.output_height;    /* the scanlines: the height aligned to 32, the chroma plane after them */
    f->pixelformat = m->iris.stream.ten_bit ? FourccP010 : FourccNv12;
    f->planes[0].bytesperline = m->iris.stream.output_width << m->iris.stream.ten_bit;
    f->planes[0].sizeimage = m->iris.stream.output_bytes;
    return 0;
}
int requestBuffers(Media *m, uint32_t *request) {   /* struct v4l2_requestbuffers: count, type, memory, capabilities, flags */
    const bool input = request[1] == TypeOutputMplane;
    if (!input && request[1] != TypeCaptureMplane) return Einval;
    if (request[2] != MemoryUserPtr) return Einval;
    if (input ? m->inputOn : m->outputOn) return Ebusy;
    unmapQueue(m, input);
    uint32_t count = request[0];
    if (input) {
        if (count > MaxInputs) count = MaxInputs;
        m->inCount = count;
    } else {
        if (count && !m->haveInfo) return Einval;
        if (count && count < m->iris.stream.output_count) count = m->iris.stream.output_count;
        if (count > MaxCaptures) count = MaxCaptures;
        m->outCount = count;
    }
    request[0] = count;
    return 0;
}
int queryBuffer(Media *m, V4l2Buffer *b) {
    const bool input = b->type == TypeOutputMplane;
    if (!input && b->type != TypeCaptureMplane) return Einval;
    if (b->index >= (input ? m->inCount : m->outCount)) return Einval;
    b->memory = MemoryUserPtr;
    b->length = 1;
    b->plane.length = input ? uint32_t(IrisInputBytes) : m->iris.stream.output_bytes;
    return 0;
}
int queueHeld(Media *m) {
    for (unsigned i = 0; i < m->outCount; ++i) {
        Slot &slot = m->out[i];
        if (slot.map.memory && slot.queued && iris_session_queue_output(&m->iris, i, slot.map.address)) { slot.queued = false; return Eio; }
    }
    return 0;
}
int streamOn(Media *m, uint32_t type) {
    if (type == TypeOutputMplane) {
        if (!m->entered) return Einval;
        if (m->inputOn) return 0;
        if (iris_session_start_input(&m->iris)) return Eio;
        m->inputOn = true;
        return 0;
    }
    if (type != TypeCaptureMplane || !m->haveInfo) return Einval;
    if (m->outputOn) return 0;
    if (iris_session_start_output(&m->iris)) return Eio;
    m->outputOn = true;
    return queueHeld(m);         /* the buffers queued before the port streamed go to the firmware now */
}
/* Both ports at once, whichever is named: nobody goes on with one of them. */
int streamOff(Media *m, uint32_t type) {
    if (type != TypeOutputMplane && type != TypeCaptureMplane) return Einval;
    if (m->entered && m->iris.state != IrisStopped) iris_session_stop(&m->iris);
    m->inputOn = m->outputOn = false;
    for (Slot &slot : m->in) slot.queued = false;   /* the firmware holds none any more */
    for (Slot &slot : m->out) slot.queued = false;
    m->failed = true;
    return 0;
}
int decoderCommand(Media *m, const uint32_t *cmd) {
    if (!m->inputOn || !m->outputOn) return Einval;   /* nothing decoded yet: the client ends the drain itself */
    if (cmd[0] == DecCmdStop) return m->iris.draining ? 0 : iris_session_drain(&m->iris) ? Eio : 0;
    if (cmd[0] != DecCmdStart) return Einval;
    if (!m->iris.paused) { m->iris.draining = false; return 0; }
    return iris_session_resume(&m->iris) ? Eio : queueHeld(m);
}
int getControl(Media *m, uint32_t *control) {   /* struct v4l2_control: id, value */
    if (control[0] != CidMinBuffersForCapture || !m->haveInfo) return Einval;
    control[1] = m->iris.stream.output_count;
    return 0;
}
/* V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY_ENABLE with a delay of 0: the pictures in decode order, each as soon as it is decoded
 * (before the input streams). Any other delay is the firmware's own: display order. */
int setControl(Media *m, uint32_t *control) {   /* struct v4l2_control: id, value */
    if (!m->entered || m->inputOn) return Einval;
    if (control[0] == CidDisplayDelayEnable) m->delayEnabled = control[1] != 0;
    else if (control[0] == CidDisplayDelay) m->delay = control[1];
    else return Einval;
    m->iris.decode_order = m->delayEnabled && !m->delay;
    return 0;
}
int enumFramesizes(uint32_t *sizes) {   /* struct v4l2_frmsizeenum: index, pixel_format, type, stepwise (6), reserved */
    if (sizes[0]) return Einval;
    if (sizes[1] != FourccH264 && sizes[1] != FourccHevc) return Einval;
    sizes[2] = FrmsizeStepwise;
    sizes[3] = MinSide; sizes[4] = MaxSide; sizes[5] = 1;
    sizes[6] = MinSide; sizes[7] = MaxSide; sizes[8] = 1;
    return 0;
}
}   // namespace

/* ---- the session's callbacks (the lock held) ---- */
extern "C" {
void iris_input_done(struct iris_session *is, uint32_t index, bool error) {
    Media *m = ofIris(is);
    if (index >= m->inCount || !m->in[index].queued) return;
    m->in[index].queued = false;
    noteBuffer(m, TypeOutputMplane, index, m->in[index], 0, error ? uint32_t(BufFlagError) : 0, 0);
}
void iris_output_done(struct iris_session *is, const struct iris_frame *f) {
    Media *m = ofIris(is);
    if (f->index >= m->outCount || !m->out[f->index].queued) return;
    m->out[f->index].queued = false;
    const uint32_t flags = (f->error ? uint32_t(BufFlagError) : 0) | (f->keyframe ? uint32_t(BufFlagKeyframe) : 0) |
                           (f->last ? uint32_t(BufFlagLast) : 0);
    noteBuffer(m, TypeCaptureMplane, f->index, m->out[f->index], f->bytes, flags, f->timestamp);
}
void iris_stream_known(struct iris_session *is) {
    Media *m = ofIris(is);
    if (!is->stream.supported) {        /* not 8 bits, or interlaced: the client is to decode it another way */
        m->failed = true;
        noteEvent(m, EvtError, 0);
        return;
    }
    m->haveInfo = true;
    noteEvent(m, EvtEvent, EventSourceChange);
}
void iris_session_failed(struct iris_session *is) {
    Media *m = ofIris(is);
    m->failed = true;
    noteEvent(m, EvtError, 0);
}
}

bool iris_media_is_up(unsigned device) { return device == IrisMediaDecoder && video_ready(); }

void iris_media_set_sink(unsigned device, void (*sink)(void *, const uint8_t *, uint32_t), void *context) {
    if (device != IrisMediaDecoder || !video_ready()) return;
    IOLockLock(lock());
    gSink = sink;
    gSinkContext = context;
    const bool start = !gThreadStarted;
    gThreadStarted = true;
    IOLockUnlock(lock());
    if (start) {
        thread_t thread;
        if (kernel_thread_start(eventThread, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    }
}

int iris_media_open(unsigned device, uint32_t *session) {
    if (!iris_media_is_up(device) || !session) return Enodev;
    IOLockLock(lock());
    Media *m = nullptr;
    for (Media &candidate : gTable) if (!candidate.used) { m = &candidate; break; }
    if (m) {
        memset(m, 0, sizeof *m);
        m->used = true;
        m->id = gNextId++;
        if (!gNextId) gNextId = 1;
        *session = m->id;
    }
    IOLockUnlock(lock());
    return m ? 0 : Ebusy;
}

int iris_media_close(unsigned device, uint32_t session) {
    if (device != IrisMediaDecoder) return Enodev;
    IOLockLock(lock());
    Media *m = find(session);
    if (m) {
        closeIris(m);
        unmapQueue(m, true);
        unmapQueue(m, false);
        m->used = false;
    }
    IOLockUnlock(lock());
    return m ? 0 : Enoent;
}

int iris_media_ioctl(unsigned device, uint32_t session, uint32_t code, void *payload, uint32_t out, uint32_t in) {
    if (device != IrisMediaDecoder || !payload) return Enodev;
    const uint32_t size = out > in ? out : in;
    IOLockLock(lock());
    Media *m = find(session);
    int r = Enotty;
    if (!m) r = Enoent;
    else if (m->failed && code != IocStreamoff) r = Eio;
    else switch (code) {
    case IocSFmt: r = size >= sizeof(V4l2Format) ? setFormat(m, static_cast<V4l2Format *>(payload)) : Einval; break;
    case IocGFmt: r = size >= sizeof(V4l2Format) ? getFormat(m, static_cast<V4l2Format *>(payload)) : Einval; break;
    case IocReqbufs: r = size >= 20 ? requestBuffers(m, static_cast<uint32_t *>(payload)) : Einval; break;
    case IocQuerybuf: r = size >= sizeof(V4l2Buffer) ? queryBuffer(m, static_cast<V4l2Buffer *>(payload)) : Einval; break;
    case IocStreamon: r = size >= 4 ? streamOn(m, *static_cast<uint32_t *>(payload)) : Einval; break;
    case IocStreamoff: r = size >= 4 ? streamOff(m, *static_cast<uint32_t *>(payload)) : Einval; break;
    case IocGCtrl: r = size >= 8 ? getControl(m, static_cast<uint32_t *>(payload)) : Einval; break;
    case IocSCtrl: r = size >= 8 ? setControl(m, static_cast<uint32_t *>(payload)) : Einval; break;
    case IocEnumFramesizes: r = size >= 44 ? enumFramesizes(static_cast<uint32_t *>(payload)) : Einval; break;
    case IocSubscribeEvent: r = 0; break;   /* source changes and the end of a drain are always reported */
    case IocDecoderCmd: r = size >= 4 ? decoderCommand(m, static_cast<uint32_t *>(payload)) : Einval; break;
    default: break;
    }
    IOLockUnlock(lock());
    return r;
}

int iris_media_qbuf(unsigned device, uint32_t session, void *v4l2_buffer, IOMemoryDescriptor *memory) {
    if (device != IrisMediaDecoder || !v4l2_buffer || !memory) return Enodev;
    V4l2Buffer *b = static_cast<V4l2Buffer *>(v4l2_buffer);
    IOLockLock(lock());
    Media *m = find(session);
    int r = 0;
    if (!m) r = Enoent;
    else if (m->failed) r = Eio;
    else {
        const bool input = b->type == TypeOutputMplane;
        const unsigned count = input ? m->inCount : b->type == TypeCaptureMplane ? m->outCount : 0;
        const uint32_t need = input ? uint32_t(IrisInputBytes) : m->haveInfo ? m->iris.stream.output_bytes : 0;
        if (b->index >= count || !need || b->plane.length < need || memory->getLength() < need) r = Einval;
        else {
            Slot &slot = (input ? m->in : m->out)[b->index];
            if (slot.queued) r = Ebusy;
            else {
                if (slot.map.memory && slot.map.memory != memory) unmapSlot(slot);
                if (!slot.map.memory) {
                    if (!video_map(memory, need, &slot.map)) r = Enomem;
                    /* newly given memory: nothing of the CPU's may be written back over what the VPU writes later */
                    else if (!input) video_flush(memory, need);
                }
                if (!r) {
                    slot.user = b->plane.m;
                    slot.length = need;
                    if (input) {
                        if (!m->inputOn || b->plane.bytesused > need) r = Einval;
                        else {
                            video_flush(memory, b->plane.bytesused);
                            if (iris_session_queue_input(&m->iris, b->index, slot.map.address, b->plane.bytesused, uint64_t(b->sec))) r = Eio;
                            else slot.queued = true;
                        }
                    } else if (!m->outputOn || m->iris.paused) {
                        slot.queued = true;   /* held until the port streams or the decoder resumes */
                    } else if (iris_session_queue_output(&m->iris, b->index, slot.map.address)) r = Eio;
                    else slot.queued = true;
                }
            }
        }
    }
    IOLockUnlock(lock());
    return r;
}
