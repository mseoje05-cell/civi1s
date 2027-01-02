/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The video processor's driver between its registers (VideoHw.c) and its sessions (IrisSession.c): the start, step by step
 * (boot-arg zijin-video), the thread that takes the firmware's messages, memory, and sleep while there is no session.
 *
 * A firmware that is in error stays so until the next start of the phone: the sessions fail, no new one is taken, and
 * VideoToolbox decodes in software.
 */
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <mach/semaphore.h>
#include <mach/task.h>
#include <string.h>
#include "VideoDevice.h"
#include "VideoHw.h"

extern "C" kern_return_t semaphore_timedwait(semaphore_t semaphore, mach_timespec_t wait_time);
extern "C" int vt_paravirt_attach(void);

namespace {
enum : uint32_t {
    SysInit = 0x10001, SysSetProperty = 0x10005, SysGetProperty = 0x10006,
    SysInitDone = 0x20001, SysPropertyInfo = 0x2000a, SysCoverage = 0x20009, Event = 0x21001, EventSysError = 1,
    PropertyDebug = 1, PropertyPowerPlane = 5, PropertyImageVersion = 6, PropertyUbwc = 8,
};
constexpr unsigned MaxSessions = 8;
constexpr uint64_t IdleMs = 1500;

IOLock *gLock;
semaphore_t gArrived;
int gStage;
bool gReady, gAwake, gDead;
bool gInitDone, gInitFine, gVersionDone;
struct iris_session *gSessions[MaxSessions];
uint64_t gIdleSince;                    /* ms */
uint32_t gPacket[VideoPacketBytes / 4];

uint64_t nowMs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000;
}
bool anySession() {
    for (const auto *s : gSessions) if (s) return true;
    return false;
}

/* The firmware's text, whose bytes are any. */
void say(const char *what, const char *text, uint32_t length) {
    char line[200];
    uint32_t n = 0;
    for (uint32_t i = 0; i < length && n < sizeof line - 1; ++i) {
        if (text[i] >= ' ' && text[i] <= '~') line[n++] = text[i];
        else if (n && line[n - 1] != ' ') line[n++] = ' ';
    }
    line[n] = 0;
    printf("video: %s: %s\n", what, line);
}

/* The lock held: every message there is, to whom it is for. */
void receive() {
    if (!gAwake) return;
    while (const uint32_t bytes = video_hw_receive(VideoMessageQueue, gPacket)) {
        if (bytes < 12) continue;
        if (gPacket[1] == SysInitDone) {
            gInitDone = true;
            gInitFine = gPacket[2] == 0;
            iris_device_signal();
        } else if (gPacket[1] == SysPropertyInfo) {
            if (bytes > 16 && gPacket[3] == PropertyImageVersion) {
                say("the firmware", reinterpret_cast<const char *>(gPacket + 4), bytes - 16);
                gVersionDone = true;
                iris_device_signal();
            }
        } else if (gPacket[1] == Event && gPacket[3] == EventSysError) {
            printf("video: the firmware's own error: %#x, %#x\n", gPacket[4], gPacket[5]);
            iris_device_failed("the firmware has failed");
        } else {
            bool known = false;
            for (auto *s : gSessions) {
                if (!s || s->id != gPacket[2]) continue;
                known = true;
                iris_session_message(s, gPacket);
                break;
            }
            if (!known) printf("video: message %#x for session %u, which is none\n", gPacket[1], gPacket[2]);
        }
    }
    while (const uint32_t bytes = video_hw_receive(VideoDebugQueue, gPacket))
        if (bytes > 24 && gPacket[1] != SysCoverage) say("it says", reinterpret_cast<const char *>(gPacket + 6), bytes - 24);
}

void arrived() { semaphore_signal(gArrived); }

/* Asleep while there is no session (from step 4 on). */
void rest() {
    if (gStage < 4 || !gAwake || gDead || anySession() || nowMs() - gIdleSince < IdleMs) return;
    video_hw_interrupt_open(false);
    if (video_hw_suspend()) gAwake = false;
    else {
        gIdleSince = nowMs();
        video_hw_interrupt_open(true);
    }
}

void messageThread(void *, wait_result_t) {
    IOLockLock(gLock);
    for (;;) {
        /* once a second also without an interrupt: one that was lost holds up nobody for longer */
        const bool forever = !anySession() && (gStage < 4 || !gAwake);
        IOLockUnlock(gLock);
        if (forever) semaphore_wait(gArrived);
        else semaphore_timedwait(gArrived, {1, 0});
        IOLockLock(gLock);
        if (gAwake && !gDead) {
            const uint32_t status = video_hw_interrupt_status();
            receive();
            if (status & VIDEO_WATCHDOG) iris_device_failed("the firmware's watchdog");
            if (!gDead) video_hw_interrupt_open(true);
        }
        rest();
    }
}

