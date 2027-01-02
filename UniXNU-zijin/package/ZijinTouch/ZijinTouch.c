// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * The touch chip of the Civi 1S: a Synaptics S3908P (TCM protocol) on the pins of QUP1 SE5, moved from the hackios driver
 * that ran on this phone. The serial engine's FIFO is disabled by the firmware, so the pins are driven by hand (2 MHz).
 * Supplies: ldoc7 3.2 V, then ldoc2 1.8 V, through RPMh. A thread looks at the interrupt pin's edge latch; every report
 * goes to ZijinTouchHid.cpp. Boot-args: zijin-touch=1 turns it on, touch_spi_khz=N the bus clock.
 */
#include <kern/clock.h>
#include <kern/startup.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/param.h>
#include <sys/systm.h>
#include "ZijinTouch.h"

extern void thread_set_thread_name(thread_t thread, const char *name);

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern vm_offset_t ml_io_map_wcomb(vm_offset_t phys_addr, vm_size_t size);
extern kern_return_t thread_terminate(thread_t thread);
extern boolean_t pmap_valid_page(ppnum_t pn);

static vm_offset_t tlmm, rsc, cmd_db;
static uint32_t max_x, max_y;

static inline uint32_t
rd(vm_offset_t address)
{
	return *(volatile uint32_t *)address;
}

static inline void
wr(vm_offset_t address, uint32_t value)
{
	*(volatile uint32_t *)address = value;
}

static void
sleep_us(uint32_t us)
{
	delay_for_interval(us, NSEC_PER_USEC);
}

static void
sleep_ms(uint32_t ms)
{
	delay_for_interval(ms, NSEC_PER_MSEC);
}

static inline uint32_t
le16(const uint8_t *p)
{
	return p[0] | (uint32_t)p[1] << 8;
}

static inline uint32_t
le32(const uint8_t *p)
{
	return le16(p) | le16(p + 2) << 16;
}

/* ---- pins (TLMM) */

#define TLMM_PHYS               0x0f100000UL
#define TLMM_SIZE               0x100000UL
#define GPIO_CFG(n)             (tlmm + 0x1000UL * (n))         /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              (tlmm + 0x1000UL * (n) + 4)     /* bit 0 in, bit 1 out */
#define GPIO_INTR_CFG(n)        (tlmm + 0x1000UL * (n) + 8)     /* bit 0 enable, 1 polarity, [3:2] detection, 4 latch edges */
#define GPIO_INTR_STATUS(n)     (tlmm + 0x1000UL * (n) + 0xc)
#define PULL_NONE               0

#define PIN_MISO                52
#define PIN_MOSI                53
#define PIN_CLK                 54
#define PIN_CS                  55
#define PIN_INT                 81      /* low = the chip has a report */
#define PIN_RESET               105     /* low = in reset */

static void
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	wr(GPIO_CFG(pin), pull | function << 2 | (ma / 2 - 1) << 6 | (output ? 1u << 9 : 0));
}

static void
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static bool
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

static void
gpio_output(unsigned pin, bool high, unsigned pull, unsigned ma)
{
	gpio_set(pin, high);            /* the level first, so that the pin never drives the wrong one */
	gpio_configure(pin, 0, pull, ma, true);
}

/* ---- supplies (RPMh) */

#define CMD_DB_PHYS             0x80860000UL
#define CMD_DB_SIZE             0x20000UL
#define RSC_PHYS                0x18220000UL    /* the application processor's "DRV 2" */
#define RSC_SIZE                0x10000UL
#define TCS(reg)                (rsc + 0xd00 + (reg))           /* command slot set 0, an "active" one */
#define TCS_IRQ_ENABLE          0x00
#define TCS_IRQ_STATUS          0x04
#define TCS_IRQ_CLEAR           0x08
#define TCS_WAIT_FOR_COMPLETION 0x10
#define TCS_CONTROL             0x14
#define TCS_CONTROL_ENABLE      (1u << 16)
#define TCS_CONTROL_TRIGGER     (1u << 24)
#define TCS_STATUS              0x18            /* 0 while busy */
#define TCS_CMD_ENABLE          0x1c
#define TCS_CMD_MSGID(n)        (0x30 + 20 * (n))
#define TCS_CMD_ADDR(n)         (0x34 + 20 * (n))
#define TCS_CMD_DATA(n)         (0x38 + 20 * (n))
#define MSGID_WRITE_4_BYTES     0x10008
#define MSGID_RESPONSE          0x100

