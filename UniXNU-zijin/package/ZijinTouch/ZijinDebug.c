// SPDX-License-Identifier: BSD-2-Clause-Patent
/* Bench commands of the USB log port: `ls PATH`, `get PATH` (a file, or a directory with all below it), `shot [SCALE]`,
 * `tap X Y [MS]`, `swipe X0 Y0 X1 Y1 [MS [HOLD]]` (panel pixels),
 * `key BITS [MS]` (2 power, 4 volume up, 8 volume down), `kill NAME`, `append PATH HEX` (bytes at the end of a file of user mobile, made if it is not there),
 * `top MS [NAME]` (who used the processors in that time; of NAME, its threads), `busy` (what keeps IOKit from being quiet),
 * `sleep [MODE]` (how often the chip and the cores slept; MODE: ArmCpuPsciIdle.h's, when the kernel was started with one),
 * `room MIB PATH` (a file of that size, each of its 4096-byte blocks marked "ROOM" and its number, and where the blocks lie on the volume's disk;
 * MIB 0: only where; PATH of a directory: how much is free),
 * `class NAME` (an IOKit class: its superclasses and services). A thread does them; what is not text goes out between two
 * lines of the log as "\n@@BLOB LENGTH NAME\n" and LENGTH bytes. */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/sched_prim.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <stdatomic.h>
#include <sys/bsdtask_info.h>
#include <sys/dirent.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/mount_internal.h>
#include <sys/namei.h>
#include <sys/proc_internal.h>
#include <sys/signalvar.h>
#include <sys/systm.h>
#include <sys/uio_internal.h>
#include <sys/vnode_internal.h>
#include "ZijinTouch.h"

extern void zijin_debug_class(const char *name);
void zijin_debug_busy(void);
extern int t733_dpu_surface_shot(uint8_t *rgb, uint32_t scale, uint32_t *stale);
extern int unlink1(vfs_context_t, vnode_t, user_addr_t, enum uio_seg, int);
extern void zijin_wifi_command(const char *arguments);
extern bool zijin_orientation_publish(uint32_t state);
extern void zijin_haptic_command(const char *arguments);
extern void native_adreno_a6xx_print_register(uint32_t reg);
extern void zijin_display_frames(void);
extern void zijin_display_mark(char what);
extern vm_offset_t ml_io_map(vm_offset_t physical, vm_size_t size);
extern int armcpu_psci_idle_control(int set, int value);
extern unsigned armcpu_stats_row(unsigned index, char *row, unsigned size);
extern _Atomic uint32_t zijin_keys_injected;
bool zijin_debug_command(const char *line);
int zijin_debug_transmit(char *to, unsigned room);

#define CHUNK           (256 * 1024)
#define COMMANDS        8
#define COMMAND_SIZE    256

static char queue[COMMANDS][COMMAND_SIZE];
static _Atomic uint32_t queue_in, queue_out;
static uint8_t *chunk;
static _Atomic uint32_t chunk_at, chunk_end;
static _Atomic uint64_t blob_left;      /* of the blob being sent: until it is 0 no line of the log goes out */

static void
nap(uint32_t ms)
{
	assert_wait_timeout((event_t)&queue, THREAD_UNINT, ms, NSEC_PER_MSEC);
	thread_block(THREAD_CONTINUE_NULL);
}

/* From the USB thread: the next bytes of a blob, 0 when the log may go on, -1 to wait. */
int
zijin_debug_transmit(char *to, unsigned room)
{
	uint32_t at = atomic_load(&chunk_at), end = atomic_load(&chunk_end);

	if (at == end) {
		return atomic_load(&blob_left) ? -1 : 0;
	}
	uint32_t n = MIN(end - at, room);
	memcpy(to, chunk + at, n);
	atomic_store(&chunk_at, at + n);
	return (int)n;
}

static bool
chunk_sent(void)
{
	for (int i = 0; atomic_load(&chunk_at) != atomic_load(&chunk_end); i++) {
		if (i == 10000) {
			atomic_store(&blob_left, 0);
			atomic_store(&chunk_at, 0);
			atomic_store(&chunk_end, 0);
			return false;
		}
		nap(1);
	}
	return true;
}

static void
chunk_send(uint32_t length)
{
	atomic_store(&chunk_end, 0);
	atomic_store(&chunk_at, 0);
	atomic_store(&chunk_end, length);
}

static bool
blob_begin(uint64_t length, const char *name)
{
	if (!chunk_sent()) {
		return false;
	}
	int n = snprintf((char *)chunk, CHUNK, "\n@@BLOB %llu %s\n", length, name);
	atomic_store(&blob_left, length + 1);
	chunk_send((uint32_t)n);
	return chunk_sent();
}

static void
send_file(vnode_t vp, const char *path, vfs_context_t ctx)
{
	off_t size = 0;

	if (vnode_size(vp, &size, ctx) || !size || VNOP_OPEN(vp, FREAD, ctx)) {
		printf("get: %s: empty or not opened\n", path);
		return;
	}
	bool good = blob_begin((uint64_t)size, path);
	for (off_t at = 0; good && at < size;) {
		int want = (int)MIN(size - at, CHUNK), left = 0;
		bzero(chunk, (size_t)want);
		(void)vn_rdwr(UIO_READ, vp, (caddr_t)chunk, want, at, UIO_SYSSPACE, IO_NOAUTH | IO_NODELOCKED, vfs_context_ucred(ctx),
		    &left, vfs_context_proc(ctx));
		chunk_send((uint32_t)want);
		good = chunk_sent();
		at += want;
	}
	atomic_store(&blob_left, 0);
	VNOP_CLOSE(vp, FREAD, ctx);
}

