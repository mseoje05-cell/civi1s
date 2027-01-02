// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * UniXNU glue for the SM7325 modem stack (mpss.c, ipa.c, nas.c, cell.c, loc.c):
 *   - Read-only firmware lookup: /private/var/ngpu/firmware/modem/<name> first (optional hot override),
 *     then Android's FAT16/FAT32 modem partition on UFS via hakios_ufs_read_partition() (default order:
 *     modem_b, modem_a, modem; override with boot-arg modem_slot=a|b). Zero boot.img bloat.
 *   - Gated startup: runs automatically at boot ONLY when boot-arg modem=1 or modem_step>0 is passed.
 *     Without those boot-args this driver spawns no thread and touches neither modem hardware nor extra LUNs.
 *   - USB debug console entry: `modem [status|parts|start|stop]`.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>
#include "FatVolume.h"

extern int hakios_ufs_read_partition(const char *name, uint64_t offset, void *buf, uint64_t len, uint64_t *size_out);
extern void zijin_ufs_list_modem_partitions(void);
extern void hakios_mpss_init(void);
extern void hakios_mpss_stop(void);
extern void hakios_mpss_summary(void);
extern volatile int native_gpu_addon_stage;
extern kern_return_t thread_terminate(thread_t thread);

void zijin_modem_command(const char *arguments);
const uint8_t *zijin_modem_read_file(const char *name, uint64_t *size_out);
bool zijin_modem_has_firmware(void);
const char *zijin_modem_fw_source(void);
bool zijin_modem_manual;
uint32_t zijin_modem_manual_step;

static LCK_GRP_DECLARE(modem_glue_group, "zijin-modem");
static LCK_MTX_DECLARE(modem_fw_lock, &modem_glue_group);

struct modem_fat_ctx {
	char partition[24];
	uint64_t size;
};

static struct modem_fat_ctx fat_ctx;
static FatVolume fat_vol;
static bool fat_mounted;
static bool fat_failed;
static char fw_source_label[32] = "unmounted";
static bool boot_thread_started;

static int
fat_ufs_read(void *context, uint64_t offset, void *to, size_t length)
{
	struct modem_fat_ctx *ctx = context;

	return hakios_ufs_read_partition(ctx->partition, offset, to, (uint64_t)length, NULL);
}

static bool
fat_try_partition(const char *part_name)
{
	uint64_t part_size = 0;
	FatFile probe;

	if (hakios_ufs_read_partition(part_name, 0, NULL, 0, &part_size) != 0 || part_size < 4096) {
		return false;
	}
	strlcpy(fat_ctx.partition, part_name, sizeof(fat_ctx.partition));
	fat_ctx.size = part_size;
	if (fat_mount(&fat_vol, part_size, fat_ufs_read, &fat_ctx) != FatOk) {
		printf("modem-fw: %s (%llu MiB) is not a valid FAT16/FAT32 volume\n",
		    part_name, part_size / (1024ULL * 1024ULL));
		return false;
	}
	if (fat_open(&fat_vol, "image/modem.mdt", &probe) != FatOk || probe.directory || probe.size == 0) {
		printf("modem-fw: %s mounted, but image/modem.mdt not found\n", part_name);
		return false;
	}
	fat_mounted = true;
	fat_failed = false;
	snprintf(fw_source_label, sizeof(fw_source_label), "ufs:%s", part_name);
	printf("modem-fw: mounted %s (%llu MiB, %s, image/modem.mdt %u bytes)\n",
	    part_name, part_size / (1024ULL * 1024ULL), fat_vol.fat32 ? "FAT32" : "FAT16", probe.size);
	return true;
}

static bool
fat_ensure_mounted_locked(void)
{
	char slot[16] = "";
	const char *order[3];
	unsigned count = 0;

	if (fat_mounted) {
		return true;
	}
	if (fat_failed) {
		return false;
	}
	if (PE_parse_boot_arg_str("modem_slot", slot, sizeof(slot))) {
		if (slot[0] == 'a' || slot[0] == 'A') {
			order[count++] = "modem_a";
			order[count++] = "modem_b";
			order[count++] = "modem";
		} else if (slot[0] == 'b' || slot[0] == 'B') {
			order[count++] = "modem_b";
			order[count++] = "modem_a";
			order[count++] = "modem";
		}
	}
	if (count == 0) {
		order[count++] = "modem_b";
		order[count++] = "modem_a";
		order[count++] = "modem";
	}
	for (unsigned i = 0; i < count; i++) {
		if (fat_try_partition(order[i])) {
			return true;
		}
	}
	/* Do not latch fat_failed before NativeUfs finishes indexing; only latch once probe returns ENXIO after boot. */
	return false;
}

static uint8_t *
read_override_file(const char *name, uint64_t *size_out)
{
	vfs_context_t ctx = vfs_context_kernel();
	char path[160];
	vnode_t vp = NULLVP;
	off_t length = 0;
	uint8_t *data = NULL;
	int left = 0;

	if (rootvnode == NULLVP || name == NULL || name[0] == 0) {
		return NULL;
	}
	if (strnstr(name, "..", strlen(name)) != NULL) {
		return NULL;
	}
	snprintf(path, sizeof(path), "/private/var/ngpu/firmware/modem/%s", name);
	if (vnode_open(path, FREAD, 0, 0, &vp, ctx) != 0) {
		return NULL;
	}
	if (vnode_size(vp, &length, ctx) == 0 && length > 0 && length < 246LL * 1024 * 1024) {
		data = kalloc_data((vm_size_t)length, Z_WAITOK);
		if (data != NULL) {
			if (vn_rdwr(UIO_READ, vp, (caddr_t)data, (int)length, 0, UIO_SYSSPACE,
			    IO_NOAUTH, vfs_context_ucred(ctx), &left, vfs_context_proc(ctx)) != 0 || left != 0) {
				kfree_data(data, (vm_size_t)length);
				data = NULL;
			} else if (size_out != NULL) {
				*size_out = (uint64_t)length;
			}
		}
	}
	vnode_close(vp, FREAD, ctx);
	return data;
}

