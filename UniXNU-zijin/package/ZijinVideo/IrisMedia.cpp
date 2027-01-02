/* SPDX-License-Identifier: GPL-2.0-only */
/* The decoder as a stateful V4L2 decoder device (IrisMedia.h), after UniXNU/QcomIris's file of this name. One table of sessions
 * under the device's lock (video_lock), which every session call needs. The firmware's callbacks arrive with that lock held, so they
 * only note what happened in a ring; the event thread hands the ring's entries to the sink with no lock held, which lets the sink
 * take the client's own locks and the client call back in. */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <string.h>
#include "VideoDevice.h"
#include "IrisMedia.h"

namespace {
enum : uint32_t {
    IocGFmt = 4, IocSFmt = 5, IocReqbufs = 8, IocQuerybuf = 9, IocQbuf = 15, IocStreamon = 18, IocStreamoff = 19,
    IocSParm = 22, IocGCtrl = 27, IocSCtrl = 28, IocEnumFramesizes = 74, IocEncoderCmd = 77,
    IocSubscribeEvent = 90, IocDecoderCmd = 96,
    TypeCaptureMplane = 9, TypeOutputMplane = 10, MemoryUserPtr = 2,
    EventEos = 2, EventSourceChange = 5,
    BufFlagKeyframe = 0x8, BufFlagError = 0x40, BufFlagLast = 0x00100000,
    CidMinBuffersForCapture = 0x00980927,
    CidVideoGopSize = 0x009909cb, CidVideoBitrate = 0x009909cf, CidForceKeyFrame = 0x009909e5,
    CidH264EntropyMode = 0x00990a65, CidH264Profile = 0x00990a6b, CidHevcProfile = 0x00990b67,
    CidDisplayDelay = 0x00990b8d, CidDisplayDelayEnable = 0x00990b8e,
    DecCmdStart = 0, DecCmdStop = 1, EncCmdStart = 0, EncCmdStop = 1,
    EvtError = 0, EvtDqbuf = 1, EvtEvent = 2,
    FourccH264 = 0x34363248, FourccHevc = 0x43564548, FourccNv12 = 0x3231564e, FourccP010 = 0x30313050,
    FrmsizeStepwise = 3,
    HfiH264ProfileBaseline = 0x1, HfiH264ProfileMain = 0x2, HfiH264ProfileHigh = 0x4,
    HfiHevcProfileMain = 0x1,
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
    uint32_t bytesused;          /* for input buffers queued before encoder start */
    uint64_t timestamp;
    bool queued;
};
struct Media {
    struct iris_session iris;    /* first: ofIris() */
    unsigned device;
    bool used, encoder, entered, failed, delayEnabled;
    uint32_t delay, id;
    enum iris_codec codec;
    uint32_t encWidth, encHeight, encBitrate, encFps, encGop, encProfile;
    bool encCabac;
    bool inputOn, outputOn, haveInfo;
    uint32_t inCount, outCount;
    Slot in[MaxInputs], out[MaxCaptures];
};
struct Note {   /* what the event thread hands to the sink */
    uint32_t device, kind, session;
    V4l2Buffer buffer;
    uint32_t event;
};

Media gTable[MaxSessions];
uint32_t gNextId = 1;
Note gRing[RingSize];
uint32_t gHead, gTail;          /* under the device's lock */
bool gThreadStarted;
void (*gSink[IrisMediaDevices])(void *, const uint8_t *, uint32_t);
void *gSinkContext[IrisMediaDevices];

struct SelfTest {
    uint32_t session;
    IOBufferMemoryDescriptor *outBuf[4];
    uint32_t outFrames, outKeys, outBytes, outErrors, inDone;
    bool inFree[2], outFree[4], lastSeen, failed;
} gTest;

IOLock *lock() { return video_lock(); }
Media *find(unsigned device, uint32_t id) {
    for (Media &m : gTable) if (m.used && m.device == device && m.id == id) return &m;
    return nullptr;
}
Media *ofIris(struct iris_session *is) { return reinterpret_cast<Media *>(is); }

/* The lock held: a note for the event thread. A full ring drops the note and fails the session, which the client then closes. */
void note(const Note &n) {
    if (gHead - gTail >= RingSize) {
        Media *m = find(n.device, n.session);
        if (m) m->failed = true;
        return;
    }
    gRing[gHead++ % RingSize] = n;
    IOLockWakeup(lock(), &gRing, true);
}
void noteEvent(Media *m, uint32_t kind, uint32_t event) {
    Note n = {};
    n.device = m->device; n.kind = kind; n.session = m->id; n.event = event;
    note(n);
}
void noteBuffer(Media *m, uint32_t type, uint32_t index, const Slot &slot, uint32_t bytesused, uint32_t offset, uint32_t flags,
                uint64_t timestamp) {
    Note n = {};
    n.device = m->device; n.kind = EvtDqbuf; n.session = m->id;
    V4l2Buffer &b = n.buffer;
    b.index = index; b.type = type; b.flags = flags; b.memory = MemoryUserPtr; b.length = 1;
    b.sec = int64_t(timestamp);
    b.plane.bytesused = bytesused; b.plane.length = slot.length; b.plane.m = slot.user; b.plane.data_offset = offset;
    note(n);
}

void eventThread(void *, wait_result_t) {
    IOLock *l = lock();
    IOLockLock(l);
    for (;;) {
        while (gHead == gTail) IOLockSleep(l, &gRing, THREAD_UNINT);
        const Note n = gRing[gTail++ % RingSize];
        if (gTest.session && n.session == gTest.session) {
            if (n.kind == EvtError) {
                gTest.failed = true;
            } else if (n.kind == EvtDqbuf && n.buffer.type == TypeOutputMplane && n.buffer.index < 2) {
                gTest.inFree[n.buffer.index] = true;
                ++gTest.inDone;
            } else if (n.kind == EvtDqbuf && n.buffer.type == TypeCaptureMplane && n.buffer.index < 4) {
                const uint32_t idx = n.buffer.index, bytes = n.buffer.plane.bytesused, off = n.buffer.plane.data_offset;
                gTest.outFree[idx] = true;
                if (n.buffer.flags & BufFlagError) ++gTest.outErrors;
                if (n.buffer.flags & BufFlagLast) gTest.lastSeen = true;
                if (bytes && gTest.outBuf[idx]) {
                    IOBufferMemoryDescriptor *buf = gTest.outBuf[idx];
                    ++gTest.outFrames;
                    if (n.buffer.flags & BufFlagKeyframe) ++gTest.outKeys;
                    gTest.outBytes += bytes;
                    IOLockUnlock(l);
                    video_flush(buf, uint64_t(off) + bytes);
                    const uint8_t *p = static_cast<const uint8_t *>(buf->getBytesNoCopy()) + off;
                    if (gTest.outFrames <= 5) {
                        printf("video: enc test frame %u: %u bytes off %u flags %#x ts %lld [%02x %02x %02x %02x %02x %02x %02x %02x]\n",
                               gTest.outFrames, bytes, off, n.buffer.flags, n.buffer.sec,
                               bytes > 0 ? p[0] : 0, bytes > 1 ? p[1] : 0, bytes > 2 ? p[2] : 0, bytes > 3 ? p[3] : 0,
                               bytes > 4 ? p[4] : 0, bytes > 5 ? p[5] : 0, bytes > 6 ? p[6] : 0, bytes > 7 ? p[7] : 0);
                    }
                    IOLockLock(l);
                }
            }
            IOLockWakeup(l, &gTest, true);
            continue;
        }
        void (*sink)(void *, const uint8_t *, uint32_t) = n.device < IrisMediaDevices ? gSink[n.device] : nullptr;
        void *context = n.device < IrisMediaDevices ? gSinkContext[n.device] : nullptr;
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
uint32_t roundUp(uint32_t value, uint32_t align) { return (value + align - 1) / align * align; }

int setFormat(Media *m, V4l2Format *f) {
    if (m->encoder) {
        if (m->entered || m->inputOn || m->outputOn) return Ebusy;
        const uint32_t w = roundUp(f->width, 2u), h = roundUp(f->height, 2u);
        if (w < MinSide || h < MinSide || w > MaxSide || h > MaxSide || w * h > MaxPixels) return Einval;
        if (f->type == TypeCaptureMplane) {
            if (f->pixelformat == FourccH264) m->codec = IrisH264;
            else if (f->pixelformat == FourccHevc) m->codec = IrisHevc;
            else return Einval;
            m->encWidth = w;
            m->encHeight = h;
            f->width = w;
            f->height = h;
            f->num_planes = 1;
            f->planes[0].bytesperline = 0;
            f->planes[0].sizeimage = iris_enc_output_bytes(w, h);
            return 0;
        }
        if (f->type == TypeOutputMplane) {
            if (f->pixelformat != FourccNv12) return Einval;
            m->encWidth = w;
            m->encHeight = h;
            f->width = w;
            f->height = h;
            f->num_planes = 1;
            f->planes[0].bytesperline = roundUp(w, 128u);
            f->planes[0].sizeimage = iris_enc_input_bytes(w, h);
            return 0;
        }
        return Einval;
    }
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
    if (m->encoder) {
        if (!m->encWidth || !m->encHeight) return Einval;
        if (type == TypeOutputMplane) {
            f->width = m->encWidth;
            f->height = roundUp(m->encHeight, 32u);
            f->pixelformat = FourccNv12;
            f->planes[0].bytesperline = roundUp(m->encWidth, 128u);
            f->planes[0].sizeimage = iris_enc_input_bytes(m->encWidth, m->encHeight);
            return 0;
        }
        if (type == TypeCaptureMplane) {
            f->width = m->encWidth;
            f->height = m->encHeight;
            f->pixelformat = m->codec == IrisHevc ? FourccHevc : FourccH264;
            f->planes[0].bytesperline = 0;
            f->planes[0].sizeimage = iris_enc_output_bytes(m->encWidth, m->encHeight);
            return 0;
        }
        return Einval;
    }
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
    } else if (m->encoder) {
        if (count && (!m->encWidth || !m->encHeight)) return Einval;
        if (count && count < 4) count = 4;
        if (count > MaxCaptures) count = MaxCaptures;
        m->outCount = count;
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
    if (m->encoder) {
        if (!m->encWidth || !m->encHeight) return Einval;
        b->plane.length = input ? iris_enc_input_bytes(m->encWidth, m->encHeight)
                                : iris_enc_output_bytes(m->encWidth, m->encHeight);
    } else {
        b->plane.length = input ? uint32_t(IrisInputBytes) : m->iris.stream.output_bytes;
    }
    return 0;
}
int queueHeld(Media *m) {
    for (unsigned i = 0; i < m->outCount; ++i) {
        Slot &slot = m->out[i];
        if (slot.map.memory && slot.queued && iris_session_queue_output(&m->iris, i, slot.map.address)) { slot.queued = false; return Eio; }
    }
    if (m->encoder) {
        for (unsigned i = 0; i < m->inCount; ++i) {
            Slot &slot = m->in[i];
            if (slot.map.memory && slot.queued &&
                iris_session_queue_input(&m->iris, i, slot.map.address, slot.bytesused, slot.timestamp)) {
                slot.queued = false;
                return Eio;
            }
        }
    }
    return 0;
}
int streamOn(Media *m, uint32_t type) {
    if (m->encoder) {
        if (type != TypeOutputMplane && type != TypeCaptureMplane) return Einval;
        if (!m->encWidth || !m->encHeight) return Einval;
        if (type == TypeOutputMplane) m->inputOn = true;
        else m->outputOn = true;
        if (!m->inputOn || !m->outputOn) return 0;
        if (m->entered) return 0;
        if (!video_enter(&m->iris)) {
            if (type == TypeOutputMplane) m->inputOn = false;
            else m->outputOn = false;
            return Ebusy;
        }
        m->entered = true;
        if (iris_session_open_encoder(&m->iris, m->id, m->codec, m->encWidth, m->encHeight)) {
            closeIris(m);
            m->inputOn = m->outputOn = false;
            return Eio;
        }
        if (m->encBitrate) m->iris.bitrate = m->encBitrate;
        if (m->encFps) m->iris.fps = m->encFps;
        if (m->encGop) m->iris.gop_size = m->encGop;
        if (m->encProfile) m->iris.profile = m->encProfile;
        m->iris.cabac = m->encCabac;
        if (iris_session_start_encoder(&m->iris)) {
            closeIris(m);
            m->inputOn = m->outputOn = false;
            return Eio;
        }
        return queueHeld(m);
    }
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
    if (m->encoder || !m->inputOn || !m->outputOn) return Einval;
    if (cmd[0] == DecCmdStop) return m->iris.draining ? 0 : iris_session_drain(&m->iris) ? Eio : 0;
    if (cmd[0] != DecCmdStart) return Einval;
    if (!m->iris.paused) { m->iris.draining = false; return 0; }
    return iris_session_resume(&m->iris) ? Eio : queueHeld(m);
}
int encoderCommand(Media *m, const uint32_t *cmd) {
    if (!m->encoder || !m->entered || !m->inputOn || !m->outputOn) return Einval;
    if (cmd[0] == EncCmdStop) return m->iris.draining ? 0 : iris_session_drain(&m->iris) ? Eio : 0;
    if (cmd[0] != EncCmdStart) return Einval;
    if (!m->iris.paused) { m->iris.draining = false; return 0; }
    return iris_session_resume(&m->iris) ? Eio : queueHeld(m);
}
int setParm(Media *m, const uint32_t *parm) {   /* struct v4l2_streamparm: type, cap, mode, num, den */
    if (!m->encoder || (parm[0] != TypeOutputMplane && parm[0] != TypeCaptureMplane)) return Einval;
    if (!parm[3] || !parm[4]) return Einval;
    uint32_t fps = parm[4] / parm[3];
    if (!fps) fps = 1;
    if (fps > 120) fps = 120;
    m->encFps = fps;
    return 0;
}
int getControl(Media *m, uint32_t *control) {   /* struct v4l2_control: id, value */
    if (m->encoder || control[0] != CidMinBuffersForCapture || !m->haveInfo) return Einval;
    control[1] = m->iris.stream.output_count;
    return 0;
}
/* Decoder: V4L2_CID_MPEG_VIDEO_DEC_DISPLAY_DELAY(_ENABLE). Encoder: bitrate, GOP, profile, entropy, force key frame. */
int setControl(Media *m, uint32_t *control) {   /* struct v4l2_control: id, value */
    if (m->encoder) {
        switch (control[0]) {
        case CidVideoBitrate:
            m->encBitrate = control[1];
            return m->entered ? (iris_session_enc_set_bitrate(&m->iris, control[1]) ? Eio : 0) : 0;
        case CidForceKeyFrame:
            return m->entered ? (iris_session_enc_request_sync(&m->iris) ? Eio : 0) : 0;
        case CidVideoGopSize:
            if (m->entered) return Ebusy;
            m->encGop = control[1];
            return 0;
        case CidH264EntropyMode:
            if (m->entered) return Ebusy;
            m->encCabac = control[1] != 0;
            return 0;
        case CidH264Profile:
            if (m->entered) return Ebusy;
            m->encProfile = control[1] == 0 || control[1] == 1 ? HfiH264ProfileBaseline
                          : control[1] == 2 ? HfiH264ProfileMain : HfiH264ProfileHigh;
            return 0;
        case CidHevcProfile:
            if (m->entered) return Ebusy;
            m->encProfile = HfiHevcProfileMain;
            return 0;
        default:
            return Einval;
        }
    }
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
    noteBuffer(m, TypeOutputMplane, index, m->in[index], 0, 0, error ? uint32_t(BufFlagError) : 0, m->in[index].timestamp);
}
void iris_output_done(struct iris_session *is, const struct iris_frame *f) {
    Media *m = ofIris(is);
    if (f->index >= m->outCount || !m->out[f->index].queued) return;
    m->out[f->index].queued = false;
    const uint32_t flags = (f->error ? uint32_t(BufFlagError) : 0) | (f->keyframe ? uint32_t(BufFlagKeyframe) : 0) |
                           (f->last ? uint32_t(BufFlagLast) : 0);
    noteBuffer(m, TypeCaptureMplane, f->index, m->out[f->index], f->bytes, f->offset, flags, f->timestamp);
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

bool iris_media_is_up(unsigned device) { return device < IrisMediaDevices && video_ready(); }

void iris_media_set_sink(unsigned device, void (*sink)(void *, const uint8_t *, uint32_t), void *context) {
    if (device >= IrisMediaDevices || !video_ready()) return;
    IOLockLock(lock());
    gSink[device] = sink;
    gSinkContext[device] = context;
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
        m->device = device;
        m->encoder = device == IrisMediaEncoder;
        m->encCabac = true;
        m->id = gNextId++;
        if (!gNextId) gNextId = 1;
        *session = m->id;
    }
    IOLockUnlock(lock());
    return m ? 0 : Ebusy;
}

int iris_media_close(unsigned device, uint32_t session) {
    if (device >= IrisMediaDevices) return Enodev;
    IOLockLock(lock());
    Media *m = find(device, session);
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
    if (device >= IrisMediaDevices || !payload) return Enodev;
    const uint32_t size = out > in ? out : in;
    IOLockLock(lock());
    Media *m = find(device, session);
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
    case IocSParm: r = size >= 20 ? setParm(m, static_cast<const uint32_t *>(payload)) : Einval; break;
    case IocGCtrl: r = size >= 8 ? getControl(m, static_cast<uint32_t *>(payload)) : Einval; break;
    case IocSCtrl: r = size >= 8 ? setControl(m, static_cast<uint32_t *>(payload)) : Einval; break;
    case IocEnumFramesizes: r = size >= 44 ? enumFramesizes(static_cast<uint32_t *>(payload)) : Einval; break;
    case IocSubscribeEvent: r = 0; break;   /* source changes and the end of a drain are always reported */
    case IocEncoderCmd: r = size >= 4 ? encoderCommand(m, static_cast<const uint32_t *>(payload)) : Einval; break;
    case IocDecoderCmd: r = size >= 4 ? decoderCommand(m, static_cast<const uint32_t *>(payload)) : Einval; break;
    default: break;
    }
    IOLockUnlock(lock());
    return r;
}

int iris_media_qbuf(unsigned device, uint32_t session, void *v4l2_buffer, IOMemoryDescriptor *memory) {
    if (device >= IrisMediaDevices || !v4l2_buffer || !memory) return Enodev;
    V4l2Buffer *b = static_cast<V4l2Buffer *>(v4l2_buffer);
    IOLockLock(lock());
    Media *m = find(device, session);
    int r = 0;
    if (!m) r = Enoent;
    else if (m->failed) r = Eio;
    else {
        const bool input = b->type == TypeOutputMplane;
        const unsigned count = input ? m->inCount : b->type == TypeCaptureMplane ? m->outCount : 0;
        const uint32_t need = m->encoder
            ? (m->encWidth && m->encHeight ? (input ? iris_enc_input_bytes(m->encWidth, m->encHeight)
                                                    : iris_enc_output_bytes(m->encWidth, m->encHeight)) : 0)
            : (input ? uint32_t(IrisInputBytes) : m->haveInfo ? m->iris.stream.output_bytes : 0);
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
                        if ((!m->encoder && !m->inputOn) || b->plane.bytesused > need) r = Einval;
                        else {
                            video_flush(memory, b->plane.bytesused);
                            slot.timestamp = uint64_t(b->sec);
                            if (m->encoder && (!m->entered || !m->inputOn || !m->outputOn)) {
                                slot.bytesused = b->plane.bytesused;
                                slot.queued = true;
                            } else if (iris_session_queue_input(&m->iris, b->index, slot.map.address, b->plane.bytesused, uint64_t(b->sec))) r = Eio;
                            else slot.queued = true;
                        }
                    } else if ((m->encoder && (!m->entered || !m->inputOn || !m->outputOn)) || !m->outputOn || m->iris.paused) {
                        slot.queued = true;   /* held until the port streams or the session resumes */
                    } else if (iris_session_queue_output(&m->iris, b->index, slot.map.address)) r = Eio;
                    else slot.queued = true;
                }
            }
        }
    }
    IOLockUnlock(lock());
    return r;
}

