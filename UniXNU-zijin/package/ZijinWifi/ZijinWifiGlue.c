/*
 * What the hakiOS Wi-Fi driver (this directory; its kernel's drivers/board) finds around it, here on UniXNU: the board's
 * numbers, the firmware's files (Data's /private/var/ngpu/firmware/wifi, put there by the GPU addon's loader), the radio's
 * interrupts through ArmCpu, and its start: boot-arg wifi=1, or `wifi NAME=VALUE ...` on the USB log port.
 */
#undef PE_parse_boot_argn
#undef PE_parse_boot_arg_str
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>
#include "board.h"
#include "ipc.h"
#include "kernel.h"
#include "log.h"
#include <sys/board/audio.h>
#include <os/atomic_private.h>

void hakios_wifi_init(void);
void hakios_adsp_init(void);
void hakios_wifi_stop(void);
void hakios_apple80211_summary(void);
void zijin_wifi_command(const char *arguments);

static LCK_GRP_DECLARE(glue_group, "zijin-wifi");
LCK_MTX_DECLARE(hakios_aop_mailbox_lock, &glue_group);
LCK_MTX_DECLARE(hakios_smem_alloc_lock, &glue_group);
LCK_MTX_DECLARE(hakios_rsc_lock, &glue_group);
LCK_MTX_DECLARE(hakios_smmu_lock, &glue_group);
static LCK_MTX_DECLARE(spmi_lock, &glue_group);

void hakios_spmi_lock(void) { lck_mtx_lock(&spmi_lock); }
void hakios_spmi_unlock(void) { lck_mtx_unlock(&spmi_lock); }
void loader_log_putc(__unused char c) {}
void loader_log_line(__unused const char *line) {}
void loader_return(void) {}

/* the Civi 1S: hakiOS's boards/zijin/{soc.dtsi,board.dts} */
static const struct hakios_board zijin = {
	.name = "zijin", .description = "Xiaomi Civi 1S", .soc = "sm7325", .features = HAKIOS_HAS_WIFI_WCN6750 | HAKIOS_HAS_ADSP | HAKIOS_HAS_SPEAKER_AW88261 | HAKIOS_HAS_MODEM_SM7325 | HAKIOS_HAS_MIC_WCD938X,
	.spmi = { .core = 0x0c440000, .cnfg = 0x0c40a000, .observer = 0x0e600000, .channels = 0x0c600000, .ee = 0 },
	.pins = { .tlmm = 0x0f100000 },
	.smmu = { .apps = 0x15000000, .audio_stream = { 0x1801, 0 }, .wifi_stream = { 0x1c00, 1 } },
	.ipc = { .aoss = 0x0c300000, .ipcc = 0x00408000, .smem = 0x80900000, .smem_size = 0x200000, .smem_lock = 0x01f43000 },
	.rpmh = { .cmd_db = 0x80860000, .cmd_db_size = 0x20000, .rsc = 0x18220000, .tcs_offset = 0xd00 },
	.wifi = { .dsp_memory = 0x9ae00000, .dsp_memory_size = 0x01900000, .pin = { 84, 85, 86 }, .supply = { "smpb7", "smpb1", "smpb8" },
		  .board_data = "bd_k9e.elf", .regdb = "regdb_xiaomi.bin" },
	.adsp = { .firmware = "private/var/ngpu/firmware/adsp", .memory = 0x86700000, .memory_size = 0x04000000 },
	.speaker = { .sda = 12, .scl = 13, .address = { 0x34, 0x35 }, .interrupt = { 102, 24 }, .sound_pin = { 97, 100, 98, 99 }, .sound_function = 1 },
	.lpass = { .tx_macro = 0x03220000, .va_macro = 0x03370000, .tx_swr = 0x03230000, .tx_swr_hctl = 0x032a90a8,
		   .lpi = 0x033c0000, .lpi_slew = 0x0355a000, .swr_tx_pin_count = 4,
		   .swr_tx_pins = { 0, 1, 2, 14 }, .swr_tx_slew = { 0, 2, 4, 6 } },
	.mic = { .wired = 1, .codec_reset = 83 },
};
const struct hakios_board *hakios_board(void) { return &zijin; }
bool hakios_board_has(uint32_t feature) { return (zijin.features & feature) != 0; }

/* ---- files ------------------------------------------------------------------------------------------- */

static struct { char name[24]; uint8_t *data; uint64_t size; } files[24];
static LCK_MTX_DECLARE(files_lock, &glue_group);