/* The directories still to visit are kept as text: the walk is not recursive, APFS wants much of the stack. */
static void
walk(const char *start, char verb, vfs_context_t ctx)
{
	const uint32_t pool_size = 256 * 1024, entries_size = 8192;
	char *pool = kalloc_data(pool_size, Z_WAITOK), *path = kalloc_data(1024, Z_WAITOK);
	uint8_t *entries = kalloc_data(entries_size, Z_WAITOK);
	uint32_t used = (uint32_t)strlcpy(pool, start, pool_size) + 1;
	bool send = verb != 'l';        /* or remove: each file, one at a time */

	while (used) {
		uint32_t at = used - 1;
		while (at && pool[at - 1]) {
			at--;
		}
		size_t base = strlcpy(path, pool + at, 1024);
		used = at;
		vnode_t dir = NULLVP;
		int error = vnode_lookup(path, 0, &dir, ctx), eof = 0;
		if (error) {
			printf("%s: error %d\n", path, error);
			continue;
		}
		if (vnode_vtype(dir) != VDIR) {
			off_t size = 0;
			(void)vnode_size(dir, &size, ctx);
			verb == 'g' ? send_file(dir, path, ctx) : (void)(verb == 'l' && printf("ls: %10lld %s\n", size, path));
			vnode_put(dir);
			if (verb == 'r' && (error = unlink1(ctx, NULLVP, CAST_USER_ADDR_T(path), UIO_SYSSPACE, 0))) {
				printf("%s: error %d\n", path, error);
			}
			continue;
		}
		error = VNOP_OPEN(dir, FREAD, ctx);
		for (off_t offset = 0; !error && !eof;) {
			uio_t uio = uio_create(1, offset, UIO_SYSSPACE, UIO_READ);
			int count = 0;
			uio_addiov(uio, CAST_USER_ADDR_T(entries), entries_size);
			error = vnode_readdir64(dir, uio, VNODE_READDIR_EXTENDED, &eof, &count, ctx);
			uint32_t filled = entries_size - (uint32_t)uio_resid(uio);
			offset = uio_offset(uio);
			uio_free(uio);
			if (!filled) {
				break;
			}
			for (uint32_t i = 0; !error && i + offsetof(struct direntry, d_name) < filled;) {
				struct direntry *entry = (struct direntry *)(entries + i);
				if (!entry->d_reclen) {
					break;
				}
				i += entry->d_reclen;
				if (!entry->d_ino || !strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
				    base + 1 + entry->d_namlen >= 1024) {
					continue;
				}
				path[base] = '/';
				strlcpy(path + base + 1, entry->d_name, 1024 - base - 1);
				if (send && (entry->d_type == DT_REG || entry->d_type == DT_DIR)) {
					uint32_t length = (uint32_t)strlen(path) + 1;
					if (used + length <= pool_size) {
						memcpy(pool + used, path, length);
						used += length;
					}
				} else if (!send) {
					vnode_t vp = NULLVP;
					off_t size = 0;
					if (!vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &vp, ctx)) {
						(void)vnode_size(vp, &size, ctx);
						vnode_put(vp);
					}
					printf("ls: %10lld %c %s\n", size, entry->d_type == DT_DIR ? 'd' : entry->d_type == DT_LNK ? 'l' : '-', path);
				}
				path[base] = 0;
			}
		}
		VNOP_CLOSE(dir, FREAD, ctx);
		vnode_put(dir);
		if (error) {
			printf("%s: error %d\n", path, error);
		}
	}
	kfree_data(entries, entries_size);
	kfree_data(path, 1024ul);
	kfree_data(pool, pool_size);
}

/* COUNT pictures, MS apart, kept until the last is taken. */
static void
shots(uint32_t scale, uint32_t count, uint32_t ms)
{
	static uint8_t *kept[16];
	static uint32_t stale[16];
	extern void zijin_canvas(uint32_t *width, uint32_t *height);
	uint32_t width, height, taken;
	zijin_canvas(&width, &height);
	uint32_t size = width / scale * (height / scale) * 3;
	bool good = true;
	char name[48];

	for (taken = 0; taken < count && taken < 16; taken++) {
		if ((kept[taken] = kalloc_data(size, Z_WAITOK)) == NULL) {
			break;
		}
		if (t733_dpu_surface_shot(kept[taken], scale, count > 1 ? &stale[taken] : NULL)) {
			printf("shot: no picture\n");
			kfree_data(kept[taken], size);
			break;
		}
		if (ms) {
			nap(ms);
		}
	}
	for (uint32_t i = 0; i < taken; i++) {
		snprintf(name, sizeof(name), "shot-%ux%u-%u-stale%u.rgb", width / scale, height / scale, i, stale[i]);
		good = good && blob_begin(size, name);
		for (uint32_t at = 0; good && at < size; at += CHUNK) {
			uint32_t n = MIN(size - at, CHUNK);
			memcpy(chunk, kept[i] + at, n);
			chunk_send(n);
			good = chunk_sent();
		}
		atomic_store(&blob_left, 0);
		kfree_data(kept[i], size);
	}
}

/* The system takes the next start for a first one: its data migration installs the staged system apps. */
static void
remigrate(vfs_context_t ctx)
{
	static const char path[] = "/private/var/mobile/Library/Preferences/com.apple.migration.plist";
	vnode_t vp = NULLVP;
	int error = unlink1(ctx, NULLVP, CAST_USER_ADDR_T(path), UIO_SYSSPACE, 0);

	if (!vnode_lookup("/private/var/mobile/Library/Preferences", 0, &vp, ctx)) {
		(void)VNOP_FSYNC(vp, MNT_WAIT, ctx);
		vnode_put(vp);
	}
	printf("remigrate: %d\n", error);
}

