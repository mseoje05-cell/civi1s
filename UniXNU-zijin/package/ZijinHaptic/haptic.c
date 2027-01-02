/*
 * The Civi 1S's vibration motor: a linear motor on an Awinic AW86223/4/5 (I2C address 0x58; the device tree's 0x5a is the AW8624's, which this phone
 * has not). Registers, order and values: Xiaomi's own GPL driver (Xiaomi_Kernel_OpenSource, zijin-s-oss, drivers/input/misc/aw8622x_haptic/:
 * aw_haptic.c, aw8622x.c, aw8622x_reg.h) with the numbers of the phone's device tree (aw8622x_vib_*). The motor's calibration: read from this
 * phone under Android.
 *
 *   I2C        serial engine 4's pins, GPIO 16 data and 17 clock, by hand (i2c_gpio.h)
 *   reset      GPIO 35, high = running
 *   interrupt  GPIO 18, not used: the chip is asked
 *
 * Nothing is done unless boot-arg haptic=N or `haptic N` on the USB log port asks; each step includes those before it:
 *
 *   1  a look: the pins, and whether the chip answers (in reset it does not)
 *   2  the reset released, the chip's ID and registers read; nothing is written to it
 *   3  Android's configuration written, its waveforms loaded and read back; nothing moves
 *   4  one waveform played once (haptic_effect=1..10)
 *   5  the motor for iPadOS: what it plays on its "Actuator" comes as samples (BoardHaptic.cpp), and Android's waveforms are played by it, a
 *      short tap for a waveform of iPadOS's, the looped one for one that goes on for longer than TAP_US
 *
 *   haptic_tap_gain=N  with 5: every tap as the shortest waveform at this gain (1..0x80) and at once, not as strong as iPadOS's
 *
 *   haptic play W [GAIN]    waveform W once: 1, 4, 7, 8 or 9 (the others of 1..10 are empty in this phone's file)
 *   haptic sound PEAK MS    as if iPadOS played a waveform of that peak (of 32767) for so long: the whole of 5 but iPadOS
 *   haptic regs, haptic off (into reset, until the next boot or `haptic scan`)
 *   haptic scan             who answers on the bus; afterwards the steps begin anew
 *
 * Limits, whatever asks: the gain never above Android's 0x80; nothing longer than HAPTIC_MAX_MS, then a rest as long; the looped waveform is
 * given a finite count, so the chip stops by itself within 0.6 s should the kernel be gone. The ID is read before anything is written. A fault
 * the chip reports, a transfer not acknowledged, another ID, a gain or a waveform not read back as written: the chip goes into reset and stays.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <vm/memory_types.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/param.h>
#include "ZijinHaptic.h"
#include "aw8622x_waveforms.h"

extern vm_offset_t ml_io_map_unmappable(vm_offset_t phys_addr, vm_size_t size, unsigned int flags);
extern kern_return_t thread_terminate(thread_t thread);
extern void thread_set_thread_name(thread_t thread, const char *name);

#define HAKIOS_MMIO_SYNC
#include "mmio.h"
#include "time.h"

static vm_offset_t tlmm;
#define TLMM_PHYS       0x0f100000
#define HAKIOS_TLMM     tlmm
#include "tlmm.h"
#include "i2c_gpio.h"

#define PIN_SDA         16
#define PIN_SCL         17
#define PIN_INT         18
#define PIN_RESET       35
#define AW_ADDRESS      0x58

#define AW_ID           0x00            /* 0x00; written 0xaa: a soft reset */
#define AW_SYSINT       0x02            /* what happened (reading clears it): the bits below */
#define AW_SYSINTM      0x03            /* the same bits, 1: no interrupt */
#define AW_PLAYCFG2     0x07            /* the gain */
#define AW_PLAYCFG3     0x08            /* [2] brake at the end, [1:0] what to play: 0 RAM */
#define AW_PLAYCFG4     0x09            /* written 1: go, 2: stop */
#define AW_WAVCFG1      0x0a            /* eight waveforms to play one after another, 0 ends the list */
#define AW_WAVCFG9      0x12            /* how often more each is played, four bits each, the first one's high; 15: until told to stop */
#define AW_CONTCFG5     0x1c
#define AW_CONTCFG10    0x21
#define AW_CONTCFG13    0x24
#define AW_RTPCFG1      0x2d            /* [5:4] all 3 KB of memory used, [3:0] where the waveforms begin, high; the low byte follows */
#define AW_RTPCFG3      0x2f            /* the FIFO's thresholds: [7:4] almost empty, [3:0] almost full, high; the low bytes follow */
#define AW_RTPDATA      0x32
#define AW_TRGCFG8      0x3a
#define AW_GLBRD5       0x3f            /* [3:0] 0 standby, 1 wakes, 2 starts, 7 plays from the RAM, 11 brakes, 12 ends */
#define AW_RAMADDRH     0x40
#define AW_RAMDATA      0x42
#define AW_SYSCTRL1     0x43            /* [7] drive follows the battery's voltage, [3] RAM open for loading */
#define AW_SYSCTRL2     0x44            /* [6] standby forced, [3] GPIO 18 is the interrupt, not a trigger, [1:0] 2: waveforms of 12 kHz */
#define AW_SYSCTRL3     0x45
#define AW_SYSCTRL7     0x49            /* [6] the gain may change in playing, [5:4] 1: interrupt by edge, [2:0] the back-EMF's amplifier */
#define AW_PWMCFG1      0x4c
#define AW_PWMCFG3      0x4e
#define AW_DETCFG1      0x51
#define AW_DETCFG2      0x52            /* [0] measure the amplifier's offset: clears itself */
#define AW_TRIMCFG1     0x58
#define AW_TRIMCFG3     0x5a            /* [5:0] the motor's calibration */
#define AW_EFRD9        0x64            /* [7] a sound chip, [6] and [0]: 0, 0 AW86224/5; 0, 1 AW86223 */
#define AW_ANACFG8      0x77

