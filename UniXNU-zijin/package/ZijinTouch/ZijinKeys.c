// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The buttons of the Civi 1S, from the hackios driver that ran on this phone: power and volume down are inputs of the
 * PMK8350's power-on block, volume up is GPIO6 of the PM7325 (low = pressed). Nothing is written to either chip: a thread
 * asks the PMIC arbiter's read-only observer channels for the live state. zijin-keys=1 turns it on.
 */
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "ZijinTouch.h"

extern void thread_set_thread_name(thread_t thread, const char *name);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);

#define ARB_CORE        0x0c440000UL    /* +0x900 + 4 * channel: [19:8] slave and peripheral */
#define ARB_OBSERVER    0x0e600000UL    /* +0x80 * channel: command, +8 status, +0x18 data */
#define PON             0x013           /* slave 0, registers 0x1300 */
#define GPIO6           0x18d           /* slave 1, registers 0x8d00 */
#define READ            (1u << 27)      /* [11:4] register */
#define LIVE_STATE      0x10
#define PICTURE_KEYS    (ZIJIN_KEY_POWER | ZIJIN_KEY_UP)

static uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline uint64_t
cntvct_now(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(v));
	return v;
}

/* The live state of the peripheral behind a channel; -1 = no answer. */
static int
live_state(vm_offset_t channel)
{
	*(volatile uint32_t *)channel = READ | LIVE_STATE << 4;
	/* SPMI register reads finish in a few microseconds: spin up to 150 us (~2880 ticks at 19.2 MHz) before blocking. */
	uint64_t spin_until = cntvct_now() + 2880;
	for (;;) {
		uint32_t status = rd(channel + 8);
		if (status & 1) {
			return status & 0xe ? -1 : (int)(rd(channel + 0x18) & 0xff);
		}
		if (cntvct_now() >= spin_until) {
			break;
		}
		__asm__ volatile("yield");
	}
	for (int i = 0; i < 200; i++) {
		uint32_t status = rd(channel + 8);

		if (status & 1) {
			return status & 0xe ? -1 : (int)(rd(channel + 0x18) & 0xff);
		}
		delay_for_interval(10, NSEC_PER_USEC);
	}
	return -1;
}

_Atomic uint32_t zijin_keys_injected;   /* what the bench command `key` holds down */

extern bool zijin_rest_key(bool held);          /* whether the display is dark */
extern void zijin_deadman(uint32_t seconds);    /* NativeUsbDebug */

static void
keys_thread(__unused void *parameter, __unused wait_result_t result)
{
	vm_offset_t core = ml_io_map(ARB_CORE, 0x2000), pon = 0, gpio = 0;
	uint32_t sent = 0, last = 0, released = 0, shown = 0, held = 0, waited = 0;
	bool picture = false, dark = false;

	for (uint32_t n = 0; n < 512; n++) {
		uint32_t id = rd(core + 0x900 + 4 * n) >> 8 & 0xfff;

		if (id == PON && !pon) {
			pon = ml_io_map(ARB_OBSERVER + 0x80 * n, 0x80);
		} else if (id == GPIO6 && !gpio) {
			gpio = ml_io_map(ARB_OBSERVER + 0x80 * n, 0x80);
		}
	}
	if (!pon || !gpio || !zijin_keys_hid_start()) {
		printf("keys: no buttons (channels %d %d)\n", pon != 0, gpio != 0);
		thread_terminate(current_thread());
		return;
	}
	printf("keys: ready, power-on block %#x, gpio %#x\n", live_state(pon), live_state(gpio));
	thread_set_thread_name(current_thread(), "zijin-keys");
	/* (at rest a second look comes soon after one that saw something new; a quick tap lasts some 70 ms, so no beat longer than 50) */
	for (;; zijin_pause(16000, last == sent ? 50 : 0)) {
		int p = live_state(pon), g = live_state(gpio);
		uint32_t now, tell, two;

		if (p < 0 || g < 0) {
			continue;
		}
		now = (p & 0x80 ? ZIJIN_KEY_POWER : 0) | (p & 0x40 ? ZIJIN_KEY_DOWN : 0) | (g & 1 ? 0 : ZIJIN_KEY_UP);
		released |= ~now;               /* a key held since before it was ever seen released is not believed */
		now = (now & released) | zijin_keys_injected;
		tell = now;
		two = now & PICTURE_KEYS;
		if (now == last) {              /* two looks in a row say so */
			/* Power and volume up together take a picture of the screen, which this iPad knows only from other keys: one key of its own
			 * instead. Power let go would switch the display off, so with the display on the first of the two waits for the other
			 * (power 0.4 s, volume up 0.1 s) before it is told; let go sooner it was a short press. */
			if (two == PICTURE_KEYS && !(sent & ZIJIN_KEY_POWER)) {
				picture = true;
			}
			if (picture) {
				tell = (now & ~PICTURE_KEYS) | (two == PICTURE_KEYS ? ZIJIN_KEY_PICTURE : 0);
				picture = two != 0;
				held = waited = 0;
			} else if (two && !(sent & two) && !dark && waited < (two == ZIJIN_KEY_POWER ? 25 : 6)) {
				tell = now & ~two;
				held = two;
				waited++;
			} else {
				tell = now | (two ? 0 : held);
				held = waited = 0;
			}
			if (tell != sent && zijin_keys_hid_report(tell)) {
				sent = tell;
				if (shown++ < 20) {
					printf("keys: pressed %#x\n", tell);
				}
			}
		}
		last = now;
		dark = zijin_rest_key(now != 0);
		if (now & ~zijin_keys_injected) {
			zijin_deadman(0);
		}
	}
}