#define VRM_VOLTAGE             0               /* a regulator's registers, from its address: millivolts */
#define VRM_ENABLE              4
#define VRM_MODE                8
#define VRM_MODE_LDO_HPM        7

struct cmd_db_slave {
	uint16_t id, header_offset, data_offset, count, version, reserved[3];
};
struct cmd_db_header {
	uint32_t version;
	uint8_t magic[4];
	struct cmd_db_slave slave[8];
	uint32_t checksum, reserved;
	uint8_t data[];
};
struct cmd_db_entry {
	char id[8];
	uint32_t priority[2];
	uint32_t address;
	uint16_t length, offset;
};

/* The RPMh address of a resource by its name in the command database the boot loader left; 0 = none. */
static uint32_t
rpmh_address(const char *name)
{
	const struct cmd_db_header *db = (const struct cmd_db_header *)cmd_db;
	char id[8] = { 0 };

	if (!db) {
		return 0;
	}
	if (db->magic[0] != 0xdb || db->magic[1] != 0x30 || db->magic[2] != 0x03 || db->magic[3] != 0x0c) {
		printf("touch: no command database (magic %02x %02x %02x %02x)\n", db->magic[0], db->magic[1], db->magic[2],
		    db->magic[3]);
		return 0;
	}
	strlcpy(id, name, sizeof(id));
	for (unsigned s = 0; s < 8; s++) {
		const struct cmd_db_slave *slave = &db->slave[s];
		const struct cmd_db_entry *entry = (const struct cmd_db_entry *)(db->data + slave->header_offset);

		if (slave->id == 0 || slave->count > 512) {
			continue;
		}
		for (unsigned i = 0; i < slave->count; i++) {
			if (memcmp(entry[i].id, id, sizeof(id)) == 0) {
				return entry[i].address;
			}
		}
	}
	return 0;
}

static bool
rpmh_wait(uint32_t reg, uint32_t mask, uint32_t value, const char *what)
{
	for (int i = 0; i < 2000; i++) {
		if ((rd(TCS(reg)) & mask) == value) {
			return true;
		}
		sleep_us(100);
	}
	printf("touch: RPMh: timeout waiting for %s (register %#x = %#x)\n", what, reg, rd(TCS(reg)));
	return false;
}

/* Send up to three register writes to RPMh and wait until they are done. */
static bool
rpmh_write(const uint32_t *address, const uint32_t *data, unsigned count)
{
	uint32_t irq_enable = rd(TCS(TCS_IRQ_ENABLE));
	bool done;

	/* the slot set must be idle, and switched off the way the hardware wants it: trigger, then enable */
	for (int i = 0; rd(TCS(TCS_STATUS)) == 0; i++) {
		if (i > 2000) {
			printf("touch: RPMh: the command slots stay busy\n");
			return false;
		}
		sleep_us(100);
	}
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	for (unsigned i = 0; i < count; i++) {
		wr(TCS(TCS_CMD_MSGID(i)), MSGID_WRITE_4_BYTES | MSGID_RESPONSE);
		wr(TCS(TCS_CMD_ADDR(i)), address[i]);
		wr(TCS(TCS_CMD_DATA(i)), data[i]);
	}
	wr(TCS(TCS_WAIT_FOR_COMPLETION), (1u << count) - 1);
	wr(TCS(TCS_CMD_ENABLE), (1u << count) - 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable | 1);        /* the status bit follows the enable; the interrupt itself stays masked */
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CONTROL), TCS_CONTROL_ENABLE | TCS_CONTROL_TRIGGER);

	done = rpmh_wait(TCS_IRQ_STATUS, 1, 1, "the request");
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_TRIGGER);
	wr(TCS(TCS_CONTROL), rd(TCS(TCS_CONTROL)) & ~TCS_CONTROL_ENABLE);
	wr(TCS(TCS_CMD_ENABLE), 0);
	wr(TCS(TCS_WAIT_FOR_COMPLETION), 0);
	wr(TCS(TCS_IRQ_CLEAR), 1);
	wr(TCS(TCS_IRQ_ENABLE), irq_enable);
	return done;
}