const char *
zijin_modem_fw_source(void)
{
	return fw_source_label;
}

bool
zijin_modem_has_firmware(void)
{
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULLVP;
	bool found = false;

	if (rootvnode != NULLVP &&
	    vnode_lookup("/private/var/ngpu/firmware/modem/modem.mdt", 0, &vp, ctx) == 0) {
		vnode_put(vp);
		return true;
	}
	lck_mtx_lock(&modem_fw_lock);
	found = fat_ensure_mounted_locked();
	lck_mtx_unlock(&modem_fw_lock);
	return found;
}

const uint8_t *
zijin_modem_read_file(const char *name, uint64_t *size_out)
{
	uint8_t *data;
	char alt[160];
	FatFile file;

	if (name == NULL || name[0] == 0 || size_out == NULL) {
		return NULL;
	}
	*size_out = 0;
	data = read_override_file(name, size_out);
	if (data != NULL) {
		return data;
	}
	if (strnstr(name, "..", strlen(name)) != NULL) {
		return NULL;
	}
	lck_mtx_lock(&modem_fw_lock);
	if (!fat_ensure_mounted_locked()) {
		lck_mtx_unlock(&modem_fw_lock);
		return NULL;
	}
	int rc;
	if (strncmp(name, "image/", 6) == 0) {
		rc = fat_open(&fat_vol, name, &file);
	} else {
		snprintf(alt, sizeof(alt), "image/%s", name);
		rc = fat_open(&fat_vol, alt, &file);
		if (rc != FatOk) {
			rc = fat_open(&fat_vol, name, &file);
		}
	}
	if (rc == FatOk && !file.directory && file.size > 0 && file.size < 246u * 1024u * 1024u) {
		data = kalloc_data(file.size, Z_WAITOK);
		if (data != NULL) {
			if (fat_read(&fat_vol, &file, 0, data, file.size) != FatOk) {
				kfree_data(data, file.size);
				data = NULL;
			} else {
				*size_out = file.size;
			}
		}
	}
	lck_mtx_unlock(&modem_fw_lock);
	return data;
}

static void
modem_boot_thread(__unused void *param, __unused wait_result_t result)
{
	uint64_t dummy = 0;

	/* Wait for Data/addon staging (up to 30 s) so we do not contend with early GPU/Wi-Fi bring-up. */
	for (int i = 0; native_gpu_addon_stage != 5 && i < 300; i++) {
		assert_wait_timeout((event_t)&boot_thread_started, THREAD_UNINT, 100, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	/* Let early Wi-Fi/ADSP bring-up and USB debug enumeration settle before touching UFS/modem. */
	for (int i = 0; i < 50; i++) {
		assert_wait_timeout((event_t)&boot_thread_started, THREAD_UNINT, 100, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	/* Also wait up to 30 s for NativeUfs GPT partition lookup to become ready. */
	for (int i = 0; i < 150; i++) {
		if (hakios_ufs_read_partition("modem_b", 0, NULL, 0, &dummy) == 0 ||
		    hakios_ufs_read_partition("modem_a", 0, NULL, 0, &dummy) == 0 ||
		    hakios_ufs_read_partition("modem", 0, NULL, 0, &dummy) == 0) {
			break;
		}
		assert_wait_timeout((event_t)&boot_thread_started, THREAD_UNINT, 200, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	hakios_mpss_init();
	thread_terminate(current_thread());
}

void
zijin_modem_command(const char *arguments)
{
	while (arguments != NULL && *arguments == ' ') {
		arguments++;
	}
	if (arguments == NULL || arguments[0] == 0 || strcmp(arguments, "status") == 0) {
		hakios_mpss_summary();
	} else if (strcmp(arguments, "parts") == 0) {
		zijin_ufs_list_modem_partitions();
	} else if (strcmp(arguments, "stop") == 0) {
		hakios_mpss_stop();
	} else if (strcmp(arguments, "start") == 0) {
		zijin_modem_manual = true;
		zijin_modem_manual_step = 0;
		hakios_mpss_init();
		zijin_modem_manual = false;
	} else if (strncmp(arguments, "step ", 5) == 0) {
		uint32_t n = (uint32_t)strtoul(arguments + 5, NULL, 10);
		if (n < 1 || n > 11) {
			printf("modem: step must be 1..11\n");
			return;
		}
		zijin_modem_manual = true;
		zijin_modem_manual_step = n;
		hakios_mpss_init();
		zijin_modem_manual = false;
		zijin_modem_manual_step = 0;
	} else {
		printf("modem: usage: modem [status|parts|step N|start|stop]\n");
	}
}

static void
start_modem_boot(__unused const void *argument)
{
	uint32_t on = 0, step = 0;
	thread_t thread;

	PE_parse_boot_argn("modem", &on, sizeof(on));
	PE_parse_boot_argn("modem_step", &step, sizeof(step));
	if (on != 1 && step == 0) {
		return;
	}
	if (!boot_thread_started &&
	    kernel_thread_start(modem_boot_thread, NULL, &thread) == KERN_SUCCESS) {
		boot_thread_started = true;
		thread_deallocate(thread);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_modem_boot, 0);
