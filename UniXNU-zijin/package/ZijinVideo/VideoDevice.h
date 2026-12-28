/* SPDX-License-Identifier: GPL-2.0-only */
/* The video processor as IrisMedia.cpp sees it: its lock, its sessions, the client's memory in its address space (VideoDevice.cpp). */
#ifndef ZIJIN_VIDEO_DEVICE_H
#define ZIJIN_VIDEO_DEVICE_H
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include "IrisSession.h"

struct VideoBuffer { IOMemoryDescriptor *memory; uint32_t address, bytes; };

bool video_ready();                             /* the firmware answers */
IOLock *video_lock();                           /* held in all of the following */
bool video_enter(struct iris_session *);        /* awake for it, its messages come; before it is opened */
void video_leave(struct iris_session *);        /* after it is closed */
bool video_map(IOMemoryDescriptor *, uint32_t bytes, VideoBuffer *);    /* from the memory's start, wired as long as it is mapped */
void video_unmap(VideoBuffer *);

/* With the lock or without: the CPU's lines over the memory written back, and gone. */
void video_flush(IOMemoryDescriptor *, uint64_t bytes);
#endif