static bool
touch_supply_on(const char *name, uint32_t millivolts)
{
	uint32_t base = rpmh_address(name);
	uint32_t address[3] = { base + VRM_VOLTAGE, base + VRM_ENABLE, base + VRM_MODE };
	uint32_t data[3] = { millivolts, 1, VRM_MODE_LDO_HPM };

	/* addresses of regulators ("VRM") have 4 in bits 19:16; anything else is not what we are looking for */
	if (base == 0 || (base >> 16 & 0xf) != 4) {
		printf("touch: RPMh: no regulator %s (address %#x)\n", name, base);
		return false;
	}
	printf("touch: RPMh: %s is at %#x; slot status %#x, control %#x, irq enable %#x status %#x\n", name, base,
	    rd(TCS(TCS_STATUS)), rd(TCS(TCS_CONTROL)), rd(TCS(TCS_IRQ_ENABLE)), rd(TCS(TCS_IRQ_STATUS)));
	if (!rpmh_write(address, data, 3)) {
		return false;
	}
	printf("touch: %s supply on (%u mV)\n", name, millivolts);
	return true;
}

/* ---- SPI by hand */

/* The clock is timed on the system counter; every edge is read back before its half period starts. */
static uint64_t bitbang_half, bitbang_gap;

static void
bitbang_wait(uint64_t ticks)
{
	uint64_t until = mach_absolute_time() + ticks;

	while (mach_absolute_time() < until) {
	}
}

static void
bitbang_edge(unsigned pin, bool high)
{
	gpio_set(pin, high);
	(void)gpio_get(pin);
	bitbang_wait(bitbang_half);
}

static void
bitbang_init(void)
{
	uint32_t khz = 2000;

	PE_parse_boot_argn("touch_spi_khz", &khz, sizeof(khz));
	if (khz < 100 || khz > 5000) {
		khz = 2000;
	}
	/* (+1: the wait starts somewhere inside a tick of the counter) */
	nanoseconds_to_absolutetime(500000 / khz, &bitbang_half);
	bitbang_half++;
	nanoseconds_to_absolutetime(20 * NSEC_PER_USEC, &bitbang_gap);
	gpio_output(PIN_CS, true, PULL_NONE, 6);
	gpio_output(PIN_CLK, false, PULL_NONE, 6);
	gpio_output(PIN_MOSI, false, PULL_NONE, 6);
	gpio_configure(PIN_MISO, 0, PULL_NONE, 2, false);
}

static bool
bitbang_transfer(const uint8_t *tx, uint8_t *rx, uint32_t length)
{
	bitbang_edge(PIN_CS, false);
	for (uint32_t i = 0; i < length; i++) {
		uint8_t out = tx ? tx[i] : 0, in = 0;

		for (int bit = 7; bit >= 0; bit--) {
			bitbang_edge(PIN_MOSI, out >> bit & 1);
			bitbang_edge(PIN_CLK, true);
			in = (uint8_t)(in << 1 | gpio_get(PIN_MISO));
			gpio_set(PIN_CLK, false);
		}
		if (rx) {
			rx[i] = in;
		}
	}
	bitbang_wait(bitbang_half);
	gpio_set(PIN_CS, true);
	(void)gpio_get(PIN_CS);
	bitbang_wait(bitbang_gap);
	return true;
}

/* ---- Synaptics S3908P, TCM protocol: messages start with a5, a code and a length; reads clock out ff.
 * Protocol and report layout: Xiaomi zijin-s-oss, drivers/input/touchscreen/synaptics_touch. Nothing is ever flashed. */

#define SYNA_LIMIT 1024
static uint8_t syna_data[SYNA_LIMIT], syna_tx[256], syna_chunk[256];
static uint32_t syna_length, syna_write_size = 256;

static bool
syna_read(uint8_t *data, uint32_t length)
{
	memset(syna_tx, 0xff, length);
	return bitbang_transfer(syna_tx, data, length);
}

/* The first read has a four-byte header; further reads start with a5 03. */
static int
syna_message(void)
{
	static unsigned bad, shown;
	uint32_t whole, at;
	syna_length = 0;
	if (!syna_read(syna_data, 9)) {
		return -1;
	}
	if (syna_data[0] != 0xa5) {
		if (bad++ < 8) {
			printf("touch: no TCM header: %02x %02x %02x %02x, irq %u\n",
			    syna_data[0], syna_data[1], syna_data[2], syna_data[3], gpio_get(PIN_INT));
		}
		return -1;
	}
	int code = syna_data[1];
	if (shown++ < 6) {
		printf("touch: header %02x %02x %02x %02x, data %02x %02x %02x %02x %02x, irq %u\n",
		    syna_data[0], syna_data[1], syna_data[2], syna_data[3], syna_data[4], syna_data[5],
		    syna_data[6], syna_data[7], syna_data[8], gpio_get(PIN_INT));
	}
	if (code == 0 || code == 2 || code == 3 || code == 0xff) {
		return 0;
	}
	syna_length = le16(syna_data + 2);
	whole = 4 + syna_length + 1;
	if (whole > sizeof(syna_data)) {
		printf("touch: oversized message %u\n", syna_length);
		return -1;
	}
	for (at = 9; at < whole;) {
		uint32_t count = MIN(whole - at, 254u);
		if (count == 1) {
			syna_data[at++] = 0x5a;
			continue;
		}
		if (!syna_read(syna_chunk, count + 2) || syna_chunk[0] != 0xa5 || syna_chunk[1] != 3) {
			return -1;
		}
		memcpy(syna_data + at, syna_chunk + 2, count);
		at += count;
	}
	return syna_data[whole - 1] == 0x5a ? code : -1;
}