/* A firmware file, read once and kept. */
const uint8_t *
hakios_image_file(__unused const char *dir, const char *name, uint64_t *size, __unused int *disk)
{
	vfs_context_t ctx = vfs_context_kernel();
	const uint8_t *found = NULL;
	char path[96];
	vnode_t vp = NULLVP;
	off_t length = 0;
	unsigned n;

	lck_mtx_lock(&files_lock);
	for (n = 0; n < sizeof(files) / sizeof(files[0]) && files[n].data; n++) {
		if (strcmp(files[n].name, name) == 0) {
			goto out;
		}
	}
	snprintf(path, sizeof(path), "/private/var/ngpu/firmware/wifi/%s", name);
	if (n == sizeof(files) / sizeof(files[0]) || vnode_open(path, FREAD, 0, 0, &vp, ctx)) {
		goto out;
	}
	if (vnode_size(vp, &length, ctx) == 0 && length > 0 && length < 32 * 1024 * 1024) {
		uint8_t *data = kalloc_data((vm_size_t)length, Z_WAITOK | Z_ZERO);
		int left = 0;
		if (data && (vn_rdwr(UIO_READ, vp, (caddr_t)data, (int)length, 0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &left,
		    vfs_context_proc(ctx)) || left)) {
			kfree_data(data, (vm_size_t)length);
			data = NULL;
		}
		if (data) {
			strlcpy(files[n].name, name, sizeof(files[n].name));
			files[n].size = (uint64_t)length;
			files[n].data = data;
		}
	}
	vnode_close(vp, FREAD, ctx);
out:
	if (n < sizeof(files) / sizeof(files[0]) && files[n].data) {
		found = files[n].data;
		*size = files[n].size;
	}
	lck_mtx_unlock(&files_lock);
	return found;
}

/* ---- the audio DSP's surroundings ---------------------------------------------------------------------- */

void hakios_rpmh_lock(void) { lck_mtx_lock(&hakios_rsc_lock); }
void hakios_rpmh_unlock(void) { lck_mtx_unlock(&hakios_rsc_lock); }
void hakios_tl(__unused const char *format, ...) {}
bool hakios_audio_recording_mic(void) { return false; }
void hakios_haptic_pretend(__unused uint32_t peak) {}
bool hakios_audio_recording_fed(void) { return false; }
void hakios_audio_record_fed(__unused const int16_t *frames, __unused uint32_t count) {}

/* What Darwin plays goes to `sink' (sound.c), at the volume it set last. */
static hakios_audio_sink_t audio_sink;
static struct { uint32_t below, generation; bool muted, set; } audio_volume;

void
hakios_audio_set_sink(__unused const char *name, hakios_audio_sink_t sink)
{
	audio_sink = sink;
}

/* BoardAudio.cpp: the service that the audio server's plug-in (hal/ZijinAudio.c) opens */
void ZijinAudioStart(void);

uint32_t
zijin_audio_play(const int16_t *frames, uint32_t count)
{
	hakios_audio_sink_t sink = audio_sink;

	return sink ? sink(frames, count) : 0;
}

extern void hakios_sound_wake(void);

void
zijin_audio_set_volume(uint32_t below, bool muted)
{
	audio_volume.below = below;
	audio_volume.muted = muted;
	audio_volume.set = true;
	audio_volume.generation++;
	hakios_sound_wake();
}

bool
hakios_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	*below = audio_volume.below;
	*muted = audio_volume.muted;
	*generation = audio_volume.generation;
	return audio_volume.set;
}

/* ---- options ----------------------------------------------------------------------------------------- */

static struct { char name[24]; uint32_t value; } options[24];

boolean_t
zijin_wifi_argn(const char *name, void *value, int size)
{
	for (unsigned i = 0; i < sizeof(options) / sizeof(options[0]) && options[i].name[0]; i++) {
		if (strcmp(options[i].name, name) == 0 && size == sizeof(uint32_t)) {
			memcpy(value, &options[i].value, sizeof(uint32_t));
			return TRUE;
		}
	}
	return PE_parse_boot_argn(name, value, size);
}

/* The radio's address is the file "mac" beside the firmware: not a boot argument, those are printed. */
boolean_t
zijin_wifi_args(const char *name, char *value, int size)
{
	uint64_t length = 0;
	const uint8_t *file = strcmp(name, "wifi_mac") == 0 ? hakios_image_file("fw", "mac", &length, NULL) : NULL;

	if (file != NULL && length < (uint64_t)size) {
		memcpy(value, file, length);
		value[length] = 0;
		while (length && (value[length - 1] == '\n' || value[length - 1] == '\r' || value[length - 1] == ' ')) {
			value[--length] = 0;
		}
		return TRUE;
	}
	return PE_parse_boot_arg_str(name, value, size);
}