static void
finger(uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1, uint32_t ms, uint32_t hold)
{
	struct ZijinTouchFrame frame = {.active = 1};
	uint32_t steps = MAX(ms / 4, 2);        /* a touch panel's 240 a second: at the display's own rate it would miss some refreshes */

	for (uint32_t j = 0; j <= steps + hold / 4; j++) {
		uint32_t i = MIN(j, steps);
		int x = (int)x0 + ((int)x1 - (int)x0) * (int)i / (int)steps, y = (int)y0 + ((int)y1 - (int)y0) * (int)i / (int)steps;
		x = MAX(0, MIN(1080, x));
		y = MAX(0, MIN(2400, y));
		/* Panel-normalized coordinates; ZijinTouchHid::deliver applies the single shared viewport transform. */
		frame.x[0] = (uint16_t)(x * 32767 / 1080);
		frame.y[0] = (uint16_t)(y * 32767 / 2400);
		zijin_touch_hid_frame(&frame);
		zijin_display_mark('t');
		nap(4);
	}
	frame.active = 0;
	zijin_touch_hid_frame(&frame);
}

static int
kill_process(proc_t p, void *context)
{
	if (strcmp(proc_best_name(p), context) == 0 || strncmp(p->p_comm, context, MAXCOMLEN) == 0) {
		printf("kill: %d %s\n", proc_pid(p), proc_best_name(p));
		psignal(p, SIGKILL);
	}
	return PROC_RETURNED;
}

static void
append(char *path, vfs_context_t ctx)
{
	char *hex = strrchr(path, ' ');
	uint8_t bytes[128];
	int n = 0, left = 0, error;
	vnode_t vp = NULLVP;
	struct vnode_attr va;

	if (hex == NULL) {
		return;
	}
	*hex++ = 0;
	for (; hex[0] && hex[1] && n < (int)sizeof(bytes); hex += 2) {
		char two[3] = { hex[0], hex[1], 0 };
		bytes[n++] = (uint8_t)strtoul(two, NULL, 16);
	}
	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0644);
	VATTR_SET(&va, va_uid, 501);
	VATTR_SET(&va, va_gid, 501);
	struct nameidata nd;
	NDINIT(&nd, LOOKUP, OP_OPEN, FOLLOW, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	error = vn_open_auth(&nd, &(int){ FWRITE | O_CREAT }, &va, NULLVP);
	if (error == 0) {
		vp = nd.ni_vp;
		error = vn_rdwr(UIO_WRITE, vp, (caddr_t)bytes, n, 0, UIO_SYSSPACE, IO_APPEND | IO_NOAUTH, vfs_context_ucred(ctx), &left,
		    vfs_context_proc(ctx));
		(void)vn_close(vp, FWRITE, ctx);
		vnode_put(vp);
	}
	printf("append: %s: %d bytes, error %d\n", path, n - left, error);
}

static void
room(uint32_t mib, const char *path, vfs_context_t ctx)
{
	struct nameidata nd;
	struct vnode_attr va;
	off_t size = 0, want = (off_t)mib << 20;
	int error, left = 0, mode = mib ? FREAD | FWRITE : FREAD;

	VATTR_INIT(&va);
	VATTR_SET(&va, va_mode, 0600);
	NDINIT(&nd, LOOKUP, OP_OPEN, FOLLOW, UIO_SYSSPACE, CAST_USER_ADDR_T(path), ctx);
	error = vn_open_auth(&nd, &(int){ mib ? mode | O_CREAT | O_EXCL : mode }, &va, NULLVP);
	if (error) {
		printf("room: %s: error %d\n", path, error);
		return;
	}
	vnode_t vp = nd.ni_vp;
	struct vfsstatfs *fs = vfs_statfs(vnode_mount(vp));
	(void)vfs_update_vfsstat(vnode_mount(vp), ctx, VFS_KERNEL_EVENT);
	uint64_t free = fs->f_bavail * fs->f_bsize;
	printf("room: %llu MiB free on %s, blocks of %u, device blocks of %u\n", free >> 20, fs->f_mntonname, fs->f_bsize,
	    vnode_mount(vp)->mnt_devblocksize);
	if (mib && free < (uint64_t)want + (4ULL << 30)) {
		printf("room: that would leave less than 4 GiB\n");
		want = 0;
	}
	for (off_t at = 0; error == 0 && at < want; at += CHUNK) {
		for (uint32_t i = 0; i < CHUNK; i += 4096) {
			uint32_t *word = (uint32_t *)(void *)(chunk + i);
			for (uint32_t k = 0; k < 1024; k += 2) {
				word[k] = 0x4d4f4f52;                   /* "ROOM" */
				word[k + 1] = (uint32_t)((at + i) >> 12);
			}
		}
		error = vn_rdwr(UIO_WRITE, vp, (caddr_t)chunk, CHUNK, at, UIO_SYSSPACE, IO_NOAUTH | IO_NOCACHE, vfs_context_ucred(ctx), &left, vfs_context_proc(ctx));
		if ((at & 0x3fffffff) == 0) {
			printf("room: %llu MiB written\n", at >> 20);
		}
	}
	if (mib) {
		int sync = VNOP_FSYNC(vp, MNT_WAIT, ctx);
		printf("room: write error %d, left %d, sync %d\n", error, left, sync);
	}
	(void)vnode_size(vp, &size, ctx);
	/* One line for each run: its first block in the file, its first block on the disk, blocks; all of 4096 bytes. */
	uint64_t file = 0, disk = 0, blocks = 0;
	uint32_t runs = 0;
	for (off_t at = 0; vnode_isreg(vp) && at < size;) {
		daddr64_t block = 0;
		size_t run = 0;
		error = VNOP_BLOCKMAP(vp, at, (size_t)MIN(size - at, 1 << 30), &block, &run, NULL, VNODE_READ, ctx);
		if (error || run < 4096 || block < 0) {
			printf("room: no place for %llu: error %d, block %lld, run %lu\n", at, error, block, run);
			break;
		}
		uint64_t first = (uint64_t)block * vnode_mount(vp)->mnt_devblocksize / 4096;
		if (blocks && first == disk + blocks) {
			blocks += run / 4096;
		} else {
			if (blocks) {
				printf("room: run %u %llu %llu %llu\n", runs++, file, disk, blocks);
				if (runs % 32 == 0) {
					nap(20);
				}
			}
			file = (uint64_t)at / 4096;
			disk = first;
			blocks = run / 4096;
		}
		at += (off_t)(run & ~4095UL);
	}
	if (blocks) {
		printf("room: run %u %llu %llu %llu\nroom: end, %u runs, %llu bytes\n", runs, file, disk, blocks, runs + 1, size);
	}
	(void)vn_close(vp, mode, ctx);
	vnode_put(vp);
}

