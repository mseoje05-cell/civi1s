/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The SM7325's video processor from below (VideoHw.h). Where the numbers are from: "dt" is the phone's own device tree
 * (qcom,vidc@aa00000, clock-controller@aaf0000), "linux" the kernel's drivers for the same chip: clk/qcom/videocc-sc7280.c,
 * gcc-sc7280.c, clk-alpha-pll.c, gdsc.c, interconnect/qcom/sc7280.c, media/platform/qcom/iris (iris_vpu_common.c, iris_vpu2.c,
 * iris_hfi_queue.c, iris_firmware.c) and venus (hfi_venus.c). A read of a register whose clock is off is an external abort, a
 * panic: nothing of the core is touched before video_hw_power_on() has seen its power and clocks on.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/systm.h>
#include <sys/vnode_internal.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include "kernel.h"
#define HAKIOS_MMIO_EXACT       /* the SMMU is the hypervisor's imitation of one (mmio.h) */
#include "mmio.h"
#include "cache.h"
#include "cmd_db.h"
#include "mdt.h"
#include "scm.h"
#include "smmu.h"
#include "time.h"
#include "VideoHw.h"

extern lck_mtx_t hakios_smmu_lock;      /* ZijinWifiGlue.c: whoever looks for a free context of the SMMU */
extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context, uint32_t *readback, uint64_t *router);
extern int armcpu_spi_mask(uint32_t intid, bool masked);

#define VIDEO_REGISTERS         0x0aa00000u     /* dt: reg of qcom,vidc, 1 MiB; the last 64 KiB are the clock controller's */
#define VIDEO_INTERRUPT         206             /* dt: SPI 174, level */
#define VIDEO_MEMORY            0x8b200000u     /* dt: pil_video_mem; in the boot loader's "PIL Reserved" range */
#define VIDEO_MEMORY_SIZE       0x500000u
#define VIDEO_FILES             "/private/var/ngpu/firmware/video/vpu20_1v"

static struct { vm_offset_t vpu, clocks, gcc, rsc, smmu; } at;

static vm_offset_t
map(vm_offset_t *where, uint32_t physical, uint32_t size)
{
	if (*where == 0) {
		*where = ml_io_map(physical, size);
	}
	return *where;
}

static void
bits(vm_offset_t reg, uint32_t clear, uint32_t set)
{
	wr(reg, (rd(reg) & ~clear) | set);
}

/* until (register & mask) == value; false after `us' */
static bool
until(vm_offset_t reg, uint32_t mask, uint32_t value, uint32_t us)
{
	uint64_t began = now_us();

	while ((rd(reg) & mask) != value) {
		if (now_us() - began > us) {
			return (rd(reg) & mask) == value;
		}
		sleep_us(20);
	}
	return true;
}

/* ---- the rail and the buses: requests to RPMh (as adsp.c's rails()) ------------------------------------------------ */

#define RSC                     0x18220000u     /* the processors' requests; its first TCS is for those made at once */
#define RSC_IRQ_STATUS          0xd04
#define RSC_IRQ_CLEAR           0xd08
#define TCS_WAIT_FOR_DONE       0xd10
#define TCS_CONTROL             0xd14
#define TCS_STATUS              0xd18           /* not zero: idle */
#define TCS_ENABLED             0xd1c
#define TCS_COMMAND(c)          (0xd30 + 20 * (c))      /* message id, address, value, status, answer */
#define TCS_ACTIVE_MODE         (1u << 16)
#define TCS_TRIGGER             (1u << 24)
#define MSGID_READ              (8u | 1u << 8)
#define MSGID_WRITE             (MSGID_READ | 1u << 16)
#define CMD_DB                  0x80860000u     /* the boot loader's command database */
#define CMD_DB_BYTES            0x20000u

struct request { uint32_t address, value; };

static bool
rpmh(struct request *request, uint32_t count, bool read)
{
	vm_offset_t rsc = map(&at.rsc, RSC, 0x10000);
	bool done = false;

	hakios_rpmh_lock();
	if (rd(rsc + TCS_STATUS) != 0) {
		wr(rsc + RSC_IRQ_CLEAR, 1);
		for (uint32_t c = 0; c < count; c++) {
			wr(rsc + TCS_COMMAND(c), read ? MSGID_READ : MSGID_WRITE);
			wr(rsc + TCS_COMMAND(c) + 4, request[c].address);
			wr(rsc + TCS_COMMAND(c) + 8, read ? 0 : request[c].value);
		}
		wr(rsc + TCS_WAIT_FOR_DONE, (1u << count) - 1);
		wr(rsc + TCS_ENABLED, (1u << count) - 1);
		hakios_barrier();
		bits(rsc + TCS_CONTROL, TCS_TRIGGER, 0);
		bits(rsc + TCS_CONTROL, 0, TCS_ACTIVE_MODE);
		bits(rsc + TCS_CONTROL, 0, TCS_TRIGGER);
		done = until(rsc + RSC_IRQ_STATUS, 1, 1, 50000);
		if (read) {
			request[0].value = rd(rsc + TCS_COMMAND(0) + 16);
		}
		wr(rsc + RSC_IRQ_CLEAR, 1);
		bits(rsc + TCS_CONTROL, TCS_TRIGGER | TCS_ACTIVE_MODE, 0);
		wr(rsc + TCS_ENABLED, 0);
	}
	hakios_rpmh_unlock();
	return done;
}

static const struct cmd_db_header *
commands(void)
{
	static const struct cmd_db_header *db;

	if (db == NULL) {
		db = (const struct cmd_db_header *)ml_io_map_unmappable(CMD_DB, CMD_DB_BYTES, VM_WIMG_WCOMB);
	}
	return db;
}

/* The USB command `rpmh NAME|ADDRESS [VALUE]` (hexadecimal): what RPMh says of it, and the value asked for. A measuring tool. */
void
zijin_rpmh_command(const char *arguments)
{
	struct request one = { 0 };
	const char *value = NULL;
	char name[16];
	bool done;

	strlcpy(name, arguments, sizeof(name));
	for (char *at = name; *at; at++) {
		if (*at == ' ') {
			*at = 0;
			value = arguments + (at - name) + 1;
			break;
		}
	}
	one.address = hakios_cmd_db_address(commands(), CMD_DB_BYTES, name);
	one.address = one.address != 0 ? one.address : (uint32_t)strtoul(name, NULL, 16);
	if (one.address == 0) {
		printf("rpmh: %s: unknown resource (refusing addr 0)\n", name);
		return;
	}
	done = rpmh(&one, 1, true);
	printf("rpmh: %s %#x: %#x (%s)\n", name, one.address, one.value, done ? "answered" : "NO answer");
	if (value != NULL) {
		one.value = (uint32_t)strtoul(value, NULL, 16);
		done = rpmh(&one, 1, false);
		printf("rpmh: %s := %#x (%s)\n", name, one.value, done ? "taken" : "NOT taken");
	}
}

/*
 * While the OLED panel sleeps (darkDone == 1 in DisplayHooks.cpp), lower the display/system CX rail and the 5 high-floor BCMs
 * (MC0, SH0, MM0, MM1, ACV) that the bootloader/display left active, and restore their exact saved values BEFORE undarken().
 */
