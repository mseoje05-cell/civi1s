// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * CPU 0 deep idle power-down + cluster/CX/LLCC sleep + APSS RSC SLEEP/WAKE TCS
 * on SM7325 using QTimer Frame 0 (0x17c21000) CNTV (SPI 6 = INTID 38) as broadcast timer.
 *
 * USB debug command `c0sleep`:
 *   c0sleep                         status + counters + TCS state + AOP aosd/cxsd/ddr
 *   c0sleep test                    test CNTV (SPI 38) and CNTP (SPI 40) with 10 ms CVAL
 *   c0sleep chan v|p                select CNTV (default) or CNTP channel
 *   c0sleep park 0|1                manually park/unpark SPIs to CPU 0
 *   c0sleep 0                       disable CPU 0 PSCI power-down
 *   c0sleep mode 0|1                PSCI_SET_SUSPEND_MODE (0=PC, 1=OSI)
 *   c0sleep fb 0|1                  toggle 0x40000004 core-only fallback on PSCI_RET_DENIED
 *   c0sleep tcs 0|1|2|3             program APSS RSC SLEEP TCS 2 & WAKE TCS 5:
 *                                     0 = clear/disable SLEEP & WAKE TCS
 *                                     1 = 7 BCMs only (MC0/SH0/SN0/MM0/MM1/CN0/ACV -> 0)
 *                                     2 = 7 BCMs + gfx=0, cx=1(MIN_SVS), mx=1(MIN_SVS)
 *                                     3 = 7 BCMs + gfx=0, cx=0, mx=0, xo=0
 *   c0sleep reset                   clear counters and disarmed flag
 *   c0sleep HEX [all_idle] [min_us] enable CPU 0 PSCI power_state (e.g. 4100b344)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define QTIMER_FRAME0_PA         0x17c21000ULL
#define QTIMER_SIZE              0x1000ULL
#define QTIMER_CNTPCT            0x00u
#define QTIMER_CNTVCT            0x08u
#define QTIMER_CNTP_CVAL         0x20u
#define QTIMER_CNTP_CTL          0x2cu
#define QTIMER_CNTV_CVAL         0x30u
#define QTIMER_CNTV_CTL          0x3cu
#define QTIMER_SPI_CNTV          (6u + 32u)     /* SPI 6 = INTID 38, level-high */
#define QTIMER_SPI_CNTP          (8u + 32u)     /* SPI 8 = INTID 40, level-high */

#define GICD_PA                  0x17a00000ULL
#define GICD_SIZE                0x10000ULL
#define AOP_STATS_PA             0x0c3f0000ULL
#define AOP_STATS_SIZE           0x400u

/* APSS RSC drv-2 (zijin.dtb: reg 0x18220000, tcs-offset 0xd00, stride 0x2a0, 16 cmds/TCS)
 * qcom,tcs-config: AMC=0..1, SLEEP=2..4, WAKE=5..7 */
#define RSC_PA                   0x18220000ULL
#define RSC_SIZE                 0x10000u
#define RSC_TCS_BASE(t)          (0xd00u + (t) * 0x2a0u)
#define RSC_IRQ_STATUS           0xd04u
#define RSC_IRQ_CLEAR            0xd08u
#define TCS_OFF_WAIT_CMPL        0x10u
#define TCS_OFF_CONTROL          0x14u
#define TCS_OFF_STATUS           0x18u
#define TCS_OFF_CMD_ENABLE       0x1cu
#define TCS_OFF_CMD(c)           (0x30u + 20u * (c))
#define TCS_ACTIVE_MODE          (1u << 16)
#define TCS_TRIGGER              (1u << 24)
#define MSGID_READ               (8u | (1u << 8))
#define MSGID_WRITE_RESP         (8u | (1u << 8) | (1u << 16))
#define MSGID_WRITE_NORESP       (8u | (1u << 16))
#define SLEEP_TCS_IDX            2u
#define WAKE_TCS_IDX             5u

#define PSCI_FN_CPU_SUSPEND      0xc4000001ULL
#define PSCI_FN_SET_SUSPEND_MODE 0x8400000fULL
#define PSCI_STATE_CORE_OFF      0x40000004u
#define PSCI_RET_DENIED          (-3)

#define TICKS_PER_MS             19200ULL
#define MAX_SLEEP_NS             (30ULL * NSEC_PER_SEC)
#define MIN_TICKS                19200ULL       /* 1 ms */
#define MAX_TICKS                (30ULL * 19200000ULL)

extern vm_offset_t ml_io_map(vm_offset_t physical, vm_size_t size);
extern int armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *context,
    uint32_t *readback, uint64_t *router);