#define FAULTS          0x06            /* over-current, over-temperature */
#define UNDER_VOLTAGE   0x20            /* a fault while playing only: Android lets it pass */
#define RAM_GO          7

#define GAIN_MAX        0x80            /* Android's (its battery compensation may go above it; this driver does not) */
#define F0_CALIBRATION  0x01            /* Android's f0_cali_data on this phone: 205.1 Hz found, 204.6 Hz calibrated */
#define TICK_WAVEFORM   8               /* 12 ms, the shortest */
#define TICK_US         12000
#define LOOP_WAVEFORM   11              /* 4.9 ms, the one Android repeats for a vibration of some length */
#define HAPTIC_MAX_MS   1000

static LCK_GRP_DECLARE(haptic_group, "zijin-haptic");
static LCK_MTX_DECLARE(chip_lock, &haptic_group);       /* who has the chip */
static uint32_t reached;                /* the step done */
static bool broken, serving, chatty = true;
static uint32_t tap_gain;
static struct i2c_gpio bus = { .sda = PIN_SDA, .scl = PIN_SCL };

/* ---- the chip's registers ------------------------------------------------------------------------------- */

static void
reset_pin(bool high)
{
	gpio_output(PIN_RESET, high, PULL_NONE, 2);
}

static void
give_up(const char *why)
{
	if (!broken) {
		printf("haptic: %s: THE CHIP IS PUT INTO RESET and nothing more is done\n", why);
	}
	broken = true;
	reset_pin(false);
}

static bool
regs_read(uint8_t reg, uint8_t *values, unsigned count)
{
	if (!i2c_gpio_take(&bus)) {
		return false;
	}
	bool answered = i2c_gpio_read_regs(&bus, AW_ADDRESS, reg, values, count);
	i2c_gpio_give_back(&bus);
	return answered;
}

static bool
regs_write(uint8_t reg, const uint8_t *values, unsigned count)
{
	if (!i2c_gpio_take(&bus)) {
		return false;
	}
	bool answered = i2c_gpio_write_regs(&bus, AW_ADDRESS, reg, values, count);
	i2c_gpio_give_back(&bus);
	return answered;
}

static bool
get(uint8_t reg, uint8_t *value)
{
	if (broken || !regs_read(reg, value, 1)) {
		give_up("a register could not be read");
		return false;
	}
	return true;
}

/* written, and not read back: what does not stay as written */
static bool
poke(uint8_t reg, uint8_t value)
{
	if (broken || !regs_write(reg, &value, 1)) {
		give_up("a write was not acknowledged");
		return false;
	}
	return true;
}

static bool
put(uint8_t reg, uint8_t value)
{
	uint8_t after = 0;

	if (!poke(reg, value) || !get(reg, &after)) {
		return false;
	}
	if (chatty || after != value) {
		printf("haptic: 0x%02x <- 0x%02x, reads 0x%02x%s\n", reg, value, after, after == value ? "" : ": NOT AS WRITTEN");
	}
	if (after != value) {
		give_up("a register did not take its value");
		return false;
	}
	return true;
}

/* the bits of `mask' set to `bits', the others left as they are */
static bool
put_bits(uint8_t reg, uint8_t mask, uint8_t bits)
{
	uint8_t value;

	return get(reg, &value) && put(reg, (uint8_t)((value & ~mask) | bits));
}