void
zijin_rpmh_dark(bool dark, uint32_t cx_level)
{
	static const char *const names[6] = { "cx.lvl", "MC0", "SH0", "MM0", "MM1", "ACV" };
	static struct request saved[6];
	static unsigned saved_count;
	static bool lowered;

	if (dark) {
		if (lowered) {
			return;
		}
		unsigned n = 0;
		struct request low[6];
		for (unsigned i = 0; i < 6; i++) {
			uint32_t addr = hakios_cmd_db_address(commands(), CMD_DB_BYTES, names[i]);
			if (addr == 0) {
				continue;
			}
			struct request r = { .address = addr, .value = 0 };
			if (!rpmh(&r, 1, true)) {
				continue;
			}
			saved[n] = r;
			if (i > 0) {
				saved[n].value |= 0x40000000u; /* BCM_TCS_CMD_COMMIT_MASK: required so RPMh commits restored BCMs */
			}
			low[n].address = addr;
			low[n].value = (i == 0) ? (r.value > cx_level ? cx_level : r.value) : 0x60000000u;
			n++;
		}
		if (n > 0 && rpmh(low, n, false)) {
			saved_count = n;
			lowered = true;
		}
	} else {
		if (!lowered || saved_count == 0) {
			return;
		}
		if (rpmh(saved, saved_count, false)) {
			lowered = false;
		}
	}
}

/* cx, which feeds the core, at nominal at least (424 MHz: dt); never lowered, others ask for the same rail as this processor. */
static bool
rail(void)
{
	struct request cx = { 0 };
	uint16_t levels[16];
	unsigned count = 0;
	uint32_t want = 0, had;

	cx.address = hakios_cmd_db_levels(commands(), CMD_DB_BYTES, "cx.lvl", levels, 16, &count);
	while (want < count && levels[want] < 256) {
		want++;
	}
	if (cx.address == 0 || want == count || !rpmh(&cx, 1, true)) {
		return false;
	}
	had = (cx.value & 0xff) < 16 ? cx.value & 0xff : 0;
	cx.value = MAX(had, want);
	return rpmh(&cx, 1, false);
}

/*
 * The buses the core's traffic goes over (linux: qnm_video0 in "MM5", qns_mem_noc_sf in "MM4", 32 bytes wide): a decoder's 4K at
 * 60 (iris: 2128000 kB/s, peak 3831000), or given back. The buses behind them (SH0, MC0) are others' votes and left alone.
 */
static bool
buses(bool on)
{
	static const char *const names[2] = { "MM4", "MM5" };
	struct request bcm[2];
	uint8_t domain[2] = { 0, 0 };

	for (unsigned i = 0; i < 2; i++) {
		unsigned slave = 0, length = 0;
		const struct cmd_db_entry *entry = hakios_cmd_db_find(commands(), CMD_DB_BYTES, names[i], CMD_DB_BCM, &slave);
		const uint8_t *data = entry == NULL ? NULL : hakios_cmd_db_data(commands(), CMD_DB_BYTES, slave, entry, &length);
		uint64_t unit, width, average, peak;

		if (data == NULL || length < 8) {
			printf("video: RPMh has no bus \"%s\"\n", names[i]);
			return false;
		}
		unit = data[0] | data[1] << 8 | data[2] << 16 | (uint32_t)data[3] << 24;
		width = data[4] | data[5] << 8;
		domain[i] = data[6];
		if (unit == 0) {
			return false;
		}
		average = MIN(2128000ull * width / 32 * 1000 / unit, 0x3fff);
		peak = MIN(3831000ull * width / 32 * 1000 / unit, 0x3fff);
		bcm[i].address = entry->address;
		/* linux, BCM_TCS_CMD: bit 30 commit, bit 29 a vote at all, [27:14] the average, [13:0] the peak */
		bcm[i].value = 1u << 30 | (on ? 1u << 29 | (uint32_t)average << 14 | (uint32_t)peak : 0);
	}
	if (domain[0] == domain[1]) {
		bcm[0].value &= ~(1u << 30);            /* one clock domain: taken over with the last of it */
	}
	return rpmh(bcm, 2, false);
}

/* ---- the clocks and the two power switches (linux: videocc-sc7280.c) ----------------------------------------------- */

#define PLL_MODE                0x00
#define PLL_L                   0x04
#define PLL_CAL_L               0x08
#define PLL_USER                0x0c            /* and 0x10, 0x14 */
#define PLL_CONFIG              0x18            /* and 0x1c, 0x20 */
#define PLL_STATUS              0x30
#define PLL_OPMODE              0x38
#define PLL_ALPHA               0x40
#define PLL_OUTPUT              (1u << 0)
#define PLL_RESET_N             (1u << 2)
#define PLL_UPDATE              (1u << 22)
#define PLL_UPDATE_BYPASS       (1u << 23)
#define PLL_ACK                 (1u << 29)
#define PLL_LOCKED              (1u << 31)
#define PLL_CALIBRATED          (1u << 27)
#define CORE_CMD                0x1000          /* bit 0: take the setting, bit 31: off */
#define CORE_CFG                0x1004
#define MVSC_SWITCH             0x2004          /* the controller's power switch */
#define MVSC_CORE               0x2014
#define MVS0_SWITCH             0x3004          /* the pipe's */
#define MVS0_CORE               0x3010
#define MVSC_AXI                0x8004
#define MVS0_AXI                0x800c
#define VENUS_AHB               0x801c

static bool
clock_on(uint32_t reg, const char *name)
{
	bits(at.clocks + reg, 0, 1);
	/* bit 1: the hardware gates it, off is then no failure (linux, clk_branch_wait()) */
	if (!until(at.clocks + reg, 1u << 31, 0, 1000) && !(rd(at.clocks + reg) & 2)) {
		printf("video: the clock %s stays off (%#x)\n", name, rd(at.clocks + reg));
		return false;
	}
	return true;
}

static bool
power_switch(uint32_t reg, bool on, const char *name)
{
	if (on) {
		/* linux, gdsc_init(): not the hardware's to switch, its waits (rest 2, few 2, clocks off 6), registers kept */
		bits(at.clocks + reg, 1u << 1 | 1u << 2 | 0xfffu << 12, 2u << 20 | 2u << 16 | 6u << 12);
	}
	bits(at.clocks + reg, on ? 1 : 0, on ? 0 : 1);
	if (!until(at.clocks + reg, 1u << 31, on ? 1u << 31 : 0, 2000)) {
		printf("video: the power switch %s does not go %s (%#x)\n", name, on ? "on" : "off", rd(at.clocks + reg));
		return false;
	}
	sleep_us(1);
	if (on) {
		bits(at.clocks + reg, 0, 1u << 11);
	}
	return true;
}

static bool
pll_run(void)
{
	wr(at.clocks + PLL_OPMODE, 1);
	if (!until(at.clocks + PLL_MODE, PLL_LOCKED, PLL_LOCKED, 1000)) {
		printf("video: the PLL does not lock (%#x, %#x)\n", rd(at.clocks + PLL_MODE), rd(at.clocks + PLL_STATUS));
		return false;
	}
	bits(at.clocks + PLL_USER, 0, 7);
	bits(at.clocks + PLL_MODE, 0, PLL_OUTPUT);
	return true;
}

static void
pll_stop(void)
{
	bits(at.clocks + PLL_MODE, PLL_OUTPUT, 0);
	bits(at.clocks + PLL_USER, 7, 0);
	wr(at.clocks + PLL_OPMODE, 0);
	bits(at.clocks + PLL_MODE, 0, PLL_RESET_N);
}