extern int armcpu_spi_park_to_boot(int park);
extern int armcpu_psci_idle_control(int set, int value);
extern void hakios_rpmh_lock(void);
extern void hakios_rpmh_unlock(void);
extern volatile uint32_t armcpu_gic_ready;
extern volatile uint32_t armcpu_smp_running;
extern volatile uint32_t native_legacy_panel_off;
extern bool zijin_spis_parked(void);
extern boolean_t (*zijin_boot_idle_enter_hook)(uint64_t next_deadline, uint64_t entry_pa, uint32_t idle_cpus);
extern void (*zijin_boot_idle_resume_hook)(void);
extern kern_return_t thread_terminate(thread_t);

static LCK_GRP_DECLARE(c0_group, "zijin-c0idle");
static LCK_MTX_DECLARE(c0_lock, &c0_group);

static vm_offset_t qtimer_va;
static vm_offset_t gicd_va;
static vm_offset_t rsc_va;
static vm_offset_t aop_stats_va;
static _Atomic uint32_t qtimer_ready;
static uint32_t rb_v, rb_p;
static uint64_t router_v, router_p;

/* 0 = CNTV (SPI 38, default), 1 = CNTP (SPI 40) */
static _Atomic uint32_t c0_chan = 0;
static _Atomic uint32_t c0_psci_state;
static _Atomic uint32_t c0_osi_mode;
static _Atomic uint32_t c0_tcs_level;
static _Atomic uint32_t c0_require_all_idle = 1;
static _Atomic uint32_t c0_min_us = 8000;
static _Atomic uint32_t c0_fallback_core = 1;
static _Atomic uint32_t c0_disarmed;

static _Atomic uint64_t stat_att;
static _Atomic uint64_t stat_pd;
static _Atomic uint64_t stat_inl;
static _Atomic uint64_t stat_denied;
static _Atomic uint64_t stat_fb;
static _Atomic uint64_t stat_err;
static _Atomic uint64_t stat_qirqs_v;
static _Atomic uint64_t stat_qirqs_p;
static _Atomic uint64_t stat_sk_short;
static _Atomic uint64_t stat_sk_busy;
static _Atomic uint64_t stat_sk_unpark;
static _Atomic int32_t stat_last_err;
static uint32_t consec_err;

static inline uint32_t
mmio_rd(vm_offset_t addr)
{
	uint32_t v = *(volatile uint32_t *)addr;
	__asm__ volatile("dsb ld" ::: "memory");
	return v;
}

static inline void
mmio_wr(vm_offset_t addr, uint32_t v)
{
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)addr = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static inline int64_t
psci_smc(uint64_t fn, uint64_t a, uint64_t b, uint64_t c)
{
	register uint64_t x0 __asm__("x0") = fn;
	register uint64_t x1 __asm__("x1") = a;
	register uint64_t x2 __asm__("x2") = b;
	register uint64_t x3 __asm__("x3") = c;
	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3)
	    :
	    : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
	      "x12", "x13", "x14", "x15", "x16", "x17", "memory");
	return (int64_t)x0;
}

static inline uint64_t
qtimer_read64(vm_offset_t base, uint32_t off)
{
	uint32_t hi1, lo, hi2;
	do {
		hi1 = *(volatile uint32_t *)(base + off + 4u);
		__asm__ volatile("dsb ld" ::: "memory");
		lo = *(volatile uint32_t *)(base + off);
		__asm__ volatile("dsb ld" ::: "memory");
		hi2 = *(volatile uint32_t *)(base + off + 4u);
	} while (hi1 != hi2);
	return ((uint64_t)hi1 << 32) | lo;
}

static inline void
qtimer_arm_cval(vm_offset_t base, uint32_t cnt_off, uint32_t cval_off, uint32_t ctl_off, uint64_t ticks)
{
	uint64_t target = qtimer_read64(base, cnt_off) + ticks;
	*(volatile uint32_t *)(base + ctl_off) = 2u;
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(base + cval_off) = (uint32_t)(target & 0xffffffffu);
	*(volatile uint32_t *)(base + cval_off + 4u) = (uint32_t)(target >> 32);
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(base + ctl_off) = 1u;
	__asm__ volatile("dsb sy" ::: "memory");
	(void)*(volatile uint32_t *)(base + ctl_off);
}