/* ---- top ------------------------------------------------------------------------------------------------- */

#define TASKS   700
extern unsigned native_usb_thread_switches(task_t task, uint64_t (*out)[2], unsigned limit);
struct use { int id; char name[34]; uint64_t user, system; int faults, pageins, calls, switches; };
struct uses { unsigned count; const char *of; struct use use[TASKS]; };

static int
use_process(proc_t p, void *context)
{
	struct uses *uses = context;
	struct proc_taskinfo_internal info;
	task_t task = proc_task(p);

	if (task == NULL || uses->count == TASKS || (uses->of && strcmp(proc_best_name(p), uses->of))) {
		return PROC_RETURNED;
	}
	if (uses->of == NULL) {
		struct use *use = &uses->use[uses->count++];
		fill_taskprocinfo(task, &info);
		use->id = proc_pid(p);
		strlcpy(use->name, proc_best_name(p), sizeof(use->name));
		use->user = info.pti_total_user;
		use->system = info.pti_total_system;
		use->faults = info.pti_faults;
		use->pageins = info.pti_pageins;
		use->calls = info.pti_syscalls_mach + info.pti_syscalls_unix;
		use->switches = info.pti_csw;
		return PROC_RETURNED;
	}
	uint64_t *threads = kalloc_data(TASKS * sizeof(uint64_t), Z_WAITOK | Z_ZERO);
	uint64_t (*switched)[2] = kalloc_data(TASKS * sizeof(*switched), Z_WAITOK | Z_ZERO);
	unsigned known = native_usb_thread_switches(task, switched, TASKS);
	int count = fill_taskthreadlist(task, threads, TASKS, true) / (int)sizeof(uint64_t);
	for (int i = 0; i < count && uses->count < TASKS; i++) {
		struct proc_threadinfo_internal thread;
		if (fill_taskthreadinfo(task, threads[i], true, &thread, NULL, NULL) == 0) {
			struct use *use = &uses->use[uses->count++];
			use->id = (int)threads[i];
			strlcpy(use->name, thread.pth_name, sizeof(use->name));
			nanoseconds_to_absolutetime(thread.pth_user_time, &use->user);
			nanoseconds_to_absolutetime(thread.pth_system_time, &use->system);
			use->faults = thread.pth_curpri;
			for (unsigned j = 0; j < known; j++) {
				use->switches = switched[j][0] == threads[i] ? (int)switched[j][1] : use->switches;
			}
		}
	}
	kfree_data(switched, TASKS * sizeof(*switched));
	kfree_data(threads, TASKS * sizeof(uint64_t));
	return PROC_RETURNED_DONE;
}

static uint64_t
in_us(uint64_t time)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(time, &ns);
	return ns / 1000;
}

/* `mem`: the machine's pages by what they are, and the processes with the most memory charged to them (MB). */
struct charged { uint64_t bytes; int id; char name[32]; };
static struct charged charged[16];
static uint64_t charged_all;
static int
charge_process(proc_t p, __unused void *context)
{
	extern uint64_t get_task_phys_footprint(task_t task);
	task_t task = proc_task(p);
	struct charged now = { task ? get_task_phys_footprint(task) : 0, proc_pid(p), "" };

	strlcpy(now.name, proc_best_name(p), sizeof(now.name));
	charged_all += now.bytes;
	for (unsigned i = 0; i < 16; i++) {
		if (now.bytes > charged[i].bytes) {
			struct charged was = charged[i];
			charged[i] = now;
			now = was;
		}
	}
	return PROC_RETURNED;
}

static void
mem(void)
{
	extern unsigned int vm_page_free_count, vm_page_wire_count, vm_page_active_count, vm_page_inactive_count, vm_page_internal_count,
	    vm_page_pageable_external_count, vm_page_throttled_count, c_segment_pages_compressed;
	extern int64_t c_segment_compressed_bytes;

	bzero(charged, sizeof(charged));
	charged_all = 0;
	proc_iterate(PROC_ALLPROCLIST, charge_process, NULL, NULL, NULL);
	printf("mem: free %u wired %u active %u inactive %u internal %u files %u stuck %u, %u compressed to %llu MB; processes %llu MB:", vm_page_free_count / 64,
	    vm_page_wire_count / 64, vm_page_active_count / 64, vm_page_inactive_count / 64, vm_page_internal_count / 64, vm_page_pageable_external_count / 64,
	    vm_page_throttled_count / 64, c_segment_pages_compressed / 64, (uint64_t)c_segment_compressed_bytes >> 20, charged_all >> 20);
	for (unsigned i = 0; i < 10; i++) {
		printf(" %s[%d] %llu", charged[i].name, charged[i].id, charged[i].bytes >> 20);
	}
	printf("\n");
}