/* The same for the configuration: a bit that does not take is the chip's own to decide, and only told of. */
static bool
set_bits(uint8_t reg, uint8_t mask, uint8_t bits)
{
	uint8_t value, after;

	if (!get(reg, &value) || !poke(reg, (uint8_t)((value & ~mask) | bits)) || !get(reg, &after)) {
		return false;
	}
	printf("haptic: 0x%02x: 0x%02x -> 0x%02x, reads 0x%02x%s\n", reg, value, (uint8_t)((value & ~mask) | bits), after,
	    (after & mask) == bits ? "" : ": NOT AS WRITTEN");
	return true;
}

/* The chip's flags, and with them cleared, an end to it all if one is a fault. */
static bool
healthy(const char *when, bool playing)
{
	uint8_t flags;

	if (!get(AW_SYSINT, &flags)) {
		return false;
	}
	if (flags & (playing ? FAULTS | UNDER_VOLTAGE : FAULTS)) {
		printf("haptic: %s: the chip reports 0x%02x:%s%s%s\n", when, flags, flags & 0x20 ? " UNDER-VOLTAGE" : "",
		    flags & 0x04 ? " OVER-CURRENT" : "", flags & 0x02 ? " OVER-TEMPERATURE" : "");
		give_up("a fault");
		return false;
	}
	return true;
}

/* the state machine's state: 0 standby, 0xff not read */
static uint8_t
chip_state(void)
{
	uint8_t state = 0xff;

	return get(AW_GLBRD5, &state) ? state & 0x0f : 0xff;
}

/* until nothing plays, or `until' by the clock */
static bool
wait_quiet(uint64_t until)
{
	while (chip_state() != 0) {
		if (broken || now_us() >= until) {
			return false;
		}
		sleep_ms(1);
	}
	return true;
}

/* ---- the steps ------------------------------------------------------------------------------------------ */

static void
show_pins(void)
{
	static const struct {
		unsigned pin;
		const char *what;
	} pins[] = { { PIN_SDA, "data" }, { PIN_SCL, "clock" }, { PIN_INT, "interrupt" }, { PIN_RESET, "reset" } };

	for (unsigned i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
		uint32_t cfg = rd(GPIO_CFG(pins[i].pin)), io = rd(GPIO_IO(pins[i].pin));

		printf("haptic: gpio%u (%s): function %u, pull %u, %s, reads %u\n", pins[i].pin, pins[i].what, cfg >> 2 & 15, cfg & 3,
		    cfg & CFG_OUTPUT ? io & 2 ? "drives high" : "drives low" : "input", io & 1);
	}
}

/* Reads only. The ID is 0x00, which says little; the fuse register beside it says which of the family it is. */
static bool
chip_answers(void)
{
	uint8_t id = 0xff, fuses = 0;

	if (!regs_read(AW_ID, &id, 1) || !regs_read(AW_EFRD9, &fuses, 1)) {
		printf("haptic: nobody answers at 0x%02x\n", AW_ADDRESS);
		return false;
	}
	bool known = id == 0x00 && (fuses & 0xc0) == 0x80;

	printf("haptic: the chip at 0x%02x says 0x%02x, 0x%02x: %s\n", AW_ADDRESS, id, fuses, !known ? "NOT THE AW8622x EXPECTED" :
	    fuses & 1 ? "an AW86223" : "an AW86224 or AW86225");
	return known;
}

/* The registers the vendor's driver reads but the two data ports; sixteen a line, -- for the others. (The flags are cleared by it.) */
static void
show_registers(void)
{
	static const uint8_t left_out[] = { 0x06, AW_RTPDATA, AW_RAMDATA, 0x4a, 0x4b, 0x50, 0x59, 0x5c, 0x5d, 0x5e, 0x5f };
	char line[64];

	for (unsigned row = 0; row < 0x60; row += 16) {
		for (unsigned i = 0; i < 16; i++) {
			uint8_t value = 0;

			if (memchr(left_out, (int)(row + i), sizeof(left_out)) || !regs_read((uint8_t)(row + i), &value, 1)) {
				snprintf(line + 3 * i, 4, " --");
			} else {
				snprintf(line + 3 * i, 4, " %02x", value);
			}
		}
		printf("haptic: %02x:%s\n", row, line);
	}
}