static inline void
qtimer_disarm(vm_offset_t base, uint32_t ctl_off)
{
	*(volatile uint32_t *)(base + ctl_off) = 2u;
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
qtimer_irq_v(__unused void *ctx)
{
	vm_offset_t base = qtimer_va;
	if (base) {
		qtimer_disarm(base, QTIMER_CNTV_CTL);
	}
	atomic_fetch_add_explicit(&stat_qirqs_v, 1, memory_order_relaxed);
}

static void
qtimer_irq_p(__unused void *ctx)
{
	vm_offset_t base = qtimer_va;
	if (base) {
		qtimer_disarm(base, QTIMER_CNTP_CTL);
	}
	atomic_fetch_add_explicit(&stat_qirqs_p, 1, memory_order_relaxed);
}

/* Read current active RPMh value via AMC TCS 0 (caller holds hakios_rpmh_lock). */
static bool
rpmh_read_active_locked(uint32_t addr, uint32_t *out)
{
	if (!rsc_va || addr == 0) {
		return false;
	}
	vm_offset_t t0 = rsc_va + RSC_TCS_BASE(0);
	if (mmio_rd(t0 + TCS_OFF_STATUS) == 0) {
		return false;
	}
	mmio_wr(rsc_va + RSC_IRQ_CLEAR, 1u);
	mmio_wr(t0 + TCS_OFF_CMD(0), MSGID_READ);
	mmio_wr(t0 + TCS_OFF_CMD(0) + 4u, addr);
	mmio_wr(t0 + TCS_OFF_CMD(0) + 8u, 0u);
	mmio_wr(t0 + TCS_OFF_WAIT_CMPL, 1u);
	mmio_wr(t0 + TCS_OFF_CMD_ENABLE, 1u);
	mmio_wr(t0 + TCS_OFF_CONTROL, mmio_rd(t0 + TCS_OFF_CONTROL) & ~TCS_TRIGGER);
	mmio_wr(t0 + TCS_OFF_CONTROL, mmio_rd(t0 + TCS_OFF_CONTROL) | TCS_ACTIVE_MODE);
	mmio_wr(t0 + TCS_OFF_CONTROL, mmio_rd(t0 + TCS_OFF_CONTROL) | TCS_TRIGGER);
	bool ok = false;
	for (unsigned i = 0; i < 2000; i++) {
		if (mmio_rd(rsc_va + RSC_IRQ_STATUS) & 1u) {
			ok = true;
			break;
		}
		delay_for_interval(20, NSEC_PER_USEC);
	}
	if (ok && out) {
		*out = mmio_rd(t0 + TCS_OFF_CMD(0) + 16u);
	}
	mmio_wr(rsc_va + RSC_IRQ_CLEAR, 1u);
	mmio_wr(t0 + TCS_OFF_CONTROL, mmio_rd(t0 + TCS_OFF_CONTROL) & ~(TCS_TRIGGER | TCS_ACTIVE_MODE));
	mmio_wr(t0 + TCS_OFF_CMD_ENABLE, 0u);
	return ok;
}

struct tcs_cmd {
	uint32_t addr;
	uint32_t sleep_val;
	uint32_t wake_val;
	bool is_bcm;
};

/*
 * Program hardware SLEEP TCS 2 and WAKE TCS 5 in APSS RSC drv-2 (0x18220000).
 * level 0: disable both
 * level 1: 7 BCMs only (MC0, SH0, SN0, MM0, MM1, CN0, ACV -> 0)
 * level 2: 7 BCMs + gfx.lvl=0, cx.lvl=1 (MIN_SVS), mx.lvl=1 (MIN_SVS)
 * level 3: 7 BCMs + gfx.lvl=0, cx.lvl=0, mx.lvl=0, xo.lvl=0
 */
static void
program_sleep_wake_tcs(uint32_t level)
{
	if (!rsc_va) {
		rsc_va = ml_io_map(RSC_PA, RSC_SIZE);
	}
	if (!rsc_va) {
		printf("c0sleep: RSC map failed\n");
		return;
	}

	/* Pause CPU 0 PSCI entry while modifying SLEEP/WAKE TCS. */
	uint32_t prev_c0 = atomic_exchange_explicit(&c0_psci_state, 0, memory_order_acq_rel);
	delay_for_interval(10, NSEC_PER_MSEC);

	vm_offset_t ts = rsc_va + RSC_TCS_BASE(SLEEP_TCS_IDX);
	vm_offset_t tw = rsc_va + RSC_TCS_BASE(WAKE_TCS_IDX);

	hakios_rpmh_lock();
	mmio_wr(ts + TCS_OFF_CMD_ENABLE, 0u);
	mmio_wr(ts + TCS_OFF_WAIT_CMPL, 0u);
	mmio_wr(ts + TCS_OFF_CONTROL, 0u);
	mmio_wr(tw + TCS_OFF_CMD_ENABLE, 0u);
	mmio_wr(tw + TCS_OFF_WAIT_CMPL, 0u);
	mmio_wr(tw + TCS_OFF_CONTROL, 0u);

	if (level == 0) {
		atomic_store_explicit(&c0_tcs_level, 0, memory_order_release);
		hakios_rpmh_unlock();
		atomic_store_explicit(&c0_psci_state, prev_c0, memory_order_release);
		printf("c0sleep: TCS sleep/wake disabled\n");
		return;
	}

	/* Ordered for SLEEP: drop BCMs first, then rails/XO. WAKE writes in reverse order (rails/XO first, then BCMs). */
	struct tcs_cmd cmds[12];
	uint32_t n = 0;
	static const uint32_t bcm_addrs[7] = {
		0x50054u, /* MM0 */
		0x50058u, /* MM1 */
		0x50000u, /* MC0 */
		0x50004u, /* SH0 */
		0x5001cu, /* SN0 */
		0x5006cu, /* CN0 */
		0x50088u, /* ACV */
	};
	for (uint32_t i = 0; i < 7; i++) {
		uint32_t cur = 0;
		if (!rpmh_read_active_locked(bcm_addrs[i], &cur)) {
			printf("c0sleep: TCS read %#x failed, aborting\n", bcm_addrs[i]);
			atomic_store_explicit(&c0_tcs_level, 0, memory_order_release);
			hakios_rpmh_unlock();
			atomic_store_explicit(&c0_psci_state, prev_c0, memory_order_release);
			return;
		}
		if ((cur & 0x1fffffffu) == 0) {
			continue;
		}
		cmds[n].addr = bcm_addrs[i];
		cmds[n].sleep_val = 0x60000000u; /* valid + commit, BW=0 */
		cmds[n].wake_val = 0x60000000u | (cur & 0x1fffffffu);
		cmds[n].is_bcm = true;
		n++;
	}

	if (level >= 2) {
		struct { uint32_t addr; uint32_t sleep_v; } rails[4] = {
			{ 0x30050u, 0u },                         /* gfx.lvl */
			{ 0x30000u, level >= 3 ? 0u : 1u },       /* cx.lvl */
			{ 0x30010u, level >= 3 ? 0u : 1u },       /* mx.lvl */
			{ 0x300b0u, 0u },                         /* xo.lvl (level 3 only) */
		};
		uint32_t rcnt = level >= 3 ? 4u : 3u;
		for (uint32_t i = 0; i < rcnt; i++) {
			uint32_t cur = 0;
			if (!rpmh_read_active_locked(rails[i].addr, &cur)) {
				printf("c0sleep: TCS read rail %#x failed, aborting\n", rails[i].addr);
				atomic_store_explicit(&c0_tcs_level, 0, memory_order_release);
				hakios_rpmh_unlock();
				atomic_store_explicit(&c0_psci_state, prev_c0, memory_order_release);
				return;
			}
			if (cur <= rails[i].sleep_v) {
				continue;
			}
			cmds[n].addr = rails[i].addr;
			cmds[n].sleep_val = rails[i].sleep_v;
			cmds[n].wake_val = cur;
			cmds[n].is_bcm = false;
			n++;
		}
	}

	/* Program SLEEP TCS 2 (BCMs first, then rails; fire-and-forget). */
	for (uint32_t i = 0; i < n; i++) {
		mmio_wr(ts + TCS_OFF_CMD(i), MSGID_WRITE_NORESP);
		mmio_wr(ts + TCS_OFF_CMD(i) + 4u, cmds[i].addr);
		mmio_wr(ts + TCS_OFF_CMD(i) + 8u, cmds[i].sleep_val);
	}
	mmio_wr(ts + TCS_OFF_WAIT_CMPL, 0u);
	mmio_wr(ts + TCS_OFF_CONTROL, 0u);
	mmio_wr(ts + TCS_OFF_CMD_ENABLE, n ? ((1u << n) - 1u) : 0u);

	/* Program WAKE TCS 5 in REVERSE order (rails/XO first, then BCMs; wait for completion!). */
	for (uint32_t i = 0; i < n; i++) {
		const struct tcs_cmd *c = &cmds[n - 1u - i];
		mmio_wr(tw + TCS_OFF_CMD(i), MSGID_WRITE_RESP);
		mmio_wr(tw + TCS_OFF_CMD(i) + 4u, c->addr);
		mmio_wr(tw + TCS_OFF_CMD(i) + 8u, c->wake_val);
	}
	mmio_wr(tw + TCS_OFF_WAIT_CMPL, n ? ((1u << n) - 1u) : 0u);
	mmio_wr(tw + TCS_OFF_CONTROL, 0u);
	mmio_wr(tw + TCS_OFF_CMD_ENABLE, n ? ((1u << n) - 1u) : 0u);

	atomic_store_explicit(&c0_tcs_level, level, memory_order_release);
	hakios_rpmh_unlock();
	atomic_store_explicit(&c0_psci_state, prev_c0, memory_order_release);

	printf("c0sleep: TCS level=%u armed %u cmds (sleep_en=%#x wake_en=%#x)\n",
	    level, n, mmio_rd(ts + TCS_OFF_CMD_ENABLE), mmio_rd(tw + TCS_OFF_CMD_ENABLE));
	for (uint32_t i = 0; i < n; i++) {
		printf("c0sleep:   cmd[%u] addr=%#x sleep=%#x wake=%#x\n",
		    i, cmds[i].addr, cmds[i].sleep_val, cmds[i].wake_val);
	}
}

static boolean_t
boot_idle_enter(uint64_t next_deadline, uint64_t entry_pa, uint32_t idle_cpus)
{
	uint32_t state = atomic_load_explicit(&c0_psci_state, memory_order_acquire);
	if (state == 0 || !atomic_load_explicit(&qtimer_ready, memory_order_acquire) ||
	    atomic_load_explicit(&c0_disarmed, memory_order_relaxed) || entry_pa == 0 || !qtimer_va) {
		return FALSE;
	}
	if (native_legacy_panel_off == 0) {
		return FALSE;
	}
	if (!zijin_spis_parked()) {
		atomic_fetch_add_explicit(&stat_sk_unpark, 1, memory_order_relaxed);
		return FALSE;
	}
	uint32_t req_state = state;
	if (idle_cpus < 8u) {
		if (atomic_load_explicit(&c0_require_all_idle, memory_order_relaxed)) {
			atomic_fetch_add_explicit(&stat_sk_busy, 1, memory_order_relaxed);
			return FALSE;
		}
		req_state = PSCI_STATE_CORE_OFF;
	}

	uint64_t now = mach_absolute_time();
	if (next_deadline <= now) {
		atomic_fetch_add_explicit(&stat_sk_short, 1, memory_order_relaxed);
		return FALSE;
	}
	uint64_t delta_ns = 0;
	absolutetime_to_nanoseconds(next_deadline - now, &delta_ns);
	uint64_t min_ns = (uint64_t)atomic_load_explicit(&c0_min_us, memory_order_relaxed) * 1000ULL;
	if (delta_ns < min_ns) {
		atomic_fetch_add_explicit(&stat_sk_short, 1, memory_order_relaxed);
		return FALSE;
	}
	if (delta_ns > MAX_SLEEP_NS) {
		delta_ns = MAX_SLEEP_NS;
	}
	uint64_t ticks = (delta_ns / 1000ULL) * 192ULL / 10ULL;
	if (ticks < MIN_TICKS) {
		ticks = MIN_TICKS;
	} else if (ticks > MAX_TICKS) {
		ticks = MAX_TICKS;
	}

	uint32_t ch = atomic_load_explicit(&c0_chan, memory_order_relaxed);
	uint32_t cnt_off  = ch ? QTIMER_CNTPCT    : QTIMER_CNTVCT;
	uint32_t cval_off = ch ? QTIMER_CNTP_CVAL : QTIMER_CNTV_CVAL;
	uint32_t ctl_off  = ch ? QTIMER_CNTP_CTL  : QTIMER_CNTV_CTL;

	qtimer_arm_cval(qtimer_va, cnt_off, cval_off, ctl_off, ticks);

	uint64_t mask_vtimer = 2u;
	__asm__ volatile("msr cntv_ctl_el0, %0\n\tisb" :: "r"(mask_vtimer) : "memory");

	atomic_fetch_add_explicit(&stat_att, 1, memory_order_relaxed);
	int64_t rc = psci_smc(PSCI_FN_CPU_SUSPEND, (uint64_t)req_state, entry_pa, 0);

	if (rc == PSCI_RET_DENIED && req_state != PSCI_STATE_CORE_OFF &&
	    atomic_load_explicit(&c0_fallback_core, memory_order_relaxed)) {
		atomic_fetch_add_explicit(&stat_denied, 1, memory_order_relaxed);
		atomic_fetch_add_explicit(&stat_fb, 1, memory_order_relaxed);
		rc = psci_smc(PSCI_FN_CPU_SUSPEND, (uint64_t)PSCI_STATE_CORE_OFF, entry_pa, 0);
	}

	/* Reached only on inline return (did not reset through LowResetVectorBase). */
	qtimer_disarm(qtimer_va, ctl_off);
	uint64_t unmask_vtimer = 1u;
	__asm__ volatile("msr cntv_ctl_el0, %0\n\tisb" :: "r"(unmask_vtimer) : "memory");

	if (rc == 0) {
		atomic_fetch_add_explicit(&stat_inl, 1, memory_order_relaxed);
		consec_err = 0;
		return TRUE;
	}
	if (rc == PSCI_RET_DENIED) {
		atomic_fetch_add_explicit(&stat_denied, 1, memory_order_relaxed);
		return FALSE;
	}
	atomic_fetch_add_explicit(&stat_err, 1, memory_order_relaxed);
	atomic_store_explicit(&stat_last_err, (int32_t)rc, memory_order_relaxed);
	if (++consec_err >= 8u && atomic_load_explicit(&stat_pd, memory_order_relaxed) == 0) {
		atomic_store_explicit(&c0_disarmed, 1, memory_order_release);
	}
	return FALSE;
}

static void
boot_idle_resume(void)
{
	if (qtimer_va) {
		uint32_t ch = atomic_load_explicit(&c0_chan, memory_order_relaxed);
		qtimer_disarm(qtimer_va, ch ? QTIMER_CNTP_CTL : QTIMER_CNTV_CTL);
	}
	atomic_fetch_add_explicit(&stat_pd, 1, memory_order_relaxed);
	consec_err = 0;
}

static int64_t
set_psci_mode(uint32_t mode)
{
	uint32_t prev_c0 = atomic_exchange_explicit(&c0_psci_state, 0, memory_order_acq_rel);
	int prev_sec = armcpu_psci_idle_control(0, 0);
	if (prev_sec > 0) {
		(void)armcpu_psci_idle_control(1, 0);
	}
	delay_for_interval(20, NSEC_PER_MSEC);
	int64_t rc = psci_smc(PSCI_FN_SET_SUSPEND_MODE, (uint64_t)mode, 0, 0);
	if (rc == 0) {
		atomic_store_explicit(&c0_osi_mode, mode, memory_order_release);
	}
	if (prev_sec > 0) {
		(void)armcpu_psci_idle_control(1, prev_sec);
	}
	atomic_store_explicit(&c0_psci_state, prev_c0, memory_order_release);
	return rc;
}

static bool
qtimer_ensure_init(void)
{
	if (atomic_load_explicit(&qtimer_ready, memory_order_acquire)) {
		return true;
	}
	lck_mtx_lock(&c0_lock);
	if (atomic_load_explicit(&qtimer_ready, memory_order_acquire)) {
		lck_mtx_unlock(&c0_lock);
		return true;
	}
	if (!armcpu_gic_ready) {
		lck_mtx_unlock(&c0_lock);
		return false;
	}
	if (!qtimer_va) {
		qtimer_va = ml_io_map(QTIMER_FRAME0_PA, QTIMER_SIZE);
	}
	if (!qtimer_va) {
		lck_mtx_unlock(&c0_lock);
		return false;
	}
	qtimer_disarm(qtimer_va, QTIMER_CNTV_CTL);
	qtimer_disarm(qtimer_va, QTIMER_CNTP_CTL);

	int err_v = armcpu_spi_attach(QTIMER_SPI_CNTV, false, qtimer_irq_v, NULL, &rb_v, &router_v);
	int err_p = armcpu_spi_attach(QTIMER_SPI_CNTP, false, qtimer_irq_p, NULL, &rb_p, &router_p);
	if ((err_v != 0 || (rb_v & 3u) != 3u) && (err_p != 0 || (rb_p & 3u) != 3u)) {
		printf("c0sleep: QTimer attach failed (v: err=%#x rb=%#x, p: err=%#x rb=%#x)\n", err_v, rb_v, err_p, rb_p);
		lck_mtx_unlock(&c0_lock);
		return false;
	}
	if (err_v != 0 || (rb_v & 3u) != 3u) {
		atomic_store_explicit(&c0_chan, 1, memory_order_release);
	}
	zijin_boot_idle_enter_hook = boot_idle_enter;
	zijin_boot_idle_resume_hook = boot_idle_resume;
	atomic_store_explicit(&qtimer_ready, 1, memory_order_release);
	printf("c0sleep: QTimer attached CNTV(38 rb=%#x rt=%#llx) CNTP(40 rb=%#x rt=%#llx) chan=%c\n",
	    rb_v, router_v, rb_p, router_p, atomic_load(&c0_chan) ? 'p' : 'v');
	lck_mtx_unlock(&c0_lock);
	return true;
}

static void
c0_init_thread(__unused void *arg, __unused wait_result_t res)
{
	for (int i = 0; i < 600; i++) {
		if (armcpu_gic_ready && armcpu_smp_running >= 7) {
			break;
		}
		delay_for_interval(50, NSEC_PER_MSEC);
	}
	if (qtimer_ensure_init()) {
		uint32_t osi = 0, psci = 0, tcs = 0;
		if (PE_parse_boot_argn("zijin-c0-osi", &osi, sizeof(osi)) && osi == 1) {
			int64_t rc = -1;
			for (int tries = 0; tries < 5; tries++) {
				rc = set_psci_mode(1);
				if (rc == 0) {
					break;
				}
				delay_for_interval(100, NSEC_PER_MSEC);
			}
			printf("c0sleep: boot OSI mode rc=%lld\n", (long long)rc);
		}
		if (PE_parse_boot_argn("zijin-c0-tcs", &tcs, sizeof(tcs)) && tcs > 0 && tcs <= 3) {
			/* Wait for DisplayHooks + NativeAdreno active votes to finish before capturing WAKE TCS. */
			delay_for_interval(12, NSEC_PER_SEC);
			program_sleep_wake_tcs(tcs);
		}
		if (PE_parse_boot_argn("zijin-c0-psci", &psci, sizeof(psci)) && psci != 0) {
			atomic_store_explicit(&c0_psci_state, psci, memory_order_release);
			printf("c0sleep: boot enabled state=%#x\n", psci);
		}
	}
	thread_terminate(current_thread());
}

static void
c0_start_boot(__unused const void *arg)
{
	thread_t th;
	if (kernel_thread_start(c0_init_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, c0_start_boot, 0);

static void
test_one_channel(const char *tag, uint32_t cnt_off, uint32_t cval_off, uint32_t ctl_off,
    uint32_t intid, _Atomic uint64_t *irq_counter)
{
	if (!gicd_va) {
		gicd_va = ml_io_map(GICD_PA, GICD_SIZE);
	}
	uint64_t before_irq = atomic_load(irq_counter);
	uint64_t cnt0 = qtimer_read64(qtimer_va, cnt_off);
	uint64_t want = cnt0 + 10ULL * TICKS_PER_MS;
	qtimer_arm_cval(qtimer_va, cnt_off, cval_off, ctl_off, 10ULL * TICKS_PER_MS);
	uint64_t cval_rb = qtimer_read64(qtimer_va, cval_off);
	uint32_t ctl_arm = *(volatile uint32_t *)(qtimer_va + ctl_off);
	delay_for_interval(25, NSEC_PER_MSEC);
	uint64_t cnt1 = qtimer_read64(qtimer_va, cnt_off);
	uint32_t ctl_end = *(volatile uint32_t *)(qtimer_va + ctl_off);
	uint32_t ispendr1 = gicd_va ? *(volatile uint32_t *)(gicd_va + 0x204u) : 0;
	uint32_t isenabler1 = gicd_va ? *(volatile uint32_t *)(gicd_va + 0x104u) : 0;
	uint64_t irouter = gicd_va ? *(volatile uint64_t *)(gicd_va + 0x6000u + 8u * intid) : 0;
	uint64_t after_irq = atomic_load(irq_counter);
	qtimer_disarm(qtimer_va, ctl_off);
	printf("c0sleep: test %s(spi%u): cnt=%llx->%llx want=%llx rb=%llx ctl=%#x->%#x irqs=%llu->%llu pend1=%#x en1=%#x rt=%#llx\n",
	    tag, intid, (unsigned long long)cnt0, (unsigned long long)cnt1,
	    (unsigned long long)want, (unsigned long long)cval_rb,
	    ctl_arm, ctl_end, (unsigned long long)before_irq, (unsigned long long)after_irq,
	    ispendr1, isenabler1, (unsigned long long)irouter);
}

static void
print_status(void)
{
	printf("c0sleep: ready=%u chan=%c rb_v=%#x rb_p=%#x parked=%u state=%#x osi=%u tcs=%u all_idle=%u min_us=%u fb=%u dis=%u\n",
	    atomic_load(&qtimer_ready), atomic_load(&c0_chan) ? 'p' : 'v', rb_v, rb_p,
	    zijin_spis_parked() ? 1u : 0u,
	    atomic_load(&c0_psci_state), atomic_load(&c0_osi_mode), atomic_load(&c0_tcs_level),
	    atomic_load(&c0_require_all_idle), atomic_load(&c0_min_us),
	    atomic_load(&c0_fallback_core), atomic_load(&c0_disarmed));
	printf("c0sleep: att=%llu pd=%llu inl=%llu denied=%llu fb=%llu err=%llu last=%d qirqs(v=%llu p=%llu) sk(short=%llu busy=%llu unpark=%llu)\n",
	    (unsigned long long)atomic_load(&stat_att),
	    (unsigned long long)atomic_load(&stat_pd),
	    (unsigned long long)atomic_load(&stat_inl),
	    (unsigned long long)atomic_load(&stat_denied),
	    (unsigned long long)atomic_load(&stat_fb),
	    (unsigned long long)atomic_load(&stat_err),
	    atomic_load(&stat_last_err),
	    (unsigned long long)atomic_load(&stat_qirqs_v),
	    (unsigned long long)atomic_load(&stat_qirqs_p),
	    (unsigned long long)atomic_load(&stat_sk_short),
	    (unsigned long long)atomic_load(&stat_sk_busy),
	    (unsigned long long)atomic_load(&stat_sk_unpark));
	if (!aop_stats_va) {
		aop_stats_va = ml_io_map(AOP_STATS_PA, AOP_STATS_SIZE);
	}
	if (aop_stats_va) {
		for (int i = 0; i < 3; i++) {
			volatile uint32_t *r = (volatile uint32_t *)(aop_stats_va + 0x48 + 32 * i);
			uint32_t name[2] = { r[0], 0 };
			printf("c0sleep: aop %s %u times, %llu ms\n", (char *)name, r[1],
			    (((uint64_t)r[7] << 32) | r[6]) / TICKS_PER_MS);
		}
	}
}

void
zijin_c0sleep_command(const char *args)
{
	while (*args == ' ') {
		args++;
	}
	if (!qtimer_ensure_init()) {
		printf("c0sleep: QTimer not ready\n");
		return;
	}
	if (*args == 0) {
		print_status();
		return;
	}
	if (strcmp(args, "test") == 0) {
		test_one_channel("CNTV", QTIMER_CNTVCT, QTIMER_CNTV_CVAL, QTIMER_CNTV_CTL, QTIMER_SPI_CNTV, &stat_qirqs_v);
		test_one_channel("CNTP", QTIMER_CNTPCT, QTIMER_CNTP_CVAL, QTIMER_CNTP_CTL, QTIMER_SPI_CNTP, &stat_qirqs_p);
		return;
	}
	if (strncmp(args, "tcs ", 4) == 0) {
		uint32_t lvl = (uint32_t)strtoul(args + 4, NULL, 10);
		if (lvl > 3u) {
			lvl = 3u;
		}
		program_sleep_wake_tcs(lvl);
		return;
	}
	if (strncmp(args, "chan ", 5) == 0) {
		uint32_t ch = (args[5] == 'p' || args[5] == 'P' || args[5] == '1') ? 1u : 0u;
		atomic_store_explicit(&c0_chan, ch, memory_order_release);
		printf("c0sleep: chan=%c\n", ch ? 'p' : 'v');
		return;
	}
	if (strncmp(args, "park ", 5) == 0) {
		int p = (int)strtoul(args + 5, NULL, 10);
		int rc = armcpu_spi_park_to_boot(p ? 1 : 0);
		printf("c0sleep: armcpu_spi_park_to_boot(%d) rc=%d\n", p ? 1 : 0, rc);
		return;
	}
	if (strcmp(args, "reset") == 0) {
		atomic_store(&stat_att, 0);
		atomic_store(&stat_pd, 0);
		atomic_store(&stat_inl, 0);
		atomic_store(&stat_denied, 0);
		atomic_store(&stat_fb, 0);
		atomic_store(&stat_err, 0);
		atomic_store(&stat_sk_short, 0);
		atomic_store(&stat_sk_busy, 0);
		atomic_store(&stat_sk_unpark, 0);
		atomic_store(&stat_last_err, 0);
		atomic_store(&c0_disarmed, 0);
		consec_err = 0;
		printf("c0sleep: counters reset\n");
		return;
	}
	if (strncmp(args, "mode ", 5) == 0) {
		uint32_t m = (uint32_t)strtoul(args + 5, NULL, 10);
		int64_t rc = set_psci_mode(m ? 1u : 0u);
		printf("c0sleep: PSCI_SET_SUSPEND_MODE(%u) rc=%lld (osi=%u)\n",
		    m ? 1u : 0u, (long long)rc, atomic_load(&c0_osi_mode));
		return;
	}
	if (strncmp(args, "fb ", 3) == 0) {
		uint32_t fb = (uint32_t)strtoul(args + 3, NULL, 10);
		atomic_store(&c0_fallback_core, fb ? 1u : 0u);
		printf("c0sleep: fallback_core=%u\n", atomic_load(&c0_fallback_core));
		return;
	}
	char *end = NULL;
	uint32_t state = (uint32_t)strtoul(args, &end, 16);
	if (end && *end == ' ') {
		uint32_t all_idle = (uint32_t)strtoul(end + 1, &end, 10);
		atomic_store(&c0_require_all_idle, all_idle ? 1u : 0u);
		if (end && *end == ' ') {
			uint32_t min_us = (uint32_t)strtoul(end + 1, NULL, 10);
			if (min_us >= 1000u && min_us <= 1000000u) {
				atomic_store(&c0_min_us, min_us);
			}
		}
	}
	atomic_store(&c0_disarmed, 0);
	consec_err = 0;
	atomic_store_explicit(&c0_psci_state, state, memory_order_release);
	printf("c0sleep: state=%#x chan=%c all_idle=%u min_us=%u fb=%u osi=%u tcs=%u\n",
	    state, atomic_load(&c0_chan) ? 'p' : 'v', atomic_load(&c0_require_all_idle),
	    atomic_load(&c0_min_us), atomic_load(&c0_fallback_core), atomic_load(&c0_osi_mode),
	    atomic_load(&c0_tcs_level));
}