/* ---- the radio's interrupts ---------------------------------------------------------------------------- */

extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
extern int armcpu_spi_mask(uint32_t intid, bool masked);
kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context);
void gic_v3_spi_mask(uint32_t intid);
void gic_v3_spi_unmask(uint32_t intid);
void gic_v3_spi_detach(uint32_t intid);
uint64_t gic_v3_spi_count(uint32_t intid);

static struct spi { uint32_t intid; bool registered; void (*handler)(void *, uint32_t); void *context; uint64_t count; } spis[32];

static struct spi *
spi_of(uint32_t intid)
{
	for (unsigned i = 0; i < 32; i++) {
		if (spis[i].intid == intid) {
			return &spis[i];
		}
	}
	return NULL;
}

static void
spi_arrived(void *context)
{
	struct spi *spi = context;

	spi->count++;
	if (spi->handler) {
		spi->handler(spi->context, spi->intid);
	} else {
		(void)armcpu_spi_mask(spi->intid, true);
	}
}

kern_return_t
gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *, uint32_t), void *context)
{
	struct spi *spi = spi_of(intid);

	if (spi == NULL && (spi = spi_of(0)) == NULL) {
		return KERN_RESOURCE_SHORTAGE;
	}
	(void)armcpu_spi_mask(intid, true);
	spi->intid = intid;
	spi->context = context;
	spi->handler = handler;
	if (!spi->registered) {         /* ArmCpu keeps a line's handler for good: it is this file's, whoever is behind it */
		int error = armcpu_spi_attach(intid, edge, spi_arrived, spi, NULL, NULL);
		if (error) {
			printf("wifi: interrupt %u is not registered: %x\n", intid, error);
			spi->handler = NULL;
			return KERN_FAILURE;
		}
		spi->registered = true;
	}
	return KERN_SUCCESS;
}

void gic_v3_spi_mask(uint32_t intid) { (void)armcpu_spi_mask(intid, true); }
void gic_v3_spi_unmask(uint32_t intid) { (void)armcpu_spi_mask(intid, false); }

void
gic_v3_spi_detach(uint32_t intid)
{
	struct spi *spi = spi_of(intid);

	(void)armcpu_spi_mask(intid, true);
	if (spi != NULL) {
		spi->handler = NULL;
	}
}

uint64_t
gic_v3_spi_count(uint32_t intid)
{
	struct spi *spi = spi_of(intid);

	return spi ? spi->count : 0;
}

/* ---- shared IPCC doorbell interrupt (SPI 229 = GIC INTID 261, level high) ------------------------------ */

#define IPCC_SPI_INTID          (229u + 32u)
#define IPCC_MPSS_CLIENT        2u
#define IPCC_LPASS_CLIENT       3u
#define IPCC_WPSS_CLIENT        24u

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern bool zijin_resting(void);
extern uint64_t zijin_rest_deadline(uint32_t rest_ms);

static LCK_MTX_DECLARE(ipcc_irq_lock, &glue_group);
static vm_offset_t ipcc_irq_va;
static volatile uint32_t ipcc_irq_state;        /* 0: not tried, 1: active, 2: disabled/failed */
static volatile uint32_t ipcc_wpss_seq;
static volatile uint32_t ipcc_lpass_seq;
static volatile uint32_t ipcc_mpss_seq;
static volatile uint32_t ipcc_other_seq;
static volatile uint32_t ipcc_irq_fires;

static volatile uint32_t *
ipcc_seq_for(uint32_t client)
{
	if (client == IPCC_WPSS_CLIENT) {
		return &ipcc_wpss_seq;
	}
	if (client == IPCC_LPASS_CLIENT) {
		return &ipcc_lpass_seq;
	}
	if (client == IPCC_MPSS_CLIENT) {
		return &ipcc_mpss_seq;
	}
	return &ipcc_other_seq;
}

