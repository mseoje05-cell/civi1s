// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The phone at rest: with the display off the drivers that look again every few milliseconds (touch, keys, the DSPs' links, the
 * frequencies, the GPU's watch, the USB console) do it on one common beat, all in the same wake of the processors, and at once again
 * when the display comes on. A dozen of them, each on a beat of its own, had the cores lose and regain their power 2000 times a second.
 * The big cores are left out while there is little to do (zijin-rest-cores=MASK, 0xff: none): a kernel thread that ran for a few
 * microseconds woke the prime core for it. A pressed key ends the rest three seconds ahead of the display.
 * Boot-arg zijin-rest=0: never. USB command `rest 0|1|2`: never, always, with the display (as at boot); `rest MASK`: the cores at rest.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <stdatomic.h>
#include <stdbool.h>

LCK_GRP_DECLARE(rest_group, "zijin-rest");
LCK_MTX_DECLARE(rest_lock, &rest_group);
static _Atomic uint32_t resting;
static _Atomic uint32_t spis_parked;
static uint32_t rest_mode = ~0u, rest_cores = 0x0f;
static bool display_dark;
static uint64_t awake_until;

bool zijin_resting(void);
bool zijin_spis_parked(void);

extern void sched_perfcontrol_update_recommended_cores(uint32_t cores);
extern int armcpu_spi_park_to_boot(int park);
extern void zijin_display_prewake(void);        /* ZijinDisplay/DisplayHooks.cpp */
extern void hakios_sta_wake(void) __attribute__((weak));
extern void zijin_gpu_display_wake(void) __attribute__((weak));

static void
rest_decide(uint32_t little, uint32_t all)
{
	if (rest_mode == ~0u) {
		rest_mode = 2;
		PE_parse_boot_argn("zijin-rest", &rest_mode, sizeof(rest_mode));
		PE_parse_boot_argn("zijin-rest-cores", &rest_cores, sizeof(rest_cores));
	}
	static uint32_t cores = 0xff;
	static uint32_t quiet;
	bool rest;
	uint32_t wanted;

	lck_mtx_lock(&rest_lock);
	rest = rest_mode == 1 || (rest_mode == 2 && display_dark && mach_absolute_time() >= awake_until);

	/* Two seconds of little work close the big cores; the small ones full open them at once. */
	quiet = !rest || little >= 300 || all >= 250 ? 0 : all < 120 && quiet < 10 ? quiet + 1 : quiet;
	wanted = quiet >= 10 ? rest_cores : 0xff;

	bool changed = atomic_exchange(&resting, rest) != rest;
	if (!rest) {
		thread_wakeup(&resting);
		if (changed && zijin_gpu_display_wake) {
			zijin_gpu_display_wake();
		}
	}
	if (wanted != cores && (wanted & 0xf)) {
		cores = wanted;
		sched_perfcontrol_update_recommended_cores(wanted);
		/* (under the lock: two of these crossing would leave the interrupts where the older one put them) */
		if (wanted != 0xff) {
			atomic_store_explicit(&spis_parked, armcpu_spi_park_to_boot(1) == 0, memory_order_release);
		} else {
			atomic_store_explicit(&spis_parked, 0, memory_order_release);
			(void)armcpu_spi_park_to_boot(0);
		}
	}
	lck_mtx_unlock(&rest_lock);

	/* The load sampler also calls here five times a second. Only signal transitions. */
	if (changed && hakios_sta_wake) {
		hakios_sta_wake();
	}
}

bool
zijin_spis_parked(void)
{
	return atomic_load_explicit(&spis_parked, memory_order_acquire) != 0;
}

/* From the frequencies' thread, five times a second: the load in per cent of a core, of the four small cores and of all. */
void
zijin_rest_load(uint32_t little, uint32_t all)
{
	if (zijin_resting()) {
		rest_decide(little, all);
	}
}

/* From the keys' thread, at every look: is one held? */
bool
zijin_rest_key(bool held)
{
	uint64_t span;

	if (held && display_dark) {
		nanoseconds_to_absolutetime(3 * NSEC_PER_SEC, &span);
		awake_until = mach_absolute_time() + span;
		zijin_display_prewake();
	}
	if (display_dark && rest_mode == 2 && atomic_load(&resting) != (mach_absolute_time() >= awake_until)) {
		rest_decide(~0u, ~0u);
	}
	return display_dark;
}

void
zijin_rest_display(bool on)
{
	/* The framebuffer initially reports OFF during boot, before the first UI frame. */
	static bool seen_on;
	seen_on |= on;
	display_dark = seen_on && !on;
	rest_decide(~0u, ~0u);
}

void
zijin_rest_mode(uint32_t mode)
{
	if (mode > 2) {
		atomic_store(&resting, 0);
		rest_cores = mode;
	} else {
		rest_mode = mode;
	}
	rest_decide(~0u, ~0u);
	printf("rest: mode %u, cores %#x, now %u\n", rest_mode, rest_cores, atomic_load(&resting));
}

bool
zijin_resting(void)
{
	return atomic_load_explicit(&resting, memory_order_relaxed) != 0;
}

/* The next beat of REST_MS. */
uint64_t
zijin_rest_deadline(uint32_t rest_ms)
{
	uint64_t beat;

	nanoseconds_to_absolutetime((uint64_t)rest_ms * NSEC_PER_MSEC, &beat);
	return (mach_absolute_time() / beat + 1) * beat;
}

/* US microseconds; at rest until the next beat of REST_MS, or the display is on. */
void
zijin_pause(uint32_t us, uint32_t rest_ms)
{
	if (!zijin_resting() || rest_ms == 0) {
		delay_for_interval(us, NSEC_PER_USEC);
		return;
	}
	assert_wait_deadline((event_t)&resting, THREAD_UNINT, zijin_rest_deadline(rest_ms));
	if (!zijin_resting()) {
		clear_wait(current_thread(), THREAD_AWAKENED);
	}
	thread_block(THREAD_CONTINUE_NULL);
}