/* Between pictures the pipe stays on (linux does the same: "interframe power collapse" off). */
bool powerPlane() {
    const uint32_t packet[] = {20, SysSetProperty, 1, PropertyPowerPlane, 0};
    return iris_device_send(packet) == 0;
}

/* linux: iris_hfi_core_init(), venus_core_init() */
bool greet() {
    const uint32_t init[] = {12, SysInit, 1};
    const uint32_t version[] = {16, SysGetProperty, 1, PropertyImageVersion};
    const uint32_t debug[] = {24, SysSetProperty, 1, PropertyDebug, 0x08 | 0x10 /* errors, fatal ones */, 1 /* to the queue */};
    /* linux: sc7280_ubwc_config: 8 channels, 32 byte bursts, bank bit 14; how its reference pictures are laid out */
    const uint32_t ubwc[] = {56, SysSetProperty, 1, PropertyUbwc, 0, 0, 7, 8, 32, 14, 0, 0, 0, 0};

    if (iris_device_send(init) || !iris_device_wait(&gInitDone) || !gInitFine) return false;
    if (iris_device_send(version) || !iris_device_wait(&gVersionDone)) printf("video: the firmware does not say its version\n");
    return !iris_device_send(debug) && powerPlane() && !iris_device_send(ubwc);
}

/* Its pages at `address' of the video processor's. */
bool enterAt(IOMemoryDescriptor *memory, uint32_t address, uint32_t bytes) {
    for (uint32_t done = 0; done < bytes;) {
        IOByteCount length = 0;
        const addr64_t physical = memory->getPhysicalSegment(done, &length, kIOMemoryMapperNone);
        const uint64_t left = bytes - done;
        length = ((length < left ? length : left) + 4095) & ~4095ull;
        if (!physical || (physical & 4095) || !length) return false;
        video_hw_enter(address + done, physical, length);
        done += uint32_t(length);
    }
    return true;
}

/* The firmware's own memory: xnu gives no more than 96 MB of pageable memory at once, a 4K stream needs 260. */
constexpr uint32_t PieceBytes = 64u << 20;
struct FirmwareMemory { uint32_t address, bytes; IOBufferMemoryDescriptor *piece[(1u << 30) / PieceBytes]; };
}   // namespace

bool video_ready() { return gReady && !gDead; }
IOLock *video_lock() { return gLock; }

bool video_enter(struct iris_session *session) {
    if (!video_ready()) return false;
    struct iris_session **place = nullptr;
    for (auto &s : gSessions) if (!s) { place = &s; break; }
    if (!place) return false;
    if (!gAwake) {
        if (!video_hw_resume()) { iris_device_failed("the core does not wake"); return false; }
        gAwake = true;
        video_hw_interrupt_open(true);
        if (!powerPlane()) return false;
    }
    *place = session;
    return true;
}

void video_leave(struct iris_session *session) {
    for (auto &s : gSessions) if (s == session) s = nullptr;
    gIdleSince = nowMs();
    semaphore_signal(gArrived);         /* the thread may wait for longer than IdleMs */
}

bool video_map(IOMemoryDescriptor *memory, uint32_t bytes, VideoBuffer *buffer) {
    if (memory->prepare() != kIOReturnSuccess) return false;
    const uint32_t address = video_hw_address_take(bytes);
    if (!address || !enterAt(memory, address, bytes)) {
        if (address) video_hw_address_give(address, bytes);
        memory->complete();
        return false;
    }
    memory->retain();
    *buffer = {memory, address, bytes};
    return true;
}

void video_unmap(VideoBuffer *buffer) {
    if (!buffer->memory) return;
    video_hw_address_give(buffer->address, buffer->bytes);
    buffer->memory->complete();
    buffer->memory->release();
    *buffer = {};
}

/* By little pieces: from the size of an L2 cache on, xnu's flush goes by set and way, which are only the asking processor's. */
void video_flush(IOMemoryDescriptor *memory, uint64_t bytes) {
    constexpr uint64_t Piece = 32768;
    for (uint64_t at = 0; at < bytes; at += Piece)
        memory->performOperation(kIOMemoryIncoherentIOFlush, at, bytes - at < Piece ? bytes - at : Piece);
}