static void
ipcc_irq_handler(__unused void *context)
{
	vm_offset_t base = ipcc_irq_va;
	bool wpss = false, lpass = false, mpss = false;
	unsigned n;

	os_atomic_inc(&ipcc_irq_fires, relaxed);
	for (n = 0; n < 64; n++) {
		uint32_t who = *(volatile uint32_t *)(base + IPCC_RECEIVED);

		if (who == IPCC_NOBODY) {
			break;
		}
		*(volatile uint32_t *)(base + IPCC_CLEAR) = who;
		__asm__ volatile("dsb sy" ::: "memory");
		uint32_t client = who >> 16;
		if (client == IPCC_WPSS_CLIENT) {
			os_atomic_inc(&ipcc_wpss_seq, release);
			wpss = true;
		} else if (client == IPCC_LPASS_CLIENT) {
			os_atomic_inc(&ipcc_lpass_seq, release);
			lpass = true;
		} else if (client == IPCC_MPSS_CLIENT) {
			os_atomic_inc(&ipcc_mpss_seq, release);
			mpss = true;
		} else {
			os_atomic_inc(&ipcc_other_seq, release);
		}
	}
	if (n == 64) {
		(void)armcpu_spi_mask(IPCC_SPI_INTID, true);
		os_atomic_store(&ipcc_irq_state, 2, release);
		os_atomic_inc(&ipcc_wpss_seq, release);
		os_atomic_inc(&ipcc_lpass_seq, release);
		os_atomic_inc(&ipcc_mpss_seq, release);
		thread_wakeup((event_t)&ipcc_wpss_seq);
		thread_wakeup((event_t)&ipcc_lpass_seq);
		thread_wakeup((event_t)&ipcc_mpss_seq);
		return;
	}
	if (wpss) {
		thread_wakeup((event_t)&ipcc_wpss_seq);
	}
	if (lpass) {
		thread_wakeup((event_t)&ipcc_lpass_seq);
	}
	if (mpss) {
		thread_wakeup((event_t)&ipcc_mpss_seq);
	}
}

void
hakios_ipcc_irq_start(void)
{
	uint32_t want = 1, readback = 0;

	if (os_atomic_load(&ipcc_irq_state, acquire) != 0) {
		return;
	}
	lck_mtx_lock(&ipcc_irq_lock);
	if (os_atomic_load(&ipcc_irq_state, acquire) != 0) {
		lck_mtx_unlock(&ipcc_irq_lock);
		return;
	}
	PE_parse_boot_argn("ipcc_irq", &want, sizeof(want));
	if (!want || hakios_board()->ipc.ipcc == 0) {
		os_atomic_store(&ipcc_irq_state, 2, release);
		lck_mtx_unlock(&ipcc_irq_lock);
		return;
	}
	if (!ipcc_irq_va) {
		ipcc_irq_va = ml_io_map((vm_offset_t)hakios_board()->ipc.ipcc, 0x1000);
	}
	if (!ipcc_irq_va) {
		os_atomic_store(&ipcc_irq_state, 2, release);
		lck_mtx_unlock(&ipcc_irq_lock);
		return;
	}
	/* Drain any stale pending rings before unmasking the level-triggered SPI. */
	for (unsigned i = 0; i < 32; i++) {
		uint32_t who = *(volatile uint32_t *)(ipcc_irq_va + IPCC_RECEIVED);
		if (who == IPCC_NOBODY) {
			break;
		}
		*(volatile uint32_t *)(ipcc_irq_va + IPCC_CLEAR) = who;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	os_atomic_store(&ipcc_irq_state, 1, release);
	int error = armcpu_spi_attach(IPCC_SPI_INTID, false, ipcc_irq_handler, NULL, &readback, NULL);
	if (error != 0 || (readback & 3u) != 3u) {
		(void)armcpu_spi_mask(IPCC_SPI_INTID, true);
		os_atomic_store(&ipcc_irq_state, 2, release);
		printf("ipcc: SPI %u attach failed (err=%#x readback=%#x), staying on polling\n", IPCC_SPI_INTID, error, readback);
	} else {
		printf("ipcc: SPI %u attached (readback=%#x)\n", IPCC_SPI_INTID, readback);
	}
	lck_mtx_unlock(&ipcc_irq_lock);
}

bool
hakios_ipcc_irq_ready(void)
{
	return os_atomic_load(&ipcc_irq_state, acquire) == 1;
}

uint32_t
hakios_ipcc_count(uint32_t client)
{
	return os_atomic_load(ipcc_seq_for(client), acquire);
}

void
hakios_ipcc_wake(uint32_t client)
{
	volatile uint32_t *seq = ipcc_seq_for(client);

	os_atomic_inc(seq, release);
	thread_wakeup((event_t)seq);
}

void
hakios_ipcc_wait(uint32_t client, uint32_t *seen, uint32_t timeout_ms, bool align_rest)
{
	volatile uint32_t *seq = ipcc_seq_for(client);
	uint32_t cur = os_atomic_load(seq, acquire);

	if (cur != *seen) {
		*seen = cur;
		return;
	}
	uint64_t deadline;
	if (align_rest && zijin_resting()) {
		deadline = zijin_rest_deadline(timeout_ms);
	} else {
		clock_interval_to_deadline(timeout_ms, NSEC_PER_MSEC, &deadline);
	}
	assert_wait_deadline((event_t)seq, THREAD_UNINT, deadline);
	cur = os_atomic_load(seq, acquire);
	if (cur != *seen) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		*seen = cur;
		return;
	}
	thread_block(THREAD_CONTINUE_NULL);
	*seen = os_atomic_load(seq, acquire);
}