static void
top(uint32_t ms, const char *of)
{
	struct uses *was = kalloc_data(sizeof(struct uses), Z_WAITOK | Z_ZERO), *is = kalloc_data(sizeof(struct uses), Z_WAITOK | Z_ZERO);
	uint64_t sum = 0, began;

	was->of = is->of = *of ? of : NULL;
	proc_iterate(PROC_ALLPROCLIST, use_process, was, NULL, NULL);
	began = mach_absolute_time();
	nap(ms);
	proc_iterate(PROC_ALLPROCLIST, use_process, is, NULL, NULL);
	began = mach_absolute_time() - began;
	for (unsigned i = 0; i < is->count; i++) {
		struct use *a = &is->use[i];
		for (unsigned j = 0; j < was->count; j++) {
			struct use *b = &was->use[j];
			if (a->id == b->id) {
				a->user -= b->user;
				a->system -= b->system;
				a->faults -= was->of ? 0 : b->faults;
				a->pageins -= b->pageins;
				a->calls -= b->calls;
				a->switches -= b->switches;
				break;
			}
		}
		sum += a->user + a->system;
	}
	printf("top: %llu ms, %u entries, all together %llu us\n", in_us(began) / 1000, is->count, in_us(sum));
	for (unsigned row = 0; row < 24; row++) {
		struct use *most = NULL;
		for (unsigned i = 0; i < is->count; i++) {
			struct use *a = &is->use[i];
			most = most == NULL || a->user + a->system > most->user + most->system ? a : most;
		}
		if (most == NULL || most->user + most->system == 0) {
			break;
		}
		printf("top: %5d %-24s user %7llu system %7llu us", most->id, most->name, in_us(most->user), in_us(most->system));
		if (is->of) {
			printf(" priority %d switches %d\n", most->faults, most->switches);
		} else {
			printf(" faults %d pageins %d calls %d switches %d\n", most->faults, most->pageins, most->calls, most->switches);
		}
		most->user = most->system = 0;
	}
	kfree_data(was, sizeof(struct uses));
	kfree_data(is, sizeof(struct uses));
}

extern kern_return_t thread_terminate(thread_t);
extern unsigned native_usb_prof(task_t task, unsigned ms, bool waits, void *buffer, unsigned bytes);
#define PROF_BYTES      (6 * 1024 * 1024)

static int
prof_process(proc_t p, void *context)
{
	const char *name = strchr((char *)context, ' ');

	if (name == NULL || strcmp(proc_best_name(p), name + 1) || proc_task(p) == NULL) {
		return PROC_RETURNED;
	}
	uint8_t *buffer = kalloc_data(PROF_BYTES, Z_WAITOK);
	unsigned length = native_usb_prof(proc_task(p), (unsigned)strtoul((char *)context + (*(char *)context == 'w'), NULL, 10), *(char *)context == 'w', buffer, PROF_BYTES);
	bool good = length != 0 && blob_begin(length, "prof");
	for (unsigned at = 0; good && at < length; at += CHUNK) {
		unsigned n = MIN(length - at, CHUNK);
		memcpy(chunk, buffer + at, n);
		chunk_send(n);
		good = chunk_sent();
	}
	atomic_store(&blob_left, 0);
	kfree_data(buffer, PROF_BYTES);
	return PROC_RETURNED_DONE;
}

/* `launch MS NAME`: the start of NAME, not running yet: native_usb_launch's samples, and which process each number is. */
extern unsigned native_usb_launch(task_t (*find)(void *), void *what, unsigned ms, void *buffer, unsigned bytes);
struct wanted { const char *name; task_t task; };

static int
want_process(proc_t p, void *context)
{
	struct wanted *w = context;

	if (strcmp(proc_best_name(p), w->name) || proc_task(p) == NULL) {
		return PROC_RETURNED;
	}
	w->task = proc_task(p);
	task_reference(w->task);
	return PROC_RETURNED_DONE;
}

static task_t
want_task(void *name)
{
	struct wanted w = { name, NULL };

	proc_iterate(PROC_ALLPROCLIST, want_process, &w, NULL, NULL);
	return w.task;
}

static int
name_process(proc_t p, __unused void *context)
{
	printf("launch: pid %d %s\n", proc_pid(p), proc_best_name(p));
	return PROC_RETURNED;
}

static void
launch_thread(void *arguments, __unused wait_result_t result)
{
	char *name = strchr((char *)arguments, ' ');
	uint8_t *buffer = kalloc_data(PROF_BYTES, Z_WAITOK);
	unsigned length = name ? native_usb_launch(want_task, name + 1, (unsigned)strtoul((char *)arguments, NULL, 10), buffer, PROF_BYTES) : 0;

	proc_iterate(PROC_ALLPROCLIST, name_process, NULL, NULL, NULL);
	bool good = length != 0 && blob_begin(length, "launch");
	for (unsigned at = 0; good && at < length; at += CHUNK) {
		unsigned n = MIN(length - at, CHUNK);
		memcpy(chunk, buffer + at, n);
		chunk_send(n);
		good = chunk_sent();
	}
	atomic_store(&blob_left, 0);
	kfree_data(buffer, PROF_BYTES);
	printf("done: launch\n");
	thread_terminate(current_thread());
}