/* Who answers its address on the two pins, either way round, with the chip out of reset: for finding out only. */
static void
scan(void)
{
	reset_pin(false);
	sleep_ms(5);
	reset_pin(true);
	for (unsigned wait = 0; wait < 3; wait++) {
		sleep_ms(wait ? 100 : 5);
		for (unsigned swapped = 0; swapped < 2; swapped++) {
			struct i2c_gpio pins = { .sda = swapped ? PIN_SCL : PIN_SDA, .scl = swapped ? PIN_SDA : PIN_SCL };
			unsigned found = 0;

			if (!i2c_gpio_take(&pins)) {
				printf("haptic: scan: the bus is not at rest\n");
				continue;
			}
			i2c_gpio_line(pins.sda, false);
			i2c_gpio_half_bit();
			bool data = i2c_gpio_level(pins.sda);
			i2c_gpio_line(pins.sda, true);
			i2c_gpio_half_bit();
			for (uint8_t address = 8; address < 0x78; address++) {
				i2c_gpio_start(&pins);
				if (i2c_gpio_write(&pins, (uint8_t)(address << 1))) {
					printf("haptic: scan: 0x%02x answers, data on gpio%u\n", address, pins.sda);
					found++;
				}
				i2c_gpio_stop(&pins);
			}
			i2c_gpio_give_back(&pins);
			printf("haptic: scan %u: data on gpio%u: %u answer; the line driven low reads %u; gpio18 reads %u\n", wait, pins.sda, found,
			    data, gpio_get(PIN_INT));
		}
	}
}

static bool
release_reset(void)
{
	reset_pin(false);
	sleep_ms(5);
	reset_pin(true);
	sleep_ms(8);                    /* (Android: 3.5 to 4 ms) */
	if (!chip_answers()) {
		show_pins();
		give_up("not the chip expected");
		return false;
	}
	show_registers();
	return true;
}

static bool rest(void);

/* Android's aw8622x_interrupt_setup() and aw8622x_haptic_init(), with this phone's calibration instead of the measuring (which moves the motor). */
static bool
configure(void)
{
	static const struct {
		uint8_t reg, mask, bits;
	} setup[] = {
		{ AW_SYSCTRL7, 0x77, 0x55 },            /* interrupt by edge, the gain may change in playing, d2s_gain 5 */
		{ AW_SYSINTM, 0x26, 0x00 },
		{ AW_SYSCTRL2, 0x4b, 0x0a },            /* 12 kHz; GPIO 18 is an output of the chip: it can start nothing */
		{ AW_SYSCTRL3, 0xff, 0x05 }, { AW_SYSCTRL3 + 1, 0xff, 0xb2 }, { AW_SYSCTRL3 + 2, 0xff, 0xff }, { AW_SYSCTRL3 + 3, 0xff, 0xef },
		{ AW_TRGCFG8, 0x18, 0x10 }, { AW_ANACFG8, 0xc0, 0xc0 },
		{ AW_CONTCFG13, 0xff, 0x62 }, { AW_CONTCFG10, 0xff, 0x06 }, { AW_CONTCFG5, 0x0f, 0x08 },
		{ AW_DETCFG1, 0x08, 0x08 }, { AW_PWMCFG1, 0x80, 0x00 }, { AW_PWMCFG3, 0x80, 0x00 },
		{ AW_PLAYCFG3, 0x07, 0x00 },            /* from the RAM, no brake: the device tree asks for none */
		{ AW_SYSCTRL1, 0x80, 0x80 },
		{ AW_TRIMCFG1, 0x40, 0x40 }, { AW_TRIMCFG3, 0x3f, F0_CALIBRATION },
	};
	uint8_t flags, busy = 1;

	if (!poke(AW_ID, 0xaa)) {       /* a soft reset */
		return false;
	}
	sleep_ms(3);
	if (!chip_answers()) {
		give_up("it does not come back from its reset");
		return false;
	}
	if (!get(AW_SYSINT, &flags)) {  /* what the reset left there does not count */
		return false;
	}
	printf("haptic: flags 0x%02x after the reset\n", flags);
	if (!rest()) {
		return false;
	}
	for (unsigned i = 0; i < sizeof(setup) / sizeof(setup[0]); i++) {
		if (!set_bits(setup[i].reg, setup[i].mask, setup[i].bits)) {
			return false;
		}
	}
	/* the amplifier's offset measured, as Android does: nothing plays */
	uint8_t measure;

	if (!put_bits(AW_SYSCTRL1, 0x08, 0x08) || !get(AW_DETCFG2, &measure) || !poke(AW_DETCFG2, measure | 1)) {
		return false;
	}
	for (unsigned ms = 0; ms < 300 && busy; ms++) {
		sleep_ms(1);
		if (!get(AW_DETCFG2, &busy)) {
			return false;
		}
		busy &= 1;
	}
	if (busy) {
		printf("haptic: the offset's measuring does not end: gone on without\n");
	}
	return put_bits(AW_SYSCTRL1, 0x08, 0x00) && healthy("configured", false);
}