static bool
syna_command(uint8_t command, const uint8_t *payload, uint32_t size, int expected)
{
	uint8_t body[SYNA_LIMIT];
	uint32_t sent = 0, whole = size + 2;
	if (whole > sizeof(body) || syna_write_size < 4) {
		return false;
	}
	body[0] = (uint8_t)size;
	body[1] = (uint8_t)(size >> 8);
	if (size) {
		memcpy(body + 2, payload, size);
	}
	while (sent < whole) {
		uint32_t count = MIN(whole - sent, syna_write_size - 1);
		syna_tx[0] = sent == 0 ? command : 1;       /* CONTINUE_WRITE */
		memcpy(syna_tx + 1, body + sent, count);
		if (!bitbang_transfer(syna_tx, NULL, count + 1)) {
			return false;
		}
		sent += count;
		if (sent < whole) {
			sleep_us(500);
		}
	}
	for (unsigned i = 0; i < 200; i++) {
		sleep_ms(5);
		if (gpio_get(PIN_INT) && i % 10) {
			continue;
		}
		int code = syna_message();
		if (code == expected || (command == 0x02 && code == 1 && syna_length >= 24)) {
			return true;
		}
		if (code > 1 && code < 0x10) {
			printf("touch: command %#x rejected: %#x\n", command, code);
			return false;
		}
	}
	printf("touch: command %#x response timed out\n", command);
	return false;
}

static bool
synaptics_probe(void)
{
	int code = 0;
	gpio_set(PIN_RESET, false);
	sleep_ms(10);
	gpio_set(PIN_RESET, true);
	sleep_ms(200);
	for (unsigned i = 0; i < 20; i++) {
		code = syna_message();
		if (code == 0x10) {
			break;
		}
		sleep_ms(10);
	}
	if (code != 0x10 || syna_length < 24) {
		if (!syna_command(0x02, NULL, 0, 0x10) || syna_length < 24) {
			return false;
		}
	}
	const uint8_t *id = syna_data + 4;
	printf("touch: part %.16s, firmware mode %#x, build %u, maximum write %u\n",
	    (const char *)(id + 2), id[1], le32(id + 18), le16(id + 22));
	if (id[1] != 1) {
		printf("touch: application firmware is not running; no firmware flash attempted\n");
		return false;
	}
	syna_write_size = MIN((uint32_t)le16(id + 22), 256u);
	if (syna_write_size == 0) {
		syna_write_size = 256;
	}
	for (unsigned i = 0; i < 10; i++) {
		if (!syna_command(0x20, NULL, 0, 1) || syna_length < 38) {
			return false;
		}
		if (le16(syna_data + 6) == 0) {      /* application status */
			break;
		}
		sleep_ms(100);
	}
	const uint8_t *app = syna_data + 4;
	uint32_t config_size = le16(app + 12);
	max_x = le16(app + 32);
	max_y = le16(app + 34);
	printf("touch: app status %u, range %u x %u, %u objects, report configuration %u bytes\n",
	    le16(app + 2), max_x, max_y, le16(app + 36), config_size);
	if (le16(app + 2) != 0 || !max_x || !max_y || config_size < 12 || config_size > 512) {
		return false;
	}
	/* Volatile: each active contact is {index:4, classification:4, x:16, y:16}, little endian. */
	uint8_t config[512] = { 1, 6, 4, 7, 4, 8, 16, 9, 16, 3, 0 };
	uint8_t report_id = 0x11;
	if (!syna_command(0x26, config, config_size, 1) || !syna_command(0x05, &report_id, 1, 1)) {
		return false;
	}
	printf("touch: volatile touch report layout enabled\n");
	return true;
}