/* A thread of its own: what is to be sampled is mostly what the next commands (`swipe`) bring about. */
static void
prof_thread(void *arguments, __unused wait_result_t result)
{
	const char *name = strchr((char *)arguments, ' ');
	task_t task = NULL;

	for (unsigned i = 0; name != NULL && i < 1500 && (task = want_task((void *)(uintptr_t)(name + 1))) == NULL; i++) {    /* an app about to start */
		nap(2);
	}
	if (task) {
		task_deallocate(task);
	}
	proc_iterate(PROC_ALLPROCLIST, prof_process, arguments, NULL, NULL);
	printf("done: prof\n");
	thread_terminate(current_thread());
}

extern uint32_t zijin_gpu_trace(uint32_t ms, uint32_t hz, uint32_t flags, bool (*send)(const void *, uint32_t));
static uint32_t trace_fill;
static uint8_t *trace_buffer;

static bool
trace_flush(void)
{
	bool good = chunk_sent();
	if (good && trace_fill) {
		memcpy(chunk, trace_buffer, trace_fill);
		chunk_send(trace_fill);
		good = chunk_sent();
	}
	trace_fill = 0;
	return good;
}

static bool
trace_send(const void *bytes, uint32_t n)
{
	if (bytes == NULL) {
		trace_fill = 0;
		return blob_begin(n, "gputrace");
	}
	if (trace_fill + n > CHUNK && !trace_flush()) {
		return false;
	}
	memcpy(trace_buffer + trace_fill, bytes, n);
	trace_fill += n;
	return true;
}

static void
trace_thread(void *arguments, __unused wait_result_t result)
{
	uint32_t v[3] = {0};
	const char *p = arguments;

	for (int i = 0; i < 3 && *p; i++) {
		char *end = NULL;
		v[i] = (uint32_t)strtoul(p, &end, 10);
		p = end && *end ? end + 1 : "";
	}
	trace_buffer = kalloc_data(CHUNK, Z_WAITOK);
	uint32_t error = zijin_gpu_trace(v[0], v[1] * 1000000, v[2], trace_send);
	if (!error) {
		(void)trace_flush();
	}
	atomic_store(&blob_left, 0);
	kfree_data(trace_buffer, CHUNK);
	printf("done: gputrace %#x\n", error);
	thread_terminate(current_thread());
}

/* AOP's own count of the whole chip asleep: three records of 32 bytes at 0x48 (name, times, last in, last out, ticks in all). */
static void
slept(const char *mode)
{
	static vm_offset_t stats;
	char row[512];

	if (*mode) {
		printf("sleep: mode %s: %d\n", mode, armcpu_psci_idle_control(1, (int)strtoul(mode, NULL, 10)));
	}
	if (!stats) {
		stats = ml_io_map(0x0c3f0000, 0x400);
	}
	for (int i = 0; i < 3; i++) {
		volatile uint32_t *r = (volatile uint32_t *)(stats + 0x48 + 32 * i);
		uint32_t name[2] = {r[0], 0};
		printf("sleep: %s %u times, %llu ms\n", (char *)name, r[1], ((uint64_t)r[7] << 32 | r[6]) / 19200);
	}
	for (unsigned i = 0; i < 2 && armcpu_stats_row(i, row, sizeof(row)); i++) {
		printf("sleep: %s\n", row);
	}
}