/* Android writes the RAM a byte a transfer, and so is it done here: some 1 s with the reading back. */
static bool
load_waveforms(void)
{
	const uint8_t *data = waveforms + 4;
	const unsigned size = sizeof(waveforms) - 4;
	const uint32_t base = (uint32_t)waveforms[2] << 8 | waveforms[3], empty = base >> 1, full = base - (base >> 2);
	uint64_t began = now_us();

	if (!rest() || !put_bits(AW_SYSCTRL1, 0x08, 0x08) || !put_bits(AW_RTPCFG1, 0x3f, (uint8_t)(0x30 | base >> 8)) ||
	    !put(AW_RTPCFG1 + 1, (uint8_t)base) || !put(AW_RTPCFG3, (uint8_t)(empty >> 8 << 4 | full >> 8)) ||
	    !put(AW_RTPCFG3 + 1, (uint8_t)empty) || !put(AW_RTPCFG3 + 2, (uint8_t)full)) {
		return false;
	}
	for (int back = 0; back < 2; back++) {
		uint8_t high;

		if (!get(AW_RAMADDRH, &high) || !poke(AW_RAMADDRH, (uint8_t)((high & 0xc0) | base >> 8)) || !poke(AW_RAMADDRH + 1, (uint8_t)base)) {
			return false;
		}
		for (unsigned i = 0; i < size; i++) {
			uint8_t value = data[i];

			if (!(back ? get(AW_RAMDATA, &value) : poke(AW_RAMDATA, value))) {
				return false;
			}
			if (value != data[i]) {
				printf("haptic: the RAM at 0x%04x reads 0x%02x, not 0x%02x\n", base + i, value, data[i]);
				give_up("the waveforms did not load");
				return false;
			}
			if (i % 64 == 63) {
				sleep_ms(1);
			}
		}
	}
	if (!put_bits(AW_SYSCTRL1, 0x08, 0x00) || !healthy("the waveforms loaded", false)) {
		return false;
	}
	printf("haptic: Android's waveforms are in the chip's RAM and read back as written (%u bytes, %llu ms)\n", size, (now_us() - began) / 1000);
	return true;
}

/* How many samples waveform W (1..11) has: 1 is none. */
static unsigned
waveform_samples(uint8_t waveform)
{
	const uint8_t *entry = waveforms + 5 + 4 * (waveform - 1);

	return (unsigned)(entry[2] << 8 | entry[3]) - (unsigned)(entry[0] << 8 | entry[1]) + 1;
}

/* ---- playing -------------------------------------------------------------------------------------------- */

static uint8_t staged_waveform, staged_gain;            /* what the registers are set for */

/* The registers for a waveform set beforehand, while the chip rests; the looped one in all eight places, 15 times each: 0.59 s. */
static bool
stage(uint8_t waveform, uint8_t gain)
{
	bool loop = waveform == LOOP_WAVEFORM;

	gain = gain < 1 ? 1 : gain > GAIN_MAX ? GAIN_MAX : gain;
	if (waveform != staged_waveform) {
		staged_waveform = 0;
		for (unsigned i = 0; i < 8; i++) {
			if (!put((uint8_t)(AW_WAVCFG1 + i), i == 0 || loop ? waveform : 0)) {
				return false;
			}
		}
		for (unsigned i = 0; i < 4; i++) {
			if (!put((uint8_t)(AW_WAVCFG9 + i), loop ? 0xee : 0x00)) {
				return false;
			}
		}
		staged_waveform = waveform;
		staged_gain = 0;
	}
	if (gain != staged_gain) {
		if (!put(AW_PLAYCFG2, gain)) {
			return false;
		}
		staged_gain = gain;
	}
	return true;
}

static bool playing;

static bool
go(void)
{
	playing = healthy("before playing", false) && poke(AW_PLAYCFG4, 1);
	return playing;
}

/* Stopped if it still plays; the chip goes into standby by itself, or is made to. */
static bool
rest(void)
{
	if (!poke(AW_PLAYCFG4, 2)) {
		return false;
	}
	if (!wait_quiet(now_us() + 100000)) {
		printf("haptic: it does not stop: standby forced\n");
		if (!put_bits(AW_SYSCTRL2, 0x40, 0x40) || !put_bits(AW_SYSCTRL2, 0x40, 0x00) || !wait_quiet(now_us() + 20000)) {
			give_up("it does not stop");
			return false;
		}
	}
	bool played = playing;
	playing = false;
	return healthy("after playing", played);
}