static void
start_keys(__unused const void *argument)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (PE_parse_boot_argn("zijin-keys", &enabled, sizeof(enabled)) && enabled == 1 &&
	    kernel_thread_start(keys_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_keys, 0);

/*
 * The time: the PMK8350's clock (slave 0, 0x6100) counts seconds, phone on or off, from no particular moment; Android keeps
 * the difference to the time of day in a file of its own. zijin-clock=N: the time of day (seconds since 1970) at count 0.
 */
#define RTC             0x061
#define RTC_READ        0x48            /* four bytes, the least significant first */

extern void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds)) __attribute__((weak_import));

static int
clock_read(uint64_t *seconds)
{
	static vm_offset_t channel;
	vm_offset_t core;
	uint32_t base = 0, count[2] = { 0, 0 };

	if (!channel) {
		core = ml_io_map(ARB_CORE, 0x2000);
		for (uint32_t n = 0; n < 512 && !channel; n++) {
			if ((rd(core + 0x900 + 4 * n) >> 8 & 0xfff) == RTC) {
				channel = ml_io_map(ARB_OBSERVER + 0x80 * n, 0x80);
			}
		}
	}
	for (int tries = 0; channel && tries < 8; tries++) {    /* twice the same: no carry went through between the bytes */
		uint32_t status = 0;

		*(volatile uint32_t *)channel = READ | RTC_READ << 4 | 3;
		for (int i = 0; i < 200 && !((status = rd(channel + 8)) & 1); i++) {
			delay_for_interval(10, NSEC_PER_USEC);
		}
		if ((status & 0xf) != 1) {
			continue;
		}
		count[tries & 1] = rd(channel + 0x18);
		if (tries && count[0] - count[1] + 1 <= 2) {
			break;
		}
	}
	PE_parse_boot_argn("zijin-clock", &base, sizeof(base));
	printf("clock: the PMIC counts %u s, zijin-clock %u\n", count[0], base);
	if (!count[0] || !base) {
		return 1;
	}
	*seconds = (uint64_t)base + count[0];
	return 0;
}

static void
start_clock(__unused const void *argument)
{
	uint32_t scanout = 0;

	/* (not in an emulator, which has no PMIC) */
	if (armdt_platform_clock_register != NULL && PE_parse_boot_argn("t733-dpu-scanout", &scanout, sizeof(scanout)) && scanout) {
		armdt_platform_clock_register(clock_read, NULL);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_FIRST, start_clock, 0);