extern "C" void iris_media_enc_selftest(uint32_t width, uint32_t height, bool hevc) {
    if (!iris_media_is_up(IrisMediaEncoder)) {
        printf("video: enc test: VPU not ready\n");
        return;
    }
    if (!width) width = 640;
    if (!height) height = 480;
    width = (width + 1u) & ~1u;
    height = (height + 1u) & ~1u;

    uint32_t sid = 0;
    int r = iris_media_open(IrisMediaEncoder, &sid);
    if (r) { printf("video: enc test: open failed %d\n", r); return; }

    IOLockLock(lock());
    if (gTest.session) { IOLockUnlock(lock()); iris_media_close(IrisMediaEncoder, sid); printf("video: enc test: busy\n"); return; }
    memset(&gTest, 0, sizeof gTest);
    gTest.session = sid;
    gTest.inFree[0] = gTest.inFree[1] = true;
    IOLockUnlock(lock());

    IOBufferMemoryDescriptor *inBuf[2] = {}, *outBuf[4] = {};
    V4l2Format fmt = {};
    uint32_t req[5] = {};
    uint32_t stride = 0, scanline = 0, inSize = 0, outSize = 0, type = 0;

    fmt.type = TypeCaptureMplane;
    fmt.width = width; fmt.height = height;
    fmt.pixelformat = hevc ? FourccHevc : FourccH264;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocSFmt, &fmt, sizeof fmt, sizeof fmt))) {
        printf("video: enc test: S_FMT cap failed %d\n", r);
        goto done;
    }
    outSize = fmt.planes[0].sizeimage;

    memset(&fmt, 0, sizeof fmt);
    fmt.type = TypeOutputMplane;
    fmt.width = width; fmt.height = height;
    fmt.pixelformat = FourccNv12;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocSFmt, &fmt, sizeof fmt, sizeof fmt))) {
        printf("video: enc test: S_FMT out failed %d\n", r);
        goto done;
    }
    memset(&fmt, 0, sizeof fmt);
    fmt.type = TypeOutputMplane;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocGFmt, &fmt, sizeof fmt, sizeof fmt))) {
        printf("video: enc test: G_FMT out failed %d\n", r);
        goto done;
    }
    stride = fmt.planes[0].bytesperline;
    scanline = fmt.height;
    inSize = fmt.planes[0].sizeimage;

    req[0] = 2; req[1] = TypeOutputMplane; req[2] = MemoryUserPtr;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocReqbufs, req, sizeof req, sizeof req)) || req[0] < 2) {
        printf("video: enc test: REQBUFS out failed %d\n", r);
        goto done;
    }
    req[0] = 4; req[1] = TypeCaptureMplane; req[2] = MemoryUserPtr;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocReqbufs, req, sizeof req, sizeof req)) || req[0] < 4) {
        printf("video: enc test: REQBUFS cap failed %d\n", r);
        goto done;
    }

    for (unsigned i = 0; i < 2; ++i) {
        inBuf[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable), inSize, 16384);
        if (!inBuf[i] || inBuf[i]->prepare() != kIOReturnSuccess) { printf("video: enc test: alloc in failed\n"); goto done; }
    }
    for (unsigned i = 0; i < 4; ++i) {
        outBuf[i] = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable), outSize, 16384);
        if (!outBuf[i] || outBuf[i]->prepare() != kIOReturnSuccess) { printf("video: enc test: alloc out failed\n"); goto done; }
        gTest.outBuf[i] = outBuf[i];
        V4l2Buffer b = {};
        b.index = i; b.type = TypeCaptureMplane; b.memory = MemoryUserPtr; b.length = 1;
        b.plane.length = outSize; b.plane.m = uint64_t(uintptr_t(outBuf[i]->getBytesNoCopy()));
        if ((r = iris_media_qbuf(IrisMediaEncoder, sid, &b, outBuf[i]))) { printf("video: enc test: QBUF cap %u failed %d\n", i, r); goto done; }
    }

    type = TypeOutputMplane;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocStreamon, &type, 4, 0))) { printf("video: enc test: STREAMON out failed %d\n", r); goto done; }
    type = TypeCaptureMplane;
    if ((r = iris_media_ioctl(IrisMediaEncoder, sid, IocStreamon, &type, 4, 0))) { printf("video: enc test: STREAMON cap failed %d\n", r); goto done; }

    for (unsigned f = 0; f < 5; ++f) {
        unsigned idx = 2;
        IOLockLock(lock());
        AbsoluteTime dl;
        clock_interval_to_deadline(2000, kMillisecondScale, &dl);
        while (!gTest.failed && !gTest.inFree[0] && !gTest.inFree[1])
            if (IOLockSleepDeadline(lock(), &gTest, dl, THREAD_UNINT) == THREAD_TIMED_OUT) break;
        if (gTest.inFree[0]) { idx = 0; gTest.inFree[0] = false; }
        else if (gTest.inFree[1]) { idx = 1; gTest.inFree[1] = false; }
        IOLockUnlock(lock());
        if (idx >= 2) { printf("video: enc test: input wait timeout at %u\n", f); break; }

        uint8_t *p = static_cast<uint8_t *>(inBuf[idx]->getBytesNoCopy());
        for (uint32_t y = 0; y < scanline; ++y) memset(p + uint64_t(y) * stride, uint8_t(32 + ((y + f * 24) & 0x7f)), stride);
        memset(p + uint64_t(stride) * scanline, uint8_t(128 + f * 8), uint64_t(stride) * (scanline / 2));

        V4l2Buffer b = {};
        b.index = idx; b.type = TypeOutputMplane; b.memory = MemoryUserPtr; b.length = 1;
        b.sec = int64_t(f + 1);
        b.plane.bytesused = inSize; b.plane.length = inSize; b.plane.m = uint64_t(uintptr_t(p));
        if ((r = iris_media_qbuf(IrisMediaEncoder, sid, &b, inBuf[idx]))) { printf("video: enc test: QBUF out %u failed %d\n", f, r); break; }

        for (unsigned c = 0; c < 4; ++c) {
            bool requeue = false;
            IOLockLock(lock());
            if (gTest.outFree[c]) { gTest.outFree[c] = false; requeue = true; }
            IOLockUnlock(lock());
            if (requeue) {
                V4l2Buffer cb = {};
                cb.index = c; cb.type = TypeCaptureMplane; cb.memory = MemoryUserPtr; cb.length = 1;
                cb.plane.length = outSize; cb.plane.m = uint64_t(uintptr_t(outBuf[c]->getBytesNoCopy()));
                iris_media_qbuf(IrisMediaEncoder, sid, &cb, outBuf[c]);
            }
        }
    }

    {
        uint32_t cmd[10] = {EncCmdStop};
        iris_media_ioctl(IrisMediaEncoder, sid, IocEncoderCmd, cmd, sizeof cmd, sizeof cmd);
        IOLockLock(lock());
        AbsoluteTime dl;
        clock_interval_to_deadline(2000, kMillisecondScale, &dl);
        while (!gTest.failed && !gTest.lastSeen && gTest.outFrames < 5) {
            if (IOLockSleepDeadline(lock(), &gTest, dl, THREAD_UNINT) == THREAD_TIMED_OUT) break;
            for (unsigned c = 0; c < 4; ++c) {
                if (!gTest.outFree[c] || gTest.lastSeen) continue;
                gTest.outFree[c] = false;
                IOLockUnlock(lock());
                V4l2Buffer cb = {};
                cb.index = c; cb.type = TypeCaptureMplane; cb.memory = MemoryUserPtr; cb.length = 1;
                cb.plane.length = outSize; cb.plane.m = uint64_t(uintptr_t(outBuf[c]->getBytesNoCopy()));
                iris_media_qbuf(IrisMediaEncoder, sid, &cb, outBuf[c]);
                IOLockLock(lock());
            }
        }
        IOLockUnlock(lock());
    }

    printf("video: enc test %s %ux%u (stride %u x %u): inDone %u outFrames %u keys %u bytes %u errs %u last %u fail %u\n",
           hevc ? "HEVC" : "H264", width, height, stride, scanline,
           gTest.inDone, gTest.outFrames, gTest.outKeys, gTest.outBytes, gTest.outErrors, gTest.lastSeen, gTest.failed);

done:
    printf("video: enc test: cleanup streamoff\n");
    type = TypeOutputMplane;
    iris_media_ioctl(IrisMediaEncoder, sid, IocStreamoff, &type, 4, 0);
    IOLockLock(lock());
    gTest.session = 0;
    for (unsigned i = 0; i < 4; ++i) gTest.outBuf[i] = nullptr;
    IOLockUnlock(lock());
    printf("video: enc test: cleanup close\n");
    iris_media_close(IrisMediaEncoder, sid);
    printf("video: enc test: cleanup free\n");
    for (auto *b : inBuf) if (b) { b->complete(); b->release(); }
    for (auto *b : outBuf) if (b) { b->complete(); b->release(); }
    printf("video: enc test: done\n");
}