static bool
play_once(uint8_t waveform, uint8_t gain)
{
	uint32_t states = 0;
	uint64_t began;

	if (waveform_samples(waveform) == 1) {
		printf("haptic: waveform %u is empty in this phone's file: 1, 4, 7, 8 and 9 are not\n", waveform);
		return true;
	}
	if (!rest() || !stage(waveform, gain) || !go()) {
		return false;
	}
	began = now_us();
	for (;;) {
		uint8_t state = chip_state();
		uint64_t for_us = now_us() - began;

		if (broken) {
			return false;
		}
		states |= 1u << (state & 15);
		if ((state == 0 && for_us > 5000) || for_us > HAPTIC_MAX_MS * 1000) {
			printf("haptic: waveform %u at gain 0x%02x: %s after %llu ms (states seen, a bit each: 0x%x)\n", waveform, staged_gain,
			    state != 0 ? "STILL PLAYING, stopped" : states & 1u << RAM_GO ? "played" : "NOT SEEN PLAYING", for_us / 1000, states);
			return rest();
		}
		sleep_ms(1);
	}
}

/* ---- step 5: the motor for iPadOS ------------------------------------------------------------------------ */

#define SILENT_BELOW    512             /* of 32768: no larger is silence */
#define LOUD_ENOUGH     20000           /* strong tap ceiling */
#define MIN_TAP_SAMPLES 8               /* reject isolated spikes at the start of a feedback */
#define ACTIVE_US       30000           /* a write that was not silence counts for this long */
#define SETTLE_US       8000            /* a tap waits this long at most to hear how loud it is to be, */
#define SETTLE_FRAMES   256             /* ... or for so many frames */
#define TAP_US          60000           /* goes on for longer: a vibration */
#define LOOP_US         500000          /* the looped waveform may be over from here on */
#define FOLLOW_US       20000           /* how often a vibration's strength follows */
#define TOLD            24              /* so many taps and vibrations are told of */

static volatile uint64_t heard_us, quiet_us, onset_us;  /* the last write not silence, the last silent one, the waveform's first */
static volatile uint32_t heard_peak, onset_frames;      /* of the waveform since its onset */
static uint64_t onset_seen;                             /* the last onset a tap was played for */

/* From the audio server's I/O thread: never waits. */
void
zijin_haptic_play(const int16_t *samples, uint32_t count)
{
	uint32_t peak = 0, first = count, above = 0, before;
	uint64_t now = now_us();
	bool onset;

	if (!serving) {
		return;
	}
	for (uint32_t i = 0; i < count; i++) {
		uint32_t v = (uint32_t)(samples[i] < 0 ? -(int32_t)samples[i] : samples[i]);

		peak = v > peak ? v : peak;
		if (v > SILENT_BELOW) {
			if (above++ == 0) {
				first = i;
			}
		}
	}
	if (peak <= SILENT_BELOW) {
		bool ended = heard_us > quiet_us;

		quiet_us = now;
		if (ended) {
			thread_wakeup((event_t)&onset_us);
		}
		return;
	}
	onset = heard_us == 0 || quiet_us > heard_us || now - heard_us >= ACTIVE_US;
	if (onset && above < MIN_TAP_SAMPLES) {
		return;
	}
	before = onset ? 0 : onset_frames;
	if (onset) {
		heard_peak = 0;
	}
	onset_frames = before + count - (onset ? first : 0);
	heard_peak = peak > heard_peak ? peak : heard_peak;
	heard_us = now;
	if (onset) {
		onset_us = now;
	}
	if (onset || (before < SETTLE_FRAMES && onset_frames >= SETTLE_FRAMES)) {
		thread_wakeup((event_t)&onset_us);
	}
}

/* Crisp light feedback for iPhone UI micro-haptics: 25%..75% gain range instead of a 62.5%..100% floor. */
static uint8_t
gain_for(uint32_t peak)
{
	uint32_t low = GAIN_MAX / 4;
	uint32_t high = GAIN_MAX * 3 / 4;

	return (uint8_t)(peak >= LOUD_ENOUGH ? high : low + (high - low) * peak / LOUD_ENOUGH);
}