static void
debug_thread(__unused void *parameter, __unused wait_result_t result)
{
	vfs_context_t ctx = vfs_context_kernel();

	chunk = kalloc_data(CHUNK, Z_WAITOK);
	for (;;) {
		uint32_t out = atomic_load(&queue_out), v[6] = {0};
		if (out == atomic_load(&queue_in)) {
			nap(20);
			continue;
		}
		const char *line = queue[out % COMMANDS], *arguments = strchr(line, ' ');
		arguments = arguments ? arguments + 1 : "";
		if (*line == 's' || *line == 't' || *line == 'b') {
			const char *p = arguments;
			for (int i = 0; i < 6 && *p; i++) {
				char *end = NULL;
				v[i] = (uint32_t)strtoul(p, &end, 10);
				p = end && *end ? end + 1 : "";
			}
		}
		if (!strncmp(line, "ls ", 3) || !strncmp(line, "get ", 4) || !strncmp(line, "rm ", 3)) {
			walk(arguments, *line, ctx);
		} else if (!strncmp(line, "gpureg ", 7)) {
			native_adreno_a6xx_print_register((uint32_t)strtoul(arguments, NULL, 16));
		} else if (!strncmp(line, "class ", 6)) {
			zijin_debug_class(arguments);
		} else if (!strncmp(line, "shot", 4)) {
			shots(v[0] >= 1 && v[0] <= 8 ? v[0] : 2, 1, 0);
		} else if (!strncmp(line, "burst ", 6)) {       /* COUNT MS X Y: a tap, then pictures */
			finger(v[2], v[3], v[2], v[3], 60, 0);
			shots(2, v[0], v[1]);
		} else if (!strncmp(line, "kill ", 5)) {
			proc_iterate(PROC_ALLPROCLIST, kill_process, (void *)(uintptr_t)arguments, NULL, NULL);
		} else if (!strncmp(line, "append ", 7)) {
			append((char *)(uintptr_t)arguments, ctx);
		} else if (!strncmp(line, "room ", 5)) {
			char *rest = NULL;
			uint32_t mib = (uint32_t)strtoul(arguments, &rest, 10);
			room(mib, *rest == ' ' ? rest + 1 : rest, ctx);
		} else if (!strncmp(line, "top ", 4)) {
			const char *name = strchr(arguments, ' ');
			top(v[0] ? v[0] : 1000, name ? name + 1 : "");
		} else if (!strncmp(line, "prof ", 5)) {       /* MS NAME: where its threads are, every millisecond; wMS: and where the drawing ones wait */
			static char asked[COMMAND_SIZE];
			thread_t thread;
			strlcpy(asked, arguments, sizeof(asked));
			if (kernel_thread_start(prof_thread, asked, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
			}
		} else if (!strncmp(line, "launch ", 7)) {
			static char asked[COMMAND_SIZE];
			thread_t thread;
			strlcpy(asked, arguments, sizeof(asked));
			if (kernel_thread_start(launch_thread, asked, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
			}
		} else if (!strncmp(line, "gputrace ", 9)) {   /* MS [MHZ] [FLAGS: 1 GMEM, 2 system memory, 4 tiles too]: what the GPU did */
			static char asked[COMMAND_SIZE];
			thread_t thread;
			strlcpy(asked, arguments, sizeof(asked));
			if (kernel_thread_start(trace_thread, asked, &thread) == KERN_SUCCESS) {
				thread_deallocate(thread);
			}
		} else if (!strcmp(line, "frames")) {
			zijin_display_frames();
		} else if (!strncmp(line, "hold ", 5)) {        /* 0 | 1: a picture waits for the refresh it is meant for, NativeLegacyDisplay.cpp */
			extern void zijin_display_hold(uint32_t on);
			zijin_display_hold((uint32_t)strtoul(arguments, NULL, 10));
		} else if (!strncmp(line, "lead ", 5)) {        /* US: the pictures' beat, NativeLegacyDisplay.cpp */
			extern void zijin_display_lead(uint32_t us);
			zijin_display_lead((uint32_t)strtoul(arguments, NULL, 10));
		} else if (!strncmp(line, "batt ", 5)) {        /* OPCODE FIRST [LAST | VALUE]: the charger's firmware, ZijinWifi/adsp.c */
			extern void battmgr_bench(uint32_t opcode, uint32_t first, uint32_t last);
			char *rest = NULL;
			uint32_t opcode = (uint32_t)strtoul(arguments, &rest, 16), first = (uint32_t)strtoul(rest, &rest, 16);
			battmgr_bench(opcode, first, (uint32_t)strtoul(rest, NULL, 16));
		} else if (!strncmp(line, "pmic ", 5)) {        /* PPID: the power chips' registers, native_usb_debug.c */
			extern void native_usb_pmic(uint32_t ppid);
			native_usb_pmic((uint32_t)strtoul(arguments, NULL, 16));
		} else if (!strncmp(line, "promise ", 8)) {     /* MS YIELD: how long a swap waits for its commands and for the GPU, NativeLegacyDisplay.cpp */
			extern volatile uint32_t zijin_promise_ms, zijin_yield_ms;
			char *rest = NULL;
			zijin_promise_ms = (uint32_t)strtoul(arguments, &rest, 10);
			zijin_yield_ms = (uint32_t)strtoul(rest, NULL, 10);
			printf("promise: %u ms, yield %u ms\n", zijin_promise_ms, zijin_yield_ms);
		} else if (!strncmp(line, "panel ", 6)) {       /* STEPS: 1 the rail, 2 the clock, 4 120 Hz */
			extern void zijin_panel_command(uint32_t steps);
			zijin_panel_command((uint32_t)strtoul(arguments, NULL, 10));
		} else if (!strncmp(line, "video ", 6)) {       /* STEP [DIRECT] | enc [W H] | enchevc [W H] | smmu | sid SID MASK | dbg MASK */
			extern void video_start(int stage);
			extern void iris_media_enc_selftest(uint32_t width, uint32_t height, bool hevc);
			extern void video_hw_smmu_dump(void);
			extern bool video_hw_add_stream(uint32_t sid, uint32_t mask);
			extern void video_set_debug(uint32_t mask);
			extern int zijin_vt_direct, zijin_video_pictures;
			if (!strncmp(arguments, "enc", 3)) {
				bool hevc = !strncmp(arguments, "enchevc", 7);
				const char *rest = arguments + (hevc ? 7 : 3);
				char *end = NULL;
				uint32_t w = *rest ? (uint32_t)strtoul(rest, &end, 10) : 0;
				uint32_t h = end && *end ? (uint32_t)strtoul(end + 1, NULL, 10) : 0;
				iris_media_enc_selftest(w, h, hevc);
			} else if (!strcmp(arguments, "smmu")) {
				video_hw_smmu_dump();
			} else if (!strncmp(arguments, "sid ", 4)) {
				char *end = NULL;
				uint32_t sid = (uint32_t)strtoul(arguments + 4, &end, 16);
				uint32_t mask = end && *end ? (uint32_t)strtoul(end + 1, NULL, 16) : 0;
				video_hw_add_stream(sid, mask);
			} else if (!strncmp(arguments, "dbg ", 4)) {
				video_set_debug((uint32_t)strtoul(arguments + 4, NULL, 16));
			} else {
				char *end = NULL;
				int step = (int)strtoul(arguments, &end, 10);
				if (end && *end) {
					zijin_vt_direct = (int)strtoul(end + 1, &end, 10);
					if (*end) {
						zijin_video_pictures = MAX(8, MIN(32, (int)strtoul(end + 1, NULL, 10)));
					}
				}
				video_start(step);
			}
		} else if (!strncmp(line, "mem", 3)) {          /* mem COUNT: once a second, that many times */
			for (uint32_t i = 0, n = (uint32_t)strtoul(arguments, NULL, 10); i == 0 || i < n; i++) {
				if (i) {
					nap(1000);
				}
				mem();
			}
		} else if (!strncmp(line, "sleep", 5)) {
			slept(arguments);
		} else if (!strncmp(line, "c0sleep", 7)) {
			extern void zijin_c0sleep_command(const char *args);
			zijin_c0sleep_command(arguments);
		} else if (!strncmp(line, "gpuidle", 7)) {
			extern void zijin_gpuidle_command(const char *args);
			zijin_gpuidle_command(arguments);
		} else if (!strcmp(line, "busy")) {
			zijin_debug_busy();
		} else if (!strcmp(line, "threads")) {          /* the kernel's own, and where they sleep */
			extern void native_usb_kernel_threads(void);
			native_usb_kernel_threads();
		} else if (!strncmp(line, "amps ", 5)) {        /* SECONDS: the current into the battery and from the port, on average */
			extern void battmgr_bench(uint32_t opcode, uint32_t first, uint32_t last);
			char *more;
			uint32_t seconds = (uint32_t)strtoul(arguments, &more, 10);
			battmgr_bench(0xa0, seconds, (uint32_t)strtoul(more, NULL, 10));
		} else if (!strncmp(line, "ufsrest ", 8)) {     /* US: the storage's link sleeps after so long without a request (0: never) */
			extern void zijin_ufs_rest(uint32_t us);
			zijin_ufs_rest((uint32_t)strtoul(arguments, NULL, 10));
		} else if (!strncmp(line, "dark ", 5)) {        /* 0|1: does the panel sleep with the display off, ZijinDisplay/DisplayHooks.cpp */
			extern void zijin_dark_command(uint32_t mask);
			zijin_dark_command((uint32_t)strtoul(arguments, NULL, 10));
		} else if (!strncmp(line, "rest ", 5)) {        /* 0 never, 1 always, 2 with the display: ZijinPower/ZijinRest.c */
			extern void zijin_rest_mode(uint32_t mode);
			zijin_rest_mode((uint32_t)strtoul(arguments, NULL, 0));
		} else if (!strncmp(line, "rpmh ", 5)) {        /* NAME|ADDRESS [VALUE]: a rail, clock or bus asked of RPMh, ZijinVideo/VideoHw.c */
			extern void zijin_rpmh_command(const char *arguments);
			zijin_rpmh_command(arguments);
		} else if (!strcmp(line, "remigrate")) {
			remigrate(ctx);
		} else if (!strncmp(line, "wifi", 4)) {
			zijin_wifi_command(line + 4);
		} else if (!strncmp(line, "modem", 5)) {
			extern void zijin_modem_command(const char *arguments);
			zijin_modem_command(line + 5);
		} else if (!strncmp(line, "haptic ", 7)) {     /* STEP, play W [GAIN], sound PEAK MS, regs, off: ZijinHaptic/haptic.c */
			zijin_haptic_command(arguments);
		} else if (!strncmp(line, "key ", 4)) {
			char *end = NULL;
			zijin_keys_injected = (uint32_t)strtoul(arguments, &end, 10) & 0xf;
			uint32_t held = end && *end ? (uint32_t)strtoul(end + 1, NULL, 10) : 120;
			nap(held < 50 ? 50 : held);
			zijin_keys_injected = 0;
			nap(50);
		} else if (!strncmp(line, "turn ", 5)) {        /* a UIDeviceOrientation: 1 upright, 2 upside down, 3 and 4 on a side */
			printf("turn %u: %s\n", v[0], zijin_orientation_publish(v[0]) ? "said" : "NOT said");
		} else if (!strncmp(line, "tap ", 4)) {
			finger(v[0], v[1], v[0], v[1], v[2] ? v[2] : 60, 0);
		} else {
			finger(v[0], v[1], v[2], v[3], v[4] ? v[4] : 300, v[5]);
		}
		printf("done: %s\n", line);
		atomic_store(&queue_out, out + 1);
	}
}

bool
zijin_debug_command(const char *line)
{
	static thread_t thread;

	if (strncmp(line, "ls ", 3) && strncmp(line, "get ", 4) && strncmp(line, "rm ", 3) && strncmp(line, "gpureg ", 7) && strncmp(line, "shot", 4) && strncmp(line, "tap ", 4) &&
	    strncmp(line, "swipe ", 6) && strncmp(line, "class ", 6) && strncmp(line, "burst ", 6) &&
	    strcmp(line, "remigrate") && strcmp(line, "frames") && strncmp(line, "lead ", 5) && strncmp(line, "hold ", 5) && strncmp(line, "promise ", 8) && strncmp(line, "batt ", 5) && strncmp(line, "pmic ", 5) && strcmp(line, "busy") && strncmp(line, "top ", 4) && strncmp(line, "launch ", 7) && strncmp(line, "kill ", 5) &&
	    strncmp(line, "append ", 7) && strncmp(line, "room ", 5) && strncmp(line, "prof ", 5) && strncmp(line, "wifi", 4) && strncmp(line, "modem", 5) && strncmp(line, "panel ", 6) && strncmp(line, "mem", 3) && strncmp(line, "video ", 6) &&
	    strncmp(line, "key ", 4) && strncmp(line, "gputrace ", 9) && strncmp(line, "haptic ", 7) && strncmp(line, "sleep", 5) && strncmp(line, "c0sleep", 7) && strncmp(line, "gpuidle", 7) && strncmp(line, "turn ", 5) &&
	    strcmp(line, "threads") && strncmp(line, "amps ", 5) && strncmp(line, "rest ", 5) && strncmp(line, "dark ", 5) && strncmp(line, "ufsrest ", 8) && strncmp(line, "rpmh ", 5)) {
		return false;
	}
	uint32_t in = atomic_load(&queue_in);
	if (in - atomic_load(&queue_out) == COMMANDS) {
		printf("busy: %s\n", line);
		return true;
	}
	strlcpy(queue[in % COMMANDS], line, COMMAND_SIZE);
	atomic_store(&queue_in, in + 1);
	if (!thread) {
		(void)kernel_thread_start(debug_thread, NULL, &thread);
	}
	return true;
}