extern "C" {
int iris_device_send(const uint32_t *packet) {
    if (gDead || !gAwake) return -1;
    if (video_hw_send(packet, packet[0]) == 0) return 0;
    printf("video: no room for command %#x\n", packet[1]);
    return -1;
}

bool iris_device_wait(const bool *done) {
    const uint64_t end = nowMs() + 1000;
    while (!*const_cast<const volatile bool *>(done) && !gDead && nowMs() < end) {
        AbsoluteTime deadline;
        clock_interval_to_deadline(100, kMillisecondScale, &deadline);
        if (IOLockSleepDeadline(gLock, &gPacket, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            receive();                  /* (should an interrupt not have come) */
            static bool told;
            if (*const_cast<const volatile bool *>(done) && !told) {
                told = true;
                printf("video: an answer was there, but no interrupt for it\n");
            }
        }
    }
    if (!*const_cast<const volatile bool *>(done) && !gDead) video_hw_faults("no answer within a second");
    return *const_cast<const volatile bool *>(done);
}
void iris_device_signal(void) { IOLockWakeup(gLock, &gPacket, false); }

/* The firmware's own memory; nobody reads it here. The CPU's zeroes go to memory now, not over what the core writes later. */
void *iris_device_memory(uint32_t bytes, uint32_t *address) {
    bytes = (bytes + 16383) & ~16383u;
    const uint32_t at = video_hw_address_take(bytes);
    FirmwareMemory *own = at ? IONewZero(FirmwareMemory, 1) : nullptr;
    if (!own) {
        printf("video: no address for %u KiB of the firmware's\n", bytes / 1024);
        if (at) video_hw_address_give(at, bytes);
        return nullptr;
    }
    own->address = at;
    own->bytes = bytes;
    for (uint32_t i = 0, done = 0; done < bytes; done += PieceBytes, ++i) {
        const uint32_t size = bytes - done < PieceBytes ? bytes - done : PieceBytes;
        IOBufferMemoryDescriptor *memory = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPageable), size, 16384);
        if (memory && memory->prepare() == kIOReturnSuccess) own->piece[i] = memory;
        else OSSafeReleaseNULL(memory);
        if (!memory || !enterAt(memory, at + done, size)) {
            printf("video: no memory for %u KiB of the firmware's\n", bytes / 1024);
            iris_device_memory_free(own);
            return nullptr;
        }
        video_flush(memory, size);
    }
    *address = at;
    return own;
}
void iris_device_memory_free(void *handle) {
    FirmwareMemory *own = static_cast<FirmwareMemory *>(handle);
    if (!own) return;
    video_hw_address_give(own->address, own->bytes);
    for (IOBufferMemoryDescriptor *memory : own->piece) if (memory) { memory->complete(); memory->release(); }
    IODelete(own, FirmwareMemory, 1);
}

void iris_device_failed(const char *why) {
    if (gDead) return;
    gDead = true;
    video_hw_interrupt_open(false);
    video_hw_faults(why);
    printf("video: software decoding from here on, until the next start\n");
    for (auto *s : gSessions) if (s) iris_session_fail(s, why, 0);
    iris_device_signal();
}

void video_set_debug(uint32_t mask) {
    if (!gReady || gDead) { printf("video: dbg: not ready\n"); return; }
    IOLockLock(gLock);
    if (!gAwake) {
        if (!video_hw_resume()) { IOLockUnlock(gLock); printf("video: dbg: resume failed\n"); return; }
        gAwake = true;
        gIdleSince = nowMs();
        video_hw_interrupt_open(true);
        powerPlane();
    }
    const uint32_t debug[] = {24, SysSetProperty, 1, PropertyDebug, mask, 1};
    int r = iris_device_send(debug);
    IOLockUnlock(gLock);
    printf("video: dbg mask %#x sent (%d)\n", mask, r);
}

/* Step by step: by the boot-arg, and by the USB command "video STEP", each once. */
void video_start(int stage) {
    static bool started, attached;
    thread_t thread;

    gStage = stage;
    if (started) {
        if (video_ready() && stage >= 3 && !attached)
            printf("video: VideoToolbox's service is %s\n", (attached = !vt_paravirt_attach()) ? "published" : "NOT published");
        if (gReady) semaphore_signal(gArrived);
        return;
    }
    if (!video_hw_power_on()) return;
    if (stage < 2) {
        video_hw_power_off();
        printf("video: step 1 is done: the core was on, and is off again\n");
        return;
    }
    started = true;
    gLock = IOLockAlloc();
    if (!gLock || semaphore_create(kernel_task, &gArrived, SYNC_POLICY_FIFO, 0) != KERN_SUCCESS || !video_hw_space() || !video_hw_load()) {
        video_hw_power_off();
        return;
    }
    if (!video_hw_interrupt(arrived) || !video_hw_boot() ||
        kernel_thread_start(messageThread, nullptr, &thread) != KERN_SUCCESS) return;
    thread_deallocate(thread);
    IOLockLock(gLock);
    gAwake = true;
    gIdleSince = nowMs();
    video_hw_interrupt_open(true);
    gReady = greet();
    if (!gReady) iris_device_failed("no answer to the first commands");
    semaphore_signal(gArrived);
    IOLockUnlock(gLock);
    if (!gReady) return;
    printf("video: step 2 is done: the firmware answers\n");
    if (stage >= 3) video_start(stage);
}
}