static bool
core_source(uint32_t source)
{
	wr(at.clocks + CORE_CFG, source);
	bits(at.clocks + CORE_CMD, 0, 1);
	if (!until(at.clocks + CORE_CMD, 1, 0, 1000)) {
		printf("video: the core's clock does not take its setting (%#x)\n", rd(at.clocks + CORE_CMD));
		return false;
	}
	return true;
}

/* The PLL (a "Lucid" one) at 848 MHz of 19.2, the core's clock half of it: 424 MHz, "nominal" in dt and linux. */
static bool
core_clock(void)
{
	if ((rd(at.clocks + PLL_MODE) & PLL_OUTPUT) && (rd(at.clocks + PLL_OPMODE) & 1)) {
		pll_stop();                             /* (left by whoever was before; nothing of it runs: the switches are off) */
	}
	wr(at.clocks + PLL_L, 0x2c);
	wr(at.clocks + PLL_CAL_L, 0x44);
	wr(at.clocks + PLL_ALPHA, 0x2aab);
	wr(at.clocks + PLL_CONFIG, 0x20485699);
	wr(at.clocks + PLL_CONFIG + 4, 0x00002261);
	wr(at.clocks + PLL_CONFIG + 8, 0x329a299c);
	wr(at.clocks + PLL_USER, 0x00000001);
	wr(at.clocks + PLL_USER + 4, 0x00000805);
	wr(at.clocks + PLL_USER + 8, 0);
	bits(at.clocks + PLL_MODE, 0, PLL_UPDATE_BYPASS);
	bits(at.clocks + PLL_MODE, PLL_OUTPUT, 0);
	wr(at.clocks + PLL_OPMODE, 0);
	bits(at.clocks + PLL_MODE, 0, PLL_RESET_N);
	if (!(rd(at.clocks + PLL_STATUS) & PLL_CALIBRATED)) {
		if (!pll_run()) {
			return false;
		}
		pll_stop();
	}
	if (!pll_run()) {
		return false;
	}
	/* linux, __alpha_pll_trion_set_rate(): the rate latched while it runs, too */
	bits(at.clocks + PLL_MODE, 0, PLL_UPDATE);
	sleep_us(2);
	if (!(rd(at.clocks + PLL_MODE) & PLL_ACK)) {
		printf("video: the PLL does not acknowledge its rate (%#x)\n", rd(at.clocks + PLL_MODE));
	}
	bits(at.clocks + PLL_MODE, PLL_UPDATE, 0);
	if (!until(at.clocks + PLL_MODE, PLL_LOCKED, PLL_LOCKED, 1000)) {
		return false;
	}
	sleep_us(100);
	return core_source(3u << 8 | (2 * 2 - 1));      /* the PLL, by two */
}

/* ---- the core's registers (linux: iris_vpu_common.c, hfi_venus_io.h) ------------------------------------------------ */

#define CTRL_INIT               0xa0048
#define CTRL_STATUS             0xa004c         /* [7:1] an error (2: the queues' region), bit 8 ready to lose power, bit 30 idle */
#define QUEUES_THERE            0xa0050
#define QUEUES_ADDRESS          0xa0054
#define INTERRUPT_CLEAR         0xa001c
#define START_ARGUMENT          0xa0058
#define SFR_ADDRESS             0xa005c
#define REGION_ADDRESS          0xa0064
#define REGION_SIZE             0xa0068
#define DOORBELL_ENABLE         0xa0148
#define DOORBELL                0xa0150
#define RPMH_REQUEST            0xa0168
#define HW_VERSION              0xb0000
#define INTERRUPT_STATUS        0xb000c
#define INTERRUPT_MASK          0xb0010
#define DEBUG_BRIDGE_CONTROL    0xb0054
#define DEBUG_BRIDGE_STATUS     0xb0058
#define CPU_NOC_CONTROL         0xb005c
#define CPU_NOC_STATUS          0xb0060
#define PRESET                  0xb0088         /* dt: qcom,reg-presets */
#define CPU_STATUS              0xc0010         /* bit 0: waits for an interrupt */
#define AXI_CLOCK_HALT          0xc0014
#define AXI_FIFO_RESET          0xc0018

static bool powered;

bool
video_hw_power_on(void)
{
	static bool told;
	uint32_t version;

	if (powered) {
		return true;
	}
	map(&at.gcc, 0x00128000, 0x4000);               /* GCC (0x100000): the video part of it, at 0x28000 */
	map(&at.vpu, VIDEO_REGISTERS, 0x100000);
	at.clocks = at.vpu + 0xf0000;                   /* dt: clock-controller@aaf0000 */
	if (!rail()) {
		printf("video: the cx rail was not raised\n");
		return false;
	}
	if (!buses(true)) {
		printf("video: the buses were not asked for\n");
		return false;
	}
	bits(at.gcc + 0x04, 0, 1);                      /* linux: GCC_VIDEO_AHB_CLK, the clock controller's own registers */
	bits(at.gcc + 0x14, 0, 1);                      /* GCC_VIDEO_XO_CLK */
	bits(at.gcc + 0x0c, 0, 1);                      /* GCC_VIDEO_AXI0_CLK, the core's way to memory */
	/* the ahb clock is gated by the hardware (bit 1) and reads as off while nobody uses it: linux does not wait for it */
	if (!until(at.gcc + 0x14, 1u << 31, 0, 1000)) {
		printf("video: GCC does not give the clock (ahb %#x, xo %#x)\n", rd(at.gcc + 0x04), rd(at.gcc + 0x14));
		return false;
	}
	if (!told) {
		printf("video: found: pll %#x l %#x, core cfg %#x, switches %#x %#x\n", rd(at.clocks + PLL_MODE), rd(at.clocks + PLL_L),
		    rd(at.clocks + CORE_CFG), rd(at.clocks + MVSC_SWITCH), rd(at.clocks + MVS0_SWITCH));
	}
	if (!power_switch(MVSC_SWITCH, true, "mvsc") || !core_clock() || !clock_on(MVSC_AXI, "mvsc axi") ||
	    !clock_on(MVSC_CORE, "mvsc core") || !clock_on(VENUS_AHB, "ahb") || !power_switch(MVS0_SWITCH, true, "mvs0") ||
	    !clock_on(MVS0_CORE, "mvs0 core") || !clock_on(MVS0_AXI, "mvs0 axi")) {
		return false;
	}
	powered = true;
	version = rd(at.vpu + HW_VERSION);
	wr(at.vpu + PRESET, 0);
	bits(at.vpu + INTERRUPT_MASK, 1u << 2 | 1u << 3, 0);    /* the messages', the watchdog's */
	if (!told) {
		told = true;
		printf("video: the core is on: version %u.%u.%u (%#x), status %#x, cpu %#x, interrupt %#x\n", version >> 28 & 7,
		    version >> 16 & 0xfff, version & 0xffff, version, rd(at.vpu + CTRL_STATUS), rd(at.vpu + CPU_STATUS),
		    rd(at.vpu + INTERRUPT_STATUS));
	}
	return true;
}