static void
serve(void)
{
	enum { WAITING, TAPPING, LOOPING, RESTING } state = WAITING;
	uint64_t since = 0, went = 0, followed = 0, rest_until = 0;
	unsigned taps = 0, loops = 0;

	lck_mtx_lock(&chip_lock);
	while (!broken) {
		uint64_t now = now_us(), onset = onset_us, heard = heard_us;
		uint32_t peak = heard_peak;
		/* (signed: a write may come between the two looks) */
		bool active = heard != 0 && (int64_t)(now - heard) < ACTIVE_US && quiet_us <= heard, told = taps + loops < TOLD;
		bool fresh = onset != onset_seen;

		/* A silent audio buffer inside the same 12 ms tick must not restart the motor. */
		if (state == TAPPING && fresh && (int64_t)(onset - since) < TICK_US) {
			onset_seen = onset;
		} else if ((state == WAITING || state == TAPPING) && fresh) {
			/* a waveform of iPadOS's has begun: a tap, once it is known how loud, or it is over */
			if (tap_gain || !active || peak >= LOUD_ENOUGH || onset_frames >= SETTLE_FRAMES || (int64_t)(now - onset) >= SETTLE_US) {
				if ((state == TAPPING && !rest()) || !stage(TICK_WAVEFORM, tap_gain ? (uint8_t)tap_gain : gain_for(peak)) || !go()) {
					break;
				}
				onset_seen = onset;
				since = now;
				state = TAPPING;
				taps++;
				if (told) {
					printf("haptic: tap %u: peak %u, waveform %u at gain 0x%02x, %llu us after its first sample\n", taps, peak, TICK_WAVEFORM,
					    staged_gain, now_us() - onset);
				}
			}
		} else if (state == TAPPING && now - since > TAP_US) {
			if (!rest()) {
				break;
			}
			state = WAITING;
			if (active) {
				if (!stage(LOOP_WAVEFORM, gain_for(peak)) || !go()) {
					break;
				}
				state = LOOPING;
				since = went = followed = now;
				heard_peak = 0;
				loops++;
				if (told) {
					printf("haptic: vibration %u: peak %u, gain 0x%02x\n", loops, peak, staged_gain);
				}
			}
		} else if (state == LOOPING && (!active || fresh || now - since > HAPTIC_MAX_MS * 1000)) {
			bool cut = now - since > HAPTIC_MAX_MS * 1000;

			if (!rest()) {
				break;
			}
			state = cut ? RESTING : WAITING;
			rest_until = now + HAPTIC_MAX_MS * 1000;
			if (told || cut) {
				printf("haptic: vibration %u: %s after %llu ms\n", loops, cut ? "CUT at the limit" : "over", (now - since) / 1000);
			}
		} else if (state == LOOPING) {
			if (now - went > LOOP_US && chip_state() == 0) {        /* it has played its count */
				if (!healthy("in a vibration", true) || !stage(LOOP_WAVEFORM, staged_gain) || !go()) {
					break;
				}
				went = now;
			}
			if (now - followed >= FOLLOW_US) {
				uint8_t gain = gain_for(peak);

				followed = now;
				heard_peak = 0;
				if (!healthy("in a vibration", true)) {
					break;
				}
				if (peak != 0 && (gain > staged_gain + 8 || gain + 8 < staged_gain) && !stage(LOOP_WAVEFORM, gain)) {
					break;
				}
			}
		} else if (state == RESTING && now >= rest_until) {
			state = WAITING;
			onset_seen = onset_us;          /* what came meanwhile is not made up for */
		}
		if (state == WAITING && onset_us == onset_seen && !stage(TICK_WAVEFORM, tap_gain ? (uint8_t)tap_gain : GAIN_MAX / 2)) {
			break;
		}
		lck_mtx_unlock(&chip_lock);
		if (state == WAITING && onset_us == onset_seen) {
			assert_wait((event_t)&onset_us, THREAD_UNINT);
			if (onset_us != onset_seen || broken) {
				(void)clear_wait(current_thread(), THREAD_AWAKENED);
			}
		} else {
			assert_wait_timeout((event_t)&onset_us, THREAD_UNINT, 3000, NSEC_PER_USEC);
		}
		(void)thread_block(THREAD_CONTINUE_NULL);
		lck_mtx_lock(&chip_lock);
	}
	serving = false;
	lck_mtx_unlock(&chip_lock);
	printf("haptic: iPadOS's motor is gone (%u taps, %u vibrations)\n", taps, loops);
}

static void
serve_thread(__unused void *parameter, __unused wait_result_t result)
{
	thread_set_thread_name(current_thread(), "zijin-haptic");
	serve();
	thread_terminate(current_thread());
}

/* ---- the start, and the USB log port ------------------------------------------------------------------- */