/* ---- the start ----------------------------------------------------------------------------------------- */

static LCK_GRP_DECLARE(scm_lock_group, "zijin.scm");
static LCK_MTX_DECLARE(scm_lock, &scm_lock_group);

bool
zijin_scm_lock(void)
{
	if (get_preemption_level() != 0 || !ml_get_interrupts_enabled()) {
		return false;
	}
	lck_mtx_lock(&scm_lock);
	return true;
}

void
zijin_scm_unlock(bool taken)
{
	if (taken) {
		lck_mtx_unlock(&scm_lock);
	}
}

static bool started;
extern bool hakios_wifi_radio_address(uint8_t *address);
extern void ZijinHardwareAnswers(const uint8_t *address);

static void
start_thread(void *what, __unused wait_result_t result)
{
	extern volatile int native_gpu_addon_stage;     /* 5: the addon's files are on the Data volume; negative: they are not */
	uint64_t size;

	for (int i = 0; native_gpu_addon_stage != 5 && i < 3000; i++) {
		assert_wait_timeout((event_t)&started, THREAD_UNINT, 100, NSEC_PER_MSEC);
		thread_block(THREAD_CONTINUE_NULL);
	}
	ZijinAudioStart();
	if ((uintptr_t)what & 2) {
		hakios_adsp_init();             /* (adsp=1) */
	}
	if (!((uintptr_t)what & 1)) {
		/* not asked for */
	} else if (hakios_image_file("fw", "wpss.mdt", &size, NULL) == NULL) {
		printf("wifi: no firmware (addon stage %d)\n", native_gpu_addon_stage);
	} else {
		uint8_t address[6];
		ZijinHardwareAnswers(hakios_wifi_radio_address(address) ? address : NULL);
		hakios_wifi_init();
	}
	thread_terminate(current_thread());
}

/* what: 1 the radio, 2 the audio DSP; the audio server's way in is there without either */
static void
start(uintptr_t what)
{
	thread_t thread;

	if (!started && kernel_thread_start(start_thread, (void *)what, &thread) == KERN_SUCCESS) {
		started = true;
		thread_deallocate(thread);
	}
}

/* `wifi`: what has been asked of the radio; `wifi stop`; `wifi NAME=VALUE ...`: the start with these options, once. */
void
zijin_wifi_command(const char *arguments)
{
	unsigned n = 0;

	while (*arguments == ' ') {
		arguments++;
	}
	if (*arguments == 0) {
		hakios_apple80211_summary();
	} else if (strcmp(arguments, "stop") == 0) {
		hakios_wifi_stop();
	} else if (started) {
		printf("wifi: started already\n");
	} else {
		for (const char *at = arguments; *at && n < sizeof(options) / sizeof(options[0]);) {
			const char *equals = strchr(at, '='), *end = strchr(at, ' ');
			if (equals != NULL && (size_t)(equals - at) < sizeof(options[0].name)) {
				options[n].value = (uint32_t)strtoul(equals + 1, NULL, 0);
				strlcpy(options[n++].name, at, (size_t)(equals - at) + 1);
			}
			at = end ? end + 1 : at + strlen(at);
		}
		start(1 | 2);
	}
}

static void
start_boot(__unused const void *argument)
{
	uint32_t wifi = 0, adsp = 0;

	PE_parse_boot_argn("wifi", &wifi, sizeof(wifi));
	PE_parse_boot_argn("adsp", &adsp, sizeof(adsp));
	start((wifi == 1 ? 1 : 0) | (adsp == 1 ? 2 : 0));
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_boot, 0);