/* linux: iris_vpu_power_off_controller() */
void
video_hw_power_off(void)
{
	if (!powered) {
		return;
	}
	power_switch(MVS0_SWITCH, false, "mvs0");
	bits(at.clocks + MVS0_AXI, 1, 0);
	bits(at.clocks + MVS0_CORE, 1, 0);
	wr(at.vpu + RPMH_REQUEST, 3);
	wr(at.vpu + CPU_NOC_CONTROL, 1);
	if (until(at.vpu + CPU_NOC_STATUS, 1, 1, 2000)) {
		wr(at.vpu + DEBUG_BRIDGE_CONTROL, 0);
		if (until(at.vpu + DEBUG_BRIDGE_STATUS, ~0u, 0, 2000)) {
			wr(at.vpu + AXI_CLOCK_HALT, 3);
			wr(at.vpu + AXI_FIFO_RESET, 1);
			wr(at.vpu + AXI_FIFO_RESET, 0);
			wr(at.vpu + AXI_CLOCK_HALT, 0);
		}
	}
	powered = false;
	bits(at.clocks + VENUS_AHB, 1, 0);
	bits(at.clocks + MVSC_CORE, 1, 0);
	bits(at.clocks + MVSC_AXI, 1, 0);
	power_switch(MVSC_SWITCH, false, "mvsc");
	core_source(0);                                 /* the crystal: a clock whose source is gone cannot be set again */
	pll_stop();
	buses(false);
}

/* ---- the core's address space (as wifi.c's radio_space, one context of the SMMU) ------------------------------------ */

#define SMMU                    0x15000000u
#define STREAM                  0x2180u         /* dt: iommus of non_secure_cb */
#define STREAM_MASK             0x20u
#define SPACE                   0x25800000u     /* dt: its address pool begins here (below is what TrustZone protects) */
#define SPACE_BYTES             0x40000000u
#define GRANULE                 0x10000u        /* handed out by 64 KiB, a hole after each */
#define GRANULES                (SPACE_BYTES / GRANULE)
#define LAST_TABLES             (SPACE_BYTES >> 21)
#define TABLES                  (3 + LAST_TABLES)       /* the root, two of the second level, the last level's */
#define PAGE_OURS               (3u | 1u << 6 | 2u << 8 | 1u << 10 | 1u << 11)  /* read and write, uncached (MAIR's 0) */
#define SCTLR_ON                (1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | 1u << 8 | 1u << 12)    /* wifi.c: SMMU_SCTLR_ON */

static struct video_space { vm_offset_t tables, context; uint32_t number; bool on; } space, nonpixel;
static uint8_t taken[GRANULES / 8];

static bool
space_forget(struct video_space *domain)
{
	wr(domain->context + SMMU_CB_TLBIASID, domain->number);
	wr(domain->context + SMMU_CB_TLBSYNC, 1);
	return until(domain->context + SMMU_CB_TLBSTATUS, 1, 0, 100000);
}

static bool
space_on_locked(struct video_space *domain, uint32_t stream)
{
	bool used[256] = { false };
	const uint32_t sees = 1u << 31 | STREAM_MASK << 16 | stream;
	uint32_t matches, contexts, page, pages, free_match = ~0u, ours = ~0u, left = ~0u;
	uint64_t root;

	if (rd(at.smmu + SMMU_SCR0) & 1u << 3) {
		return false;                           /* 16 bit streams: other match registers than these */
	}
	matches = MIN(rd(at.smmu + SMMU_IDR0) & 0xff, 256);
	contexts = rd(at.smmu + SMMU_IDR1) & 0xff;
	page = rd(at.smmu + SMMU_IDR1) >> 31 ? 0x10000 : 0x1000;
	pages = 2u << (rd(at.smmu + SMMU_IDR1) >> 28 & 7);
	if (2 * pages * page != 0x100000) {
		return false;
	}
	for (uint32_t n = 0; n < matches; n++) {
		uint32_t smr = rd(at.smmu + SMMU_SMR(n)), s2cr = rd(at.smmu + SMMU_S2CR(n));

		if (!(smr >> 31)) {
			free_match = free_match == ~0u ? n : free_match;
		} else if (smr == sees) {
			ours = n;                       /* left by a kernel before this one: taken over with its context */
			left = s2cr >> 16 & 3 ? ~0u : s2cr & 0xff;
			wr(at.smmu + SMMU_S2CR(n), 2u << 16);
		} else {
			used[s2cr & 0xff] = true;
			if (((smr ^ stream) & ~(smr >> 16 | STREAM_MASK) & 0x7fff) == 0) {
				printf("video: the SMMU's match register %u (%#x) is somebody's for the core's stream\n", n, smr);
				return false;
			}
		}
	}
	ours = ours == ~0u ? free_match : ours;
	for (domain->number = 0; domain->number < contexts; domain->number++) {
		domain->context = at.smmu + (pages + domain->number) * page;
		/* (one that is on without a stream is somebody's all the same) */
		if (!used[domain->number] && (domain->number == left || !(rd(domain->context + SMMU_CB_SCTLR) & 1))) {
			break;
		}
	}
	if (ours == ~0u || domain->number >= contexts) {
		printf("video: the SMMU has no match register or context left\n");
		return false;
	}
	root = kvtophys(domain->tables) | (uint64_t)domain->number << 48;
	wr(domain->context + SMMU_CB_SCTLR, 0);
	wr(at.smmu + page + SMMU_CBA2R(domain->number), SMMU_CBA2R_64_BIT);
	wr(at.smmu + page + SMMU_CBAR(domain->number), SMMU_CBAR_STAGE_1);
	wr(domain->context + SMMU_CB_TCR2, SMMU_TCR2);
	wr(domain->context + SMMU_CB_TCR, SMMU_TCR_39_BITS);
	wr(domain->context + SMMU_CB_TTBR0, (uint32_t)root);
	wr(domain->context + SMMU_CB_TTBR0 + 4, (uint32_t)(root >> 32));
	wr(domain->context + SMMU_CB_TTBR1, 0);
	wr(domain->context + SMMU_CB_TTBR1 + 4, 0);
	wr(domain->context + SMMU_CB_MAIR0, SMMU_MAIR0);
	wr(domain->context + SMMU_CB_MAIR1, 0);
	wr(domain->context + SMMU_CB_FSR, SMMU_FSR_ALL);
	if (!space_forget(domain)) {
		printf("video: the SMMU does not finish forgetting\n");
		return false;
	}
	wr(domain->context + SMMU_CB_SCTLR, SCTLR_ON);
	wr(at.smmu + SMMU_S2CR(ours), domain->number);
	wr(at.smmu + SMMU_SMR(ours), sees);
	if (rd(at.smmu + SMMU_SMR(ours)) != sees || (rd(at.smmu + SMMU_S2CR(ours)) & 0x300ff) != domain->number ||
	    !(rd(domain->context + SMMU_CB_SCTLR) & 1) || rd(domain->context + SMMU_CB_TTBR0) != (uint32_t)root) {
		printf("video: stream %#x rejected: smr[%u]=%#x s2cr=%#x ctx %u ttbr=%#x\n", stream, ours,
		    rd(at.smmu + SMMU_SMR(ours)), rd(at.smmu + SMMU_S2CR(ours)), domain->number, rd(domain->context + SMMU_CB_TTBR0));
		return false;
	}
	printf("video: stream %#x goes through context %u of the SMMU (match register %u)\n", stream, domain->number, ours);
	return true;
}

uint32_t
video_hw_address_take(uint64_t bytes)
{
	uint32_t need = (uint32_t)((bytes + GRANULE - 1) / GRANULE) + 1, run = 0;       /* (the hole) */

	if (bytes == 0 || bytes >= SPACE_BYTES) {
		return 0;
	}
	for (uint32_t g = 0; g < GRANULES; g++) {
		run = taken[g / 8] & 1u << g % 8 ? 0 : run + 1;
		if (run == need) {
			for (uint32_t i = g + 1 - need; i <= g; i++) {
				taken[i / 8] |= 1u << i % 8;
			}
			return SPACE + (g + 1 - need) * GRANULE;
		}
	}
	return 0;
}