/* The steps up to `level' that are not done yet; the chip's lock is held. */
static void
climb(uint32_t level)
{
	if (tlmm == 0) {
		tlmm = ml_io_map_unmappable(TLMM_PHYS, TLMM_SIZE, VM_WIMG_IO); /* (ml_io_map() has 8 MB for everybody, and they are used up) */
	}
	if (level >= 1 && reached < 1) {
		show_pins();
		(void)chip_answers();
		reached = 1;
	}
	if (level >= 2 && reached < 2 && !broken && release_reset()) {
		reached = 2;
	}
	if (level >= 3 && reached == 2 && !broken && configure() && load_waveforms()) {
		reached = 3;
	}
	if (level == 4 && reached >= 3 && !broken) {
		uint32_t effect = 1;

		PE_parse_boot_argn("haptic_effect", &effect, sizeof(effect));
		(void)play_once(effect >= 1 && effect <= 10 ? (uint8_t)effect : 1, GAIN_MAX);
	}
	if (level >= 5 && reached >= 3 && !broken && !serving) {
		static bool published;
		thread_t thread;

		PE_parse_boot_argn("haptic_tap_gain", &tap_gain, sizeof(tap_gain));
		tap_gain = tap_gain > GAIN_MAX ? GAIN_MAX : tap_gain;
		chatty = false;
		if (rest() && kernel_thread_start(serve_thread, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
			serving = true;
			if (!published) {
				published = true;
				ZijinHapticStart();
			}
			printf("haptic: THE MOTOR PLAYS WHAT iPadOS PLAYS ON ITS ACTUATOR\n");
		}
	}
	printf("haptic: step %u%s\n", serving ? 5 : reached, broken ? ", given up" : "");
}

void
zijin_haptic_command(const char *arguments)
{
	uint32_t a, b = 0;
	char *end = NULL;

	while (*arguments == ' ') {
		arguments++;
	}
	if (*arguments >= '1' && *arguments <= '5') {
		lck_mtx_lock(&chip_lock);
		climb((uint32_t)(*arguments - '0'));
		lck_mtx_unlock(&chip_lock);
		return;
	}
	if (!strncmp(arguments, "scan", 4)) {
		lck_mtx_lock(&chip_lock);
		if (serving) {
			printf("haptic: scan: not while iPadOS has the motor\n");
		} else {
			climb(1);
			scan();
			chatty = true;
			broken = playing = false;       /* (the chip has been through its reset: the steps begin anew) */
			staged_waveform = 0;
			reached = 1;
		}
		lck_mtx_unlock(&chip_lock);
		return;
	}
	if (!strncmp(arguments, "sound ", 6)) {
		static int16_t samples[240];

		a = (uint32_t)strtoul(arguments + 6, &end, 0);
		b = *end ? (uint32_t)strtoul(end + 1, NULL, 0) : 10;
		for (unsigned i = 0; i < 240; i++) {
			samples[i] = (int16_t)(i / 40 % 2 ? -(int32_t)MIN(a, 32767) : (int32_t)MIN(a, 32767));
		}
		for (uint32_t ms = 0; ms < MIN(b, 5000u); ms += 5) {
			zijin_haptic_play(samples, 240);
			sleep_ms(5);
		}
		memset(samples, 0, sizeof(samples));
		zijin_haptic_play(samples, 240);
		return;
	}
	lck_mtx_lock(&chip_lock);
	if (!strcmp(arguments, "off")) {
		if (tlmm != 0) {
			give_up("asked to");
			thread_wakeup((event_t)&onset_us);
		}
	} else if (reached < 2 || broken) {
		printf("haptic: step %u%s\n", reached, broken ? ", given up" : "");
	} else if (!strcmp(arguments, "regs")) {
		show_registers();
	} else if (!strncmp(arguments, "play ", 5) && reached >= 3) {
		a = (uint32_t)strtoul(arguments + 5, &end, 0);
		b = *end ? (uint32_t)strtoul(end + 1, NULL, 0) : GAIN_MAX;
		if (a >= 1 && a <= 10) {
			(void)play_once((uint8_t)a, (uint8_t)MIN(b, GAIN_MAX));
		}
	}
	lck_mtx_unlock(&chip_lock);
}

static void
start_thread(void *parameter, __unused wait_result_t result)
{
	lck_mtx_lock(&chip_lock);
	climb((uint32_t)(uintptr_t)parameter);
	lck_mtx_unlock(&chip_lock);
	thread_terminate(current_thread());
}

static void
start_haptic(__unused const void *argument)
{
	uint32_t level = 0;
	thread_t thread;

	if (PE_parse_boot_argn("haptic", &level, sizeof(level)) && level >= 1 && level <= 5 &&
	    kernel_thread_start(start_thread, (void *)(uintptr_t)level, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}

STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_haptic, 0);
