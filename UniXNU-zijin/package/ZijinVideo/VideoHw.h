/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The SM7325's video processor (Iris2, "VPU 2.0", one pipe) from below: power and clocks, its address space in the SMMU, its
 * firmware through TrustZone, its three message queues and its interrupt line (VideoHw.c). One caller at a time, except the
 * interrupt handler: VideoDevice.cpp's lock. Everything here waits for a bounded time only.
 */
#ifndef ZIJIN_VIDEO_HW_H
#define ZIJIN_VIDEO_HW_H
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

enum { VideoCommandQueue, VideoMessageQueue, VideoDebugQueue, VideoQueues };
enum { VideoPacketBytes = 4096 };               /* the largest packet of a queue */
#define VIDEO_WATCHDOG  (1u << 3)               /* of the interrupt's status */

bool video_hw_power_on(void);                   /* and the preset register; prints what the core says it is */
void video_hw_power_off(void);
bool video_hw_space(void);                      /* the core's streams through page tables of ours, and the queues' memory */
bool video_hw_load(void);                       /* the firmware's files, to TrustZone; the core must be powered */
bool video_hw_boot(void);
bool video_hw_interrupt(void (*arrived)(void)); /* registered, the line closed */
void video_hw_interrupt_open(bool open);        /* it closes itself when it arrives; only open while the core is powered */
uint32_t video_hw_interrupt_status(void);       /* what the interrupts since the last call said */
bool video_hw_suspend(void);                    /* asleep and unpowered; false: it would not, and runs on */
bool video_hw_resume(void);

int video_hw_send(const void *packet, uint32_t bytes);          /* 0, or -1: no room */
uint32_t video_hw_receive(unsigned queue, void *packet);        /* its bytes, 0: empty; room for VideoPacketBytes */
void video_hw_faults(const char *when);         /* what the SMMU refused, the core's status, the firmware's last words */
bool video_hw_add_stream(uint32_t sid, uint32_t mask);
void video_hw_smmu_dump(void);

/* The core's addresses: 4 KiB pages. 0: none left. */
uint32_t video_hw_address_take(uint64_t bytes);
void video_hw_address_give(uint32_t address, uint64_t bytes);   /* nothing is behind it any more when this returns */
void video_hw_enter(uint32_t address, uint64_t physical, uint64_t bytes);

void *video_persist_alloc(uint32_t bytes, uint32_t *address);
void video_persist_free(void *handle);

void video_start(int stage);                    /* VideoDevice.cpp, on a thread of its own */
void video_set_debug(uint32_t mask);            /* VideoDevice.cpp */
#ifdef __cplusplus
}
#endif
#endif