static uint64_t *
last_level(uint32_t address)
{
	return (uint64_t *)(space.tables + 3 * 4096) + ((address - SPACE) >> 12);
}

void
video_hw_enter(uint32_t address, uint64_t physical, uint64_t bytes)
{
	uint64_t *entry = last_level(address);
	uint32_t count = (uint32_t)(bytes >> 12);

	for (uint32_t i = 0; i < count; i++) {
		entry[i] = (physical + 4096ull * i) | PAGE_OURS;
	}
	hakios_cache_flush((uintptr_t)entry, (uintptr_t)(entry + count));
}

void
video_hw_address_give(uint32_t address, uint64_t bytes)
{
	uint32_t first = (address - SPACE) / GRANULE, need = (uint32_t)((bytes + GRANULE - 1) / GRANULE) + 1;
	uint64_t *entry = last_level(address), length = (uint64_t)(need - 1) * GRANULE;

	bzero(entry, (length >> 12) * 8);
	hakios_cache_flush((uintptr_t)entry, (uintptr_t)(entry + (length >> 12)));
	if (!space_forget(&space)) {
		printf("video: the SMMU does not finish forgetting %#x: that address is not used again\n", address);
		return;
	}
	for (uint32_t i = first; i < first + need; i++) {
		taken[i / 8] &= ~(1u << i % 8);
	}
}

/* ---- the queues (linux: iris_hfi_queue.[ch]) ------------------------------------------------------------------------ */

#define QUEUE_BYTES             (1024u * 64 * 16)
#define SFR_BYTES               4096u           /* where the firmware says why it died */
#define QUEUES_BYTES            (4096u + VideoQueues * QUEUE_BYTES)
#define REGION_BYTES            0x400000u       /* both, by whole megabytes: the core's uncached region, nothing else in it */

struct queue {
	uint32_t status, start;
	uint16_t type, header_type;
	uint32_t size, packet_size, dropped, rx_mark, tx_mark, rx_wanted, tx_wanted, rx_status, tx_status, read, write;
};
static volatile struct {
	uint32_t version, size, first, queue_size, queues, active;
	uint64_t us;
	char name[256];
	struct queue queue[VideoQueues];
} *table;                               /* uncached, as all of the queues' memory */
static uint32_t table_address;