/* The fingers of one report; false when the message was something else. */
static bool
touch_report(struct ZijinTouchFrame *frame)
{
	if (syna_message() != 0x11 || syna_length % 5 || syna_length > ZIJIN_TOUCH_CONTACTS * 5) {
		return false;
	}
	bzero(frame, sizeof(*frame));
	for (uint32_t at = 0; at < syna_length; at += 5) {
		const uint8_t *p = syna_data + 4 + at;
		uint32_t id = p[0] & 15, classification = p[0] >> 4;

		if (id >= ZIJIN_TOUCH_CONTACTS || (classification != 1 && classification != 2)) {
			continue;       /* neither a finger nor a gloved one */
		}
		frame->active |= 1u << id;
		frame->x[id] = (uint16_t)(MIN(le16(p + 1), max_x) * 32767 / max_x);
		frame->y[id] = (uint16_t)(MIN(le16(p + 3), max_y) * 32767 / max_y);
	}
	return true;
}

static bool
bring_up(void)
{
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	gpio_configure(PIN_INT, 0, PULL_NONE, 2, false);
	/* the vendor's order: the analog supply, 3 ms, the I/O supply. A supply that cannot be asked for may still be on. */
	(void)touch_supply_on("ldoc7", 3200);
	sleep_ms(3);
	(void)touch_supply_on("ldoc2", 1800);
	sleep_ms(50);
	for (int attempt = 0; attempt < 3; attempt++) {
		bitbang_init();
		if (synaptics_probe()) {
			return true;
		}
	}
	return false;
}

static bool
touch_rests(void)
{
	extern bool zijin_display_lit(void);
	extern bool zijin_resting(void);
	return zijin_resting() && !zijin_display_lit();
}

static void
touch_thread(__unused void *parameter, __unused wait_result_t result)
{
	struct ZijinTouchFrame frame;
	unsigned idle = 0, hot = 0, shown = 0;
	uint16_t before = 0;

	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	rsc = ml_io_map(RSC_PHYS, RSC_SIZE);
	if (!pmap_valid_page(atop(CMD_DB_PHYS))) {      /* reserved on the phone; in the emulator it is the kernel's own memory */
		cmd_db = ml_io_map_wcomb(CMD_DB_PHYS, CMD_DB_SIZE);     /* memory, not registers: no alignment rules */
	}
	if (!bring_up() || !zijin_touch_hid_start()) {
		printf("touch: no touch screen\n");
		thread_terminate(current_thread());
		return;
	}
	/* the chip only pulses its interrupt line: the pin latches the falling edges, the interrupt itself stays off */
	wr(GPIO_INTR_CFG(PIN_INT), (rd(GPIO_INTR_CFG(PIN_INT)) & ~0xdu) | 2u << 2 | 1u << 1 | 1u << 4);
	wr(GPIO_INTR_STATUS(PIN_INT), 0);
	printf("touch: ready\n");
	thread_set_thread_name(current_thread(), "zijin-touch");
	for (;;) {
		/* With the display off the chip sleeps too (it scans the glass 240 times a second otherwise); one that does not wake is started anew. */
		if (touch_rests() && syna_command(0x2c, NULL, 0, 1)) {
			while (touch_rests()) {
				zijin_pause(8000, 1000);
			}
			if (!syna_command(0x2d, NULL, 0, 1)) {
				printf("touch: the chip does not wake: started anew: %u\n", synaptics_probe());
			}
			wr(GPIO_INTR_STATUS(PIN_INT), 0);
			bzero(&frame, sizeof(frame));
			if (before != 0) {
				before = 0;
				zijin_touch_hid_frame(&frame);
			}
		}
		bool latched = rd(GPIO_INTR_STATUS(PIN_INT)) & 1;

		if (latched) {
			wr(GPIO_INTR_STATUS(PIN_INT), 0);
		}
		if (latched || !gpio_get(PIN_INT) || ++idle >= 40) {    /* keep the fallback SPI read at the old cadence */
			idle = 0;
			if (touch_report(&frame)) {
				hot = 100;
				if (frame.active != before && shown < 40) {
					shown++;
					printf("touch: contacts %#x, first at %u, %u\n", frame.active, frame.x[0], frame.y[0]);
				}
				before = frame.active;
				zijin_touch_hid_frame(&frame);
			}
		}
		if (hot) {
			hot--;
		}
		/* One 240 Hz scan between idle checks, four checks per scan during a gesture. */
		zijin_pause(hot ? 1000 : 4000, 250);
	}
}

static void
start_touch(__unused const void *argument)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (PE_parse_boot_argn("zijin-touch", &enabled, sizeof(enabled)) && enabled == 1 &&
	    kernel_thread_start(touch_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	}
}
STARTUP_ARG(EARLY_BOOT, STARTUP_RANK_LAST, start_touch, 0);