static bool
queues(void)
{
	const uint32_t bytes = (QUEUES_BYTES + SFR_BYTES + PAGE_MASK) & ~(uint32_t)PAGE_MASK;
	vm_offset_t cached = 0;
	uint64_t physical;

	if (kmem_alloc_contig(kernel_map, &cached, bytes, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		return false;
	}
	physical = kvtophys(cached);
	hakios_cache_flush(cached, cached + bytes);
	table = (void *)ml_io_map_unmappable(physical, bytes, VM_WIMG_WCOMB);
	table_address = video_hw_address_take(REGION_BYTES);    /* the first one taken: on a megabyte, as the core wants it */
	if (table == NULL || table_address == 0 || (table_address & 0xfffff)) {
		return false;
	}
	video_hw_enter(table_address, physical, bytes);
	table->size = sizeof(*table);
	table->first = sizeof(*table) - sizeof(table->queue);
	table->queue_size = sizeof(struct queue);
	table->queues = table->active = VideoQueues;
	for (uint32_t q = 0; q < VideoQueues; q++) {
		volatile struct queue *queue = &table->queue[q];

		queue->start = table_address + 4096 + q * QUEUE_BYTES;
		queue->type = (uint16_t)q;
		queue->header_type = 0x0101;
		queue->size = QUEUE_BYTES / 4;
		queue->rx_mark = queue->tx_mark = 1;
		queue->rx_wanted = q != VideoDebugQueue;        /* (no interrupt for what is only printed) */
		queue->status = 1;
	}
	*(volatile uint32_t *)((uintptr_t)table + QUEUES_BYTES) = SFR_BYTES;
	hakios_barrier();
	return true;
}

static volatile uint32_t *
queue_words(unsigned q)
{
	return (volatile uint32_t *)((uintptr_t)table + 4096 + q * QUEUE_BYTES);
}

int
video_hw_send(const void *packet, uint32_t bytes)
{
	volatile struct queue *queue = &table->queue[VideoCommandQueue];
	volatile uint32_t *to = queue_words(VideoCommandQueue);
	const uint32_t *from = packet, words = bytes / 4, size = QUEUE_BYTES / 4;
	uint32_t write = queue->write, read = queue->read;

	if (!powered || write >= size || read >= size || (write < read ? read - write : size - (write - read)) <= words) {
		return -1;
	}
	queue->tx_wanted = 0;
	for (uint32_t i = 0; i < words; i++) {
		to[(write + i) % size] = from[i];
	}
	hakios_barrier();
	queue->write = (write + words) % size;
	hakios_barrier();
	wr(at.vpu + DOORBELL, 1);
	return 0;
}

uint32_t
video_hw_receive(unsigned q, void *packet)
{
	volatile struct queue *queue = &table->queue[q];
	volatile uint32_t *from = queue_words(q);
	const uint32_t size = QUEUE_BYTES / 4;
	uint32_t write = queue->write, read = queue->read, *to = packet, words;

	if (write == read || write >= size || read >= size) {
		queue->rx_wanted = q == VideoMessageQueue;
		hakios_barrier();
		return 0;
	}
	hakios_barrier();
	words = from[read] / 4;
	if (words == 0 || words > VideoPacketBytes / 4) {
		printf("video: queue %u holds a packet of %#x bytes: emptied\n", q, from[read]);
		queue->read = write;
		hakios_barrier();
		return 0;
	}
	for (uint32_t i = 0; i < words; i++) {
		to[i] = from[(read + i) % size];
	}
	queue->rx_wanted = q == VideoMessageQueue;
	queue->read = (read + words) % size;
	hakios_barrier();
	return words * 4;
}

bool
video_hw_space(void)
{
	bool on;

	map(&at.smmu, SMMU, 0x100000);
	if (space.tables == 0) {
		uint64_t *root;

		if (kmem_alloc(kernel_map, &space.tables, round_page(4096 * TABLES), KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return false;
		}
		root = (uint64_t *)space.tables;
		for (uint32_t i = 0; i < 2; i++) {
			root[i] = kvtophys(space.tables + 4096 * (1 + i)) | 3;
		}
		for (uint32_t i = 0; i < LAST_TABLES; i++) {
			uint32_t address = SPACE + (i << 21);
			uint64_t *second = (uint64_t *)(space.tables + 4096 * (1 + (address >> 30)));

			second[address >> 21 & 0x1ff] = kvtophys(space.tables + 4096 * (3 + i)) | 3;
		}
		hakios_cache_flush(space.tables, space.tables + 4096 * TABLES);
	}
	lck_mtx_lock(&hakios_smmu_lock);
	on = space_on_locked(&space, STREAM);
	lck_mtx_unlock(&hakios_smmu_lock);
	return on && queues();
}

void
video_hw_faults(const char *when)
{
	volatile const char *words = (volatile const char *)((uintptr_t)table + QUEUES_BYTES + 4);
	char said[200];
	uint32_t n = 0, status = rd(space.context + SMMU_CB_FSR);
	uint32_t gfsr = at.smmu ? rd(at.smmu + SMMU_SGFSR) : 0;
	uint32_t gfsynr0 = at.smmu ? rd(at.smmu + 0x050) : 0;
	uint32_t gfsynr1 = at.smmu ? rd(at.smmu + SMMU_SGFSYNR1) : 0;
	uint64_t gfar = at.smmu ? ((uint64_t)rd(at.smmu + 0x044) << 32 | rd(at.smmu + 0x040)) : 0;

	while (n < sizeof(said) - 1 && words[n] != 0) {
		said[n] = words[n] >= ' ' && words[n] <= '~' ? words[n] : ' ';
		n++;
	}
	said[n] = 0;
	printf("video: %s: the SMMU: %#x at %#x%s (%#x), global %#x far %#llx synr %#x/%#x; the core: %s %#x, cpu %#x; the firmware: \"%s\"\n",
	    when, status, rd(space.context + SMMU_CB_FAR), status & SMMU_FSR_ALL ? " REFUSED" : "",
	    rd(space.context + SMMU_CB_FSYNR0), gfsr, gfar, gfsynr0, gfsynr1,
	    powered ? "status" : "off", powered ? rd(at.vpu + CTRL_STATUS) : 0, powered ? rd(at.vpu + CPU_STATUS) : 0, said);
	if (status & SMMU_FSR_ALL) {
		wr(space.context + SMMU_CB_FSR, status);
	}
}

void
video_hw_smmu_dump(void)
{
	if (!at.smmu) {
		printf("video: smmu not mapped\n");
		return;
	}
	uint32_t matches = MIN(rd(at.smmu + SMMU_IDR0) & 0xff, 256);
	printf("video: smmu ctx %u fsr %#x far %#x fsynr0 %#x | gfsr %#x gfar %#llx gfsynr0 %#x gfsynr1 %#x\n",
	    space.number, rd(space.context + SMMU_CB_FSR), rd(space.context + SMMU_CB_FAR),
	    rd(space.context + SMMU_CB_FSYNR0), rd(at.smmu + SMMU_SGFSR),
	    (uint64_t)rd(at.smmu + 0x044) << 32 | rd(at.smmu + 0x040),
	    rd(at.smmu + 0x050), rd(at.smmu + SMMU_SGFSYNR1));
	for (uint32_t n = 0; n < matches; n++) {
		uint32_t smr = rd(at.smmu + SMMU_SMR(n));
		if (smr >> 31) {
			printf("video: smr[%u]=%#x (sid %#x mask %#x) s2cr=%#x\n",
			    n, smr, smr & 0x7fff, smr >> 16 & 0x7fff, rd(at.smmu + SMMU_S2CR(n)));
		}
	}
}

bool
video_hw_add_stream(uint32_t sid, uint32_t mask)
{
	if (!at.smmu || !space.context) {
		printf("video: add_stream: smmu not ready\n");
		return false;
	}
	lck_mtx_lock(&hakios_smmu_lock);
	const uint32_t sees = 1u << 31 | (mask & 0x7fff) << 16 | (sid & 0x7fff);
	uint32_t matches = MIN(rd(at.smmu + SMMU_IDR0) & 0xff, 256);
	uint32_t slot = ~0u;
	bool ok = false;

	for (uint32_t n = 0; n < matches; n++) {
		uint32_t smr = rd(at.smmu + SMMU_SMR(n));
		if (!(smr >> 31)) {
			if (slot == ~0u) {
				slot = n;
			}
		} else if (smr == sees && (rd(at.smmu + SMMU_S2CR(n)) & 0x300ff) == space.number) {
			printf("video: stream %#x mask %#x already in smr[%u] -> ctx %u\n", sid, mask, n, space.number);
			ok = true;
			break;
		} else if (((smr ^ sid) & ~(smr >> 16 | mask) & 0x7fff) == 0) {
			printf("video: stream %#x mask %#x conflicts with smr[%u]=%#x s2cr=%#x\n",
			    sid, mask, n, smr, rd(at.smmu + SMMU_S2CR(n)));
			slot = ~0u;
			break;
		}
	}
	if (!ok && slot != ~0u) {
		wr(at.smmu + SMMU_S2CR(slot), space.number);
		wr(at.smmu + SMMU_SMR(slot), sees);
		uint32_t rsmr = rd(at.smmu + SMMU_SMR(slot));
		uint32_t rs2cr = rd(at.smmu + SMMU_S2CR(slot));
		ok = (rsmr == sees && (rs2cr & 0x300ff) == space.number);
		printf("video: add_stream %#x/%#x smr[%u]: wrote %#x/%#x read %#x/%#x (%s)\n",
		    sid, mask, slot, sees, space.number, rsmr, rs2cr, ok ? "OK" : "REJECTED");
	}
	lck_mtx_unlock(&hakios_smmu_lock);
	return ok;
}

/* ---- the firmware (linux: iris_firmware.c, mdt_loader.c; the calls as adsp.c makes them) ----------------------------- */

#define PAS_VIDEO               9               /* dt: qcom,pas-id */
#define SCM_SET_REMOTE_STATE    SCM_CALL(1, 0xa)
#define SCM_PROTECT_VIDEO       SCM_CALL(0xc, 8)
#define SEGMENTS                32

static uint8_t *
file(const char *suffix, uint64_t *size)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t vnode = NULLVP;
	uint8_t *data = NULL;
	off_t length = 0;
	char path[96];
	int left = 0;

	snprintf(path, sizeof(path), VIDEO_FILES "%s", suffix);
	if (vnode_open(path, FREAD, 0, 0, &vnode, context) != 0) {
		printf("video: %s is not there\n", path);
		return NULL;
	}
	if (vnode_size(vnode, &length, context) == 0 && length > 0 && length <= VIDEO_MEMORY_SIZE) {
		data = kalloc_data((vm_size_t)length, Z_WAITOK);
		if (data != NULL && (vn_rdwr(UIO_READ, vnode, (caddr_t)data, (int)length, 0, UIO_SYSSPACE, IO_NOAUTH,
		    vfs_context_ucred(context), &left, vfs_context_proc(context)) != 0 || left != 0)) {
			kfree_data(data, (vm_size_t)length);
			data = NULL;
		}
	}
	vnode_close(vnode, FREAD, context);
	*size = (uint64_t)length;
	return data;
}

/* A call to TrustZone with four numbers (scm.h's have three at most). */
static int
scm_four(uint64_t function, uint64_t kinds, uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t *answer)
{
	uint64_t session = 0;
	int status = SCM_GAVE_UP;
	bool locked = zijin_scm_lock();

	for (uint32_t i = 0; i < SCM_RESUMES_MOST; i++) {
		register uint64_t x0 __asm__("x0") = i == 0 ? function : SCM_INTERRUPTED;
		register uint64_t x1 __asm__("x1") = kinds;
		register uint64_t x2 __asm__("x2") = a;
		register uint64_t x3 __asm__("x3") = b;
		register uint64_t x4 __asm__("x4") = c;
		register uint64_t x5 __asm__("x5") = d;
		register uint64_t x6 __asm__("x6") = session;
		register uint64_t x7 __asm__("x7") = 0;

		__asm__ volatile ("smc #0" : "+r" (x0), "+r" (x1), "+r" (x2), "+r" (x3), "+r" (x4), "+r" (x5), "+r" (x6),
		    "+r" (x7) : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
		session = x6;
		if (x0 != SCM_INTERRUPTED) {
			*answer = x1;
			status = (int32_t)x0;
			break;
		}
	}
	zijin_scm_unlock(locked);
	return status;
}

/* On zijin even a non-secure encoder needs its PERSIST buffer in CP_NON_PIXEL.
 * The table stays readable by the video domain. Only that domain owns the data
 * until SESSION_END. See Linux arm_smmu_assign_table and qcom_scm_assign_mem. */
enum { HostVM = 3, NonPixelVM = 11, PersistIOVA = 0x257c0000, PersistSlot = 0x40000 };
static vm_offset_t persist_page;
static uint32_t persist_size;

static bool
video_assign(vm_offset_t memory, uint32_t size, bool table_page, bool reclaim)
{
	struct permission { uint32_t vm, perm; uint64_t context; uint32_t bytes, pad; };
	struct request {
		uint64_t base, size;
		uint32_t source __attribute__((aligned(64)));
		struct permission dest[2] __attribute__((aligned(64)));
		uint64_t extra[4] __attribute__((aligned(64)));
	};
	vm_offset_t page = 0;
	if (kmem_alloc_contig(kernel_map, &page, PAGE_SIZE, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
	struct request *req = (struct request *)page;
	req->base = kvtophys(memory);
	req->size = size;
	req->source = reclaim ? NonPixelVM : HostVM;
	req->dest[0].vm = table_page || reclaim ? HostVM : NonPixelVM;
	req->dest[0].perm = reclaim ? 7 : 6;
	req->dest[1].vm = NonPixelVM;
	req->dest[1].perm = 4;
	req->extra[0] = sizeof(req->source);
	req->extra[1] = kvtophys((vm_offset_t)req->dest);
	req->extra[2] = sizeof(struct permission) * (table_page ? 2 : 1);
	if (!reclaim) hakios_cache_flush(memory, memory + size);
	hakios_cache_flush(page, page + sizeof(*req));
	uint64_t answer = ~0ull;
	int status = scm_four(SCM_64 | SCM_SIP | SCM_CALL(0xc, 0x16), 0x1117, kvtophys(page), 16,
	    kvtophys((vm_offset_t)&req->source), kvtophys((vm_offset_t)req->extra), &answer);
	kmem_free(kernel_map, page, PAGE_SIZE);
	printf("video: nonpixel %s %u status %d answer %#llx\n", table_page ? "table" : reclaim ? "release" : "assign",
	    size, status, answer);
	return !status && !answer;
}

static bool
nonpixel_on(void)
{
	if (nonpixel.tables) return nonpixel.on;
	vm_offset_t page = 0;
	if (kmem_alloc_contig(kernel_map, &page, 16384, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return false;
	uint64_t *root = (uint64_t *)page, *second = (uint64_t *)(page + 4096);
	root[0] = kvtophys(page + 4096) | 3;
	second[PersistIOVA >> 21] = kvtophys(page + 8192) | 3;
	if (!video_assign(page, 16384, true, false)) {
		kmem_free(kernel_map, page, 16384);
		return false;
	}
	nonpixel.tables = page;
	lck_mtx_lock(&hakios_smmu_lock);
	nonpixel.on = space_on_locked(&nonpixel, 0x2184);
	lck_mtx_unlock(&hakios_smmu_lock);
	return nonpixel.on;
}

static uint64_t *
persist_entries(void)
{
	return (uint64_t *)(nonpixel.tables + 8192) + ((PersistIOVA >> 12) & 511);
}

void
video_persist_free(void *handle)
{
	if (!handle || (vm_offset_t)handle != persist_page) return;
	uint64_t *entry = persist_entries();
	bzero(entry, persist_size >> 9);
	hakios_cache_flush((uintptr_t)entry, (uintptr_t)entry + (persist_size >> 9));
	if (!space_forget(&nonpixel) || !video_assign(persist_page, persist_size, false, true)) {
		printf("video: nonpixel memory retained after failed release\n");
		return;
	}
	kmem_free(kernel_map, persist_page, persist_size);
	persist_page = 0;
}

void *
video_persist_alloc(uint32_t bytes, uint32_t *address)
{
	if (persist_page || !bytes || bytes > PersistSlot || !nonpixel_on()) return NULL;
	persist_size = (uint32_t)round_page(bytes);
	vm_offset_t page = 0;
	if (kmem_alloc_contig(kernel_map, &page, persist_size, 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) return NULL;
	uint64_t physical = kvtophys(page);
	if (!video_assign(page, persist_size, false, false)) {
		kmem_free(kernel_map, page, persist_size);
		return NULL;
	}
	persist_page = page;
	uint64_t *entry = persist_entries();
	for (uint32_t i = 0; i < persist_size / 4096; i++) entry[i] = (physical + 4096ull * i) | PAGE_OURS;
	hakios_cache_flush((uintptr_t)entry, (uintptr_t)entry + (persist_size >> 9));
	if (!space_forget(&nonpixel)) {
		video_persist_free((void *)page);
		return NULL;
	}
	*address = PersistIOVA;
	return (void *)page;
}

static bool
trustzone(const char *what, uint64_t call, uint64_t kinds, uint64_t a, uint64_t b, uint64_t c)
{
	uint64_t answer = ~0ull;
	int status = hakios_scm_call(SCM_64 | SCM_SIP | call, kinds, a, b, c, &answer);

	if (status != 0 || answer != 0) {
		printf("video: TrustZone refuses %s: %d, %#llx\n", what, status, answer);
		return false;
	}
	return true;
}

bool
video_hw_load(void)
{
	static struct { uint8_t *data; struct elf_segment segment; } parts[SEGMENTS];   /* (big for a stack; once) */
	uint64_t size = 0, header_size = 0, answer = ~0ull;
	uint32_t lowest = ~0u, highest = 0, hashes = 0, count;
	uint8_t *header = file(".mdt", &header_size);
	vm_offset_t page = 0, memory = 0;
	bool loaded = false;
	int status;

	count = mdt_segment_count(header, header_size, SEGMENTS, 16384);
	if (count == 0 || !mdt_header_whole(header, count, header_size, &hashes)) {
		printf("video: vpu20_1v.mdt is not a firmware's header\n");
		goto out;
	}
	for (uint32_t i = 0; i < count; i++) {
		struct elf_segment *segment = &parts[i].segment;
		char suffix[8];

		mdt_segment(header, i, segment);
		if (!mdt_loaded(segment)) {
			segment->memory_size = 0;
			continue;
		}
		if (segment->file_size > segment->memory_size || (segment->paddr | segment->memory_size) & 3 ||
		    segment->paddr + segment->memory_size < segment->paddr) {
			goto out;
		}
		lowest = MIN(lowest, segment->paddr);
		highest = MAX(highest, segment->paddr + segment->memory_size);
		if (segment->file_size != 0) {
			snprintf(suffix, sizeof(suffix), ".b%02u", i);
			parts[i].data = file(suffix, &size);
			if (parts[i].data == NULL || size != segment->file_size) {
				goto out;
			}
		}
	}
	if (highest <= lowest || highest - lowest > VIDEO_MEMORY_SIZE) {
		printf("video: the firmware (%#x to %#x) does not fit its memory\n", lowest, highest);
		goto out;
	}
	if (kmem_alloc_contig(kernel_map, &page, round_page(16384), 0, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) !=
	    KERN_SUCCESS) {
		goto out;
	}
	memcpy((void *)page, header, header_size);
	hakios_cache_flush(page, page + 16384);
	if (!trustzone("the firmware's signature", SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER, PAS_VIDEO, kvtophys(page), 0) ||
	    !trustzone("the firmware's place", SCM_PAS_MEM_SETUP, SCM_THREE_VALUES, PAS_VIDEO, VIDEO_MEMORY,
	    round_page(highest - lowest))) {
		goto out;
	}
	/* The image is relocatable: linked at `lowest', put at the start of the memory reserved for it. */
	memory = ml_io_map_unmappable(VIDEO_MEMORY, VIDEO_MEMORY_SIZE, VM_WIMG_WCOMB);
	for (uint32_t i = 0; i < count; i++) {
		volatile uint32_t *to = (volatile uint32_t *)(memory + parts[i].segment.paddr - lowest);

		for (uint32_t w = 0; w < parts[i].segment.memory_size / 4; w++) {
			uint32_t word = 0;

			if (w * 4 < parts[i].segment.file_size) {
				memcpy(&word, parts[i].data + w * 4, MIN(4, parts[i].segment.file_size - w * 4));
			}
			to[w] = word;
		}
	}
	hakios_barrier();
	ml_io_unmap(memory, VIDEO_MEMORY_SIZE);         /* before it is TrustZone's: a stray read of it is then a panic */
	if (!trustzone("to start the firmware", SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE, PAS_VIDEO, 0, 0)) {
		goto out;
	}
	/* linux: tz_cp_config of sm8250 and sc7280: what of the core's addresses is for protected pictures (all below ours) */
	status = scm_four(SCM_64 | SCM_SIP | SCM_PROTECT_VIDEO, 4, 0, SPACE, 0x1000000, 0x24800000, &answer);
	if (status != 0 || answer != 0) {
		printf("video: TrustZone does not set the protected addresses: %d, %#llx\n", status, answer);
		(void)trustzone("to stop the firmware", SCM_PAS_SHUTDOWN, SCM_ONE_VALUE, PAS_VIDEO, 0, 0);
		goto out;
	}
	printf("video: the firmware is in place: %#x bytes at %#x\n", highest - lowest, VIDEO_MEMORY);
	loaded = true;
out:
	if (page != 0) {
		kmem_free(kernel_map, page, round_page(16384));
	}
	for (uint32_t i = 0; i < SEGMENTS; i++) {
		if (parts[i].data != NULL) {
			kfree_data(parts[i].data, parts[i].segment.file_size);
			parts[i].data = NULL;
		}
	}
	if (header != NULL) {
		kfree_data(header, header_size);
	}
	return loaded;
}

/* linux: iris_vpu_boot_firmware() */
bool
video_hw_boot(void)
{
	uint32_t status = 0;

	wr(at.vpu + REGION_ADDRESS, table_address);
	wr(at.vpu + REGION_SIZE, REGION_BYTES);
	wr(at.vpu + QUEUES_ADDRESS, table_address);
	wr(at.vpu + QUEUES_THERE, 1);
	wr(at.vpu + SFR_ADDRESS, table_address + QUEUES_BYTES);
	wr(at.vpu + CTRL_INIT, 1);
	wr(at.vpu + START_ARGUMENT, 1);
	for (uint32_t i = 0; i < 2000 && status == 0; i++) {
		status = rd(at.vpu + CTRL_STATUS);
		sleep_us(100);
	}
	if (status == 0 || (status & 0xfe) == 4) {
		video_hw_faults(status == 0 ? "the firmware does not start" : "the firmware refuses the queues' region");
		return false;
	}
	wr(at.vpu + DOORBELL_ENABLE, 1);
	wr(at.vpu + RPMH_REQUEST, 0);
	return true;
}

/* linux: iris_vpu_prepare_pc(), iris_hfi_pm_suspend(). HFI_CMD_SYS_PC_PREP: asks the firmware to be ready to lose its power. */
bool
video_hw_suspend(void)
{
	static const uint32_t prepare[2] = { 8, 0x10002 };

	if (!(rd(at.vpu + CTRL_STATUS) & 1u << 8)) {
		if (!(rd(at.vpu + CPU_STATUS) & 1) || !(rd(at.vpu + CTRL_STATUS) & 1u << 30) || video_hw_send(prepare, 8) != 0 ||
		    !until(at.vpu + CTRL_STATUS, 1u << 8, 1u << 8, 150000) || !until(at.vpu + CPU_STATUS, 1, 1, 2500)) {
			return false;
		}
	}
	if (!trustzone("the core's sleep", SCM_SET_REMOTE_STATE, 2, 0, 0, 0)) {
		return false;
	}
	video_hw_power_off();
	return true;
}

bool
video_hw_resume(void)
{
	return video_hw_power_on() && trustzone("the core's return", SCM_SET_REMOTE_STATE, 2, 1, 0, 0) && video_hw_boot();
}

/* ---- the interrupt --------------------------------------------------------------------------------------------------- */

static void (*interrupt_arrived)(void);
static volatile uint32_t interrupt_status;

/* A line held down by its level: closed here, opened again by the thread that has dealt with it. */
static void
interrupt(__unused void *context)
{
	__c11_atomic_fetch_or((_Atomic uint32_t *)(uintptr_t)&interrupt_status, rd(at.vpu + INTERRUPT_STATUS), __ATOMIC_RELAXED);
	wr(at.vpu + INTERRUPT_CLEAR, 1);
	(void)armcpu_spi_mask(VIDEO_INTERRUPT, true);
	interrupt_arrived();
}

bool
video_hw_interrupt(void (*arrived)(void))
{
	int error;

	interrupt_arrived = arrived;
	error = armcpu_spi_attach(VIDEO_INTERRUPT, false, interrupt, NULL, NULL, NULL);
	if (error != 0) {
		printf("video: interrupt %u is not registered: %x\n", VIDEO_INTERRUPT, error);
		return false;
	}
	(void)armcpu_spi_mask(VIDEO_INTERRUPT, true);   /* (attached, it is open) */
	return true;
}

void
video_hw_interrupt_open(bool open)
{
	(void)armcpu_spi_mask(VIDEO_INTERRUPT, !open);
}

uint32_t
video_hw_interrupt_status(void)
{
	return __c11_atomic_exchange((_Atomic uint32_t *)(uintptr_t)&interrupt_status, 0, __ATOMIC_RELAXED);
}

/* ---- the start: boot-arg zijin-video=N ------------------------------------------------------------------------------- */

static void
start_thread(void *stage, __unused wait_result_t result)
{
	extern volatile int native_gpu_addon_stage;     /* 5: the addon's files are on the Data volume; negative: they are not */

	for (int i = 0; native_gpu_addon_stage >= 0 && native_gpu_addon_stage != 5 && i < 3000; i++) {
		sleep_ms(100);
	}
	video_start((int)(uintptr_t)stage);
	thread_terminate(current_thread());
}

__startup_func
static void
start_boot(__unused const void *argument)
{
	uint32_t stage = 0;
	thread_t thread;

	PE_parse_boot_argn("zijin-video", &stage, sizeof(stage));
	if (stage != 0 && kernel_thread_start(start_thread, (void *)(uintptr_t)stage, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "zijin video");
		thread_deallocate(thread);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_boot, 0);
