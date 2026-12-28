/*
 * The sensor hub (Qualcomm's SSC, "Snapdragon Sensor Core") on the audio DSP: QMI service 400 on its router, protobuf inside.
 * From hakiOS's drivers/board/ssc.c, kept to the accelerometer and the hub's own orientation detector:
 *   Control 0x20      in:  0x01 the request, bytes with a 16-bit count; 0x10 the report type (1: large)
 *                     out: the result (0x02), the hub's answer (0x11)
 *   Report 0x21/0x22  0x02 the events, bytes with a 16-bit count
 *   request   1 the sensor's id {1 low, 2 high: fixed64}, 2 the message id (fixed32), 3 who asks {1 processor: 1, 2 suspend mode: 0},
 *             4 the body {2 the message's own bytes}
 *   events    1 the sensor's id, 2 each event {1 message id (fixed32), 2 the hub's time (fixed64), 3 its bytes}
 * The lookup sensor (its id fixed) finds the others by data type. The accelerometer: message 513 {1 the rate}, events 1025 {1 each
 * value, a float, m/s2, Android's axes, +9.8 on what points up}. "device_orient": message 514, an event 776 {1: 0 upright, 1 turned
 * 90 degrees anticlockwise, 2 upside down, 3 clockwise} at the start and at every change, nothing in between: the DSP does the work
 * and we sleep. No floating point in the kernel: floats are handled as their bits.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/board/motion.h>
#include <sys/board/qrtr.h>
#include "ZijinSensors.h"

extern kern_return_t thread_terminate(thread_t thread);
void zijin_sensors_rpc_state(char *text, size_t room);

#define QMI_SSC                 400u
#define SSC_CONTROL             0x20u
#define SSC_REPORT_SMALL        0x21u
#define SSC_REPORT_LARGE        0x22u
#define LOOKUP_ID               0xababababababababull   /* the lookup sensor's id, low and high alike */
#define MSG_ATTRIBUTES          1u
#define MSG_DISABLE             10u
#define MSG_LOOKUP              512u
#define MSG_STREAM              513u
#define MSG_ON_CHANGE           514u
#define EVENT_ATTRIBUTES        128u
#define EVENT_STATE             768u            /* the lookup's answer; from a sensor: the stream as it runs */
#define EVENT_ORIENT_OLD        769u            /* (device_orient's on other phones' hubs) */
#define EVENT_ORIENT            776u
#define EVENT_SAMPLE            1025u
#define RATE_5_HZ               0x40a00000u     /* 5.0f; the chip's own lowest is 26 Hz, the hub may give that */
#define HOLD_MS                 250             /* how long the samples must show an orientation */

static LCK_GRP_DECLARE(hub_group, "zijin-sensors");
static LCK_MTX_DECLARE(hub_lock, &hub_group);

enum { ACCEL, ORIENT, NEEDED, GYRO = NEEDED, MAG, LIGHT, PROXIMITY, KINDS };
static const char *const types[KINDS] = {
	[ACCEL] = "accel", [ORIENT] = "device_orient", [GYRO] = "gyro", [MAG] = "mag", [LIGHT] = "ambient_light", [PROXIMITY] = "proximity",
};

static struct {
	const struct hakios_qrtr_ops *transport;
	struct hakios_qrtr_port *port;
	uint32_t node, stage;
	volatile uint32_t peer;         /* the hub's port; 0: not there */
	uint16_t transaction;
	volatile bool wanted, runs;
	struct {
		uint64_t low, high;
		volatile bool found;
		bool on;
		uint32_t events;
	} sensor[KINDS];
	uint32_t refused;
	volatile uint32_t orientation;  /* a UIDeviceOrientation: what the streams last said */
	uint32_t shown;                 /* the samples': the orientation they show, and since when */
	uint64_t shown_since;
} hub;

static uint64_t
now_ms(void)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns / 1000000;
}

/* A float's bits as thousandths. */
static int32_t
milli(uint32_t bits)
{
	int shift = (int)(bits >> 23 & 0xff) - 127 - 23;
	uint64_t mantissa = ((bits & 0x7fffff) | 0x800000) * 1000ull;
	int64_t value = shift < -40 ? 0 : shift < 0 ? (int64_t)(mantissa >> -shift) : shift < 8 ? (int64_t)(mantissa << shift) : INT32_MAX;

	value = MIN(value, INT32_MAX);
	return (int32_t)(bits >> 31 ? -value : value);
}

/* ---- protobuf, as much of it as the hub's messages use ------------------------------------------------- */

struct pb {
	uint8_t at[160];
	size_t length;
};

static void
pb_varint(struct pb *p, uint64_t v)
{
	do {
		if (p->length < sizeof(p->at)) {
			p->at[p->length++] = (uint8_t)((v & 0x7f) | (v > 0x7f ? 0x80 : 0));
		}
		v >>= 7;
	} while (v != 0);
}

static void
pb_number(struct pb *p, unsigned field, uint64_t v)
{
	pb_varint(p, field << 3);
	pb_varint(p, v);
}

static void
pb_raw(struct pb *p, const void *data, size_t n)
{
	n = MIN(n, sizeof(p->at) - p->length);
	memcpy(p->at + p->length, data, n);
	p->length += n;
}

static void
pb_fixed32(struct pb *p, unsigned field, uint32_t v)
{
	pb_varint(p, field << 3 | 5);
	pb_raw(p, &v, 4);
}

static void
pb_fixed64(struct pb *p, unsigned field, uint64_t v)
{
	pb_varint(p, field << 3 | 1);
	pb_raw(p, &v, 8);
}

static void
pb_bytes(struct pb *p, unsigned field, const void *data, size_t n)
{
	pb_varint(p, field << 3 | 2);
	pb_varint(p, n);
	pb_raw(p, data, n);
}

struct pr {
	const uint8_t *at, *end;
	/* the field read last */
	unsigned field, wire;
	uint64_t value;                 /* its number (wire types 0, 1, 5) or its length (2) */
	const uint8_t *data;            /* its bytes (2) */
};

static bool
pr_varint(struct pr *r, uint64_t *v)
{
	*v = 0;
	for (unsigned shift = 0; shift < 64 && r->at < r->end; shift += 7) {
		uint8_t b = *r->at++;

		*v |= (uint64_t)(b & 0x7f) << shift;
		if ((b & 0x80) == 0) {
			return true;
		}
	}
	return false;
}

/* The next field; false at the end, or if broken. */
static bool
pr_next(struct pr *r)
{
	uint64_t key;
	unsigned bytes;

	if (r->at >= r->end || !pr_varint(r, &key)) {
		return false;
	}
	r->field = (unsigned)(key >> 3);
	r->wire = (unsigned)(key & 7);
	r->value = 0;
	r->data = NULL;
	switch (r->wire) {
	case 0:
		return pr_varint(r, &r->value);
	case 1:
	case 5:
		bytes = r->wire == 1 ? 8 : 4;
		if ((size_t)(r->end - r->at) < bytes) {
			return false;
		}
		memcpy(&r->value, r->at, bytes);
		r->at += bytes;
		return true;
	case 2:
		if (!pr_varint(r, &r->value) || r->value > (uint64_t)(r->end - r->at)) {
			return false;
		}
		r->data = r->at;
		r->at += r->value;
		return true;
	default:
		return false;
	}
}

static struct pr
pr_of(const uint8_t *data, uint64_t length)
{
	return (struct pr){ .at = data, .end = data + length };
}

/* An id message {1 low, 2 high}. */
static bool
pr_id(const uint8_t *data, uint64_t length, uint64_t *low, uint64_t *high)
{
	struct pr r = pr_of(data, length);
	unsigned seen = 0;

	while (pr_next(&r)) {
		if (r.wire == 1 && (r.field == 1 || r.field == 2)) {
			*(r.field == 1 ? low : high) = r.value;
			seen |= r.field;
		}
	}
	return seen == 3;
}

/* ---- requests ------------------------------------------------------------------------------------------ */

static int
request(uint64_t low, uint64_t high, uint32_t message, const struct pb *body)
{
	struct pb id = { .length = 0 }, who = { .length = 0 }, wrapped = { .length = 0 }, all = { .length = 0 };
	uint8_t frame[7 + 5 + sizeof(all.at) + 4];
	size_t n = 7;

	if (hub.peer == 0) {
		return ENXIO;
	}
	pb_fixed64(&id, 1, low);
	pb_fixed64(&id, 2, high);
	pb_number(&who, 1, 1);
	pb_number(&who, 2, 0);
	if (body != NULL) {
		pb_bytes(&wrapped, 2, body->at, body->length);
	}
	pb_bytes(&all, 1, id.at, id.length);
	pb_fixed32(&all, 2, message);
	pb_bytes(&all, 3, who.at, who.length);
	pb_bytes(&all, 4, wrapped.at, wrapped.length);
	/* the QMI frame: request, transaction, message, length; TLV 0x01: the bytes with a 16-bit count; TLV 0x10: large reports */
	frame[n++] = 0x01;
	frame[n++] = (uint8_t)(all.length + 2);
	frame[n++] = 0;
	frame[n++] = (uint8_t)all.length;
	frame[n++] = 0;
	memcpy(frame + n, all.at, all.length);
	n += all.length;
	frame[n++] = 0x10;
	frame[n++] = 1;
	frame[n++] = 0;
	frame[n++] = 1;
	hub.transaction = hub.transaction == 0xffff ? 1 : hub.transaction + 1;
	frame[0] = 0;
	frame[1] = (uint8_t)hub.transaction;
	frame[2] = (uint8_t)(hub.transaction >> 8);
	frame[3] = SSC_CONTROL;
	frame[4] = 0;
	frame[5] = (uint8_t)(n - 7);
	frame[6] = 0;
	return hub.transport->send(hub.port, hub.node, hub.peer, frame, n);
}

/* ---- what the hub sends (from the DSP link's thread) ---------------------------------------------------- */

static void
orientation_is(uint32_t orientation, const char *who)
{
	static const char *const names[] = { "unknown", "portrait", "upside down", "landscape left", "landscape right", "face up", "face down" };

	if (orientation != hub.orientation) {
		printf("sensors: orientation %u, %s (%s)\n", orientation, names[orientation], who);
		lck_mtx_lock(&hub_lock);
		hub.orientation = orientation;
		wakeup(&hub);
		lck_mtx_unlock(&hub_lock);
	}
}

/* The lookup's answer {1 the type, 2 the ids}. */
static void
lookup_event(const uint8_t *data, uint64_t length)
{
	struct pr r = pr_of(data, length);
	const uint8_t *type = NULL;
	uint64_t low = 0, high = 0, type_length = 0;
	unsigned ids = 0;

	while (pr_next(&r)) {
		if (r.field == 1 && r.wire == 2) {
			type = r.data;
			type_length = r.value;
		} else if (r.field == 2 && r.wire == 2 && pr_id(r.data, r.value, &low, &high)) {
			ids++;
		}
	}
	for (unsigned s = 0; s < KINDS && type != NULL && ids != 0; s++) {
		if (strlen(types[s]) == type_length && memcmp(types[s], type, type_length) == 0 && !hub.sensor[s].found) {
			printf("sensors: the hub has \"%s\" (%u): id %#llx %#llx\n", types[s], ids, low, high);
			lck_mtx_lock(&hub_lock);
			hub.sensor[s].low = low;
			hub.sensor[s].high = high;
			hub.sensor[s].found = true;
			wakeup(&hub);
			lck_mtx_unlock(&hub_lock);
		}
	}
}

/* Attributes {1 each: {1 id, 2 values {1 each: {2 a string}}}}: 0 is the name, 1 the vendor. */
static void
attributes_event(unsigned s, const uint8_t *data, uint64_t length)
{
	struct pr r = pr_of(data, length);
	char text[2][32] = { "", "" };

	while (pr_next(&r)) {
		struct pr a = pr_of(r.data, r.wire == 2 ? r.value : 0);
		uint64_t id = ~0ull;

		while (pr_next(&a)) {
			struct pr v = pr_of(a.data, a.wire == 2 ? a.value : 0);

			if (a.field == 1 && a.wire == 0) {
				id = a.value;
			}
			while (id < 2 && pr_next(&v)) {
				struct pr t = pr_of(v.data, v.wire == 2 ? v.value : 0);

				while (pr_next(&t)) {
					if (t.field == 2 && t.wire == 2) {
						uint64_t n = MIN(t.value, sizeof(text[0]) - 1);

						memcpy(text[id], t.data, n);
						text[id][n] = 0;
					}
				}
			}
		}
	}
	printf("sensors: \"%s\" is \"%s\" of \"%s\"\n", types[s], text[0], text[1]);
}

/* A sample of the accelerometer {1 each value: a float, one by one or packed}. */
static void
sample_event(const uint8_t *data, uint64_t length)
{
	struct pr r = pr_of(data, length);
	uint32_t bits[3] = { 0, 0, 0 }, shown;
	int32_t x, y, z, ax, ay, az;
	unsigned k = 0;
	uint64_t now = now_ms();

	while (pr_next(&r)) {
		if (r.field == 1 && r.wire == 5 && k < 3) {
			bits[k++] = (uint32_t)r.value;
		} else if (r.field == 1 && r.wire == 2) {
			for (uint64_t i = 0; i + 4 <= r.value && k < 3; i += 4) {
				memcpy(&bits[k++], r.data + i, 4);
			}
		}
	}
	if (k < 3) {
		return;
	}
	x = milli(bits[0]);
	y = milli(bits[1]);
	z = milli(bits[2]);
	if (hub.stage == 2 && hub.sensor[ACCEL].events % 64 == 1) {
		printf("sensors: accelerometer, sample %u: %d %d %d mm/s2\n", hub.sensor[ACCEL].events, x, y, z);
	}
	ax = x < 0 ? -x : x;
	ay = y < 0 ? -y : y;
	az = z < 0 ? -z : z;
	/* not gravity alone (shaken, falling), or too near a diagonal: the orientation stays */
	if (MAX(ax, MAX(ay, az)) > 15000 || ax + ay + az < 6000) {
		return;
	}
	if (MAX(ax, ay) < 4000) {
		shown = z > 0 ? 5 : 6;
	} else if (ay * 10 > ax * 13) {
		shown = y > 0 ? 1 : 2;
	} else if (ax * 10 > ay * 13) {
		shown = x > 0 ? 3 : 4;
	} else {
		return;
	}
	if (shown != hub.shown) {
		hub.shown = shown;
		hub.shown_since = now;
	} else if (now - hub.shown_since >= HOLD_MS) {
		orientation_is(shown, "accelerometer");
	}
}

/* The hub's own detector {1 the state}: 0 upright, 1 turned anticlockwise (its right side up), 2 upside down, 3 clockwise. */
static void
orient_event(const uint8_t *data, uint64_t length)
{
	static const uint8_t ours[] = { 1, 3, 2, 4 };
	struct pr r = pr_of(data, length);

	while (pr_next(&r)) {
		if (r.field == 1 && r.wire == 0 && r.value < sizeof(ours)) {
			if (hub.stage == 2) {
				printf("sensors: the hub's own detector says %llu, which is orientation %u\n", r.value, ours[r.value]);
			} else {
				orientation_is(ours[r.value], "the hub's detector");
			}
		}
	}
}

static void
report(const uint8_t *data, uint64_t length)
{
	struct pr r = pr_of(data, length);
	uint64_t low = 0, high = 0;
	bool have_id = false;

	while (pr_next(&r)) {
		struct pr e;
		uint64_t message = ~0ull, body_length = 0;
		const uint8_t *body = NULL;

		if (r.wire != 2) {
			continue;
		}
		if (r.field == 1) {
			have_id = pr_id(r.data, r.value, &low, &high);
			continue;
		}
		if (r.field != 2 || !have_id) {
			continue;
		}
		e = pr_of(r.data, r.value);
		while (pr_next(&e)) {
			if (e.field == 1 && e.wire == 5) {
				message = e.value;
			} else if (e.field == 3 && e.wire == 2) {
				body = e.data;
				body_length = e.value;
			}
		}
		if (low == LOOKUP_ID && high == LOOKUP_ID) {
			if (message == EVENT_STATE) {
				lookup_event(body, body_length);
			}
			continue;
		}
		for (unsigned s = 0; s < KINDS; s++) {
			if (!hub.sensor[s].found || hub.sensor[s].low != low || hub.sensor[s].high != high) {
				continue;
			}
			hub.sensor[s].events++;
			if (message == EVENT_ATTRIBUTES) {
				attributes_event(s, body, body_length);
			} else if (s == ACCEL && message == EVENT_SAMPLE) {
				sample_event(body, body_length);
			} else if (s == ORIENT && (message == EVENT_ORIENT || message == EVENT_ORIENT_OLD)) {
				orient_event(body, body_length);
			} else if (hub.sensor[s].events <= 8) {
				struct pr c = pr_of(body, body_length);
				uint32_t rate = 0;

				while (message == EVENT_STATE && pr_next(&c)) {
					rate = c.field == 1 && c.wire == 5 ? (uint32_t)c.value : rate;
				}
				printf("sensors: \"%s\" says event %llu, %llu bytes (rate %d mHz)\n", types[s], message, body_length, milli(rate));
			}
		}
	}
}

/* A QMI frame from the hub: an answer to a request, or a report. */
static void
hub_receive(__unused void *context, __unused uint32_t node, __unused uint32_t port, const void *data, size_t length)
{
	const uint8_t *frame = data;
	size_t at = 7, end;
	uint32_t message, result = 0, answer = 0;

	if (length < 7) {
		return;
	}
	message = frame[3] | (uint32_t)frame[4] << 8;
	end = MIN(length, 7 + (size_t)(frame[5] | frame[6] << 8));
	while (at + 3 <= end) {
		uint8_t type = frame[at];
		size_t size = (size_t)(frame[at + 1] | frame[at + 2] << 8);
		const uint8_t *value = frame + at + 3;

		if (at + 3 + size > end) {
			break;
		}
		if (frame[0] == 2 && type == 0x02 && size >= 4) {
			memcpy(&result, value, 4);      /* the result, the error */
		} else if (frame[0] == 2 && type == 0x11 && size >= 4) {
			memcpy(&answer, value, 4);
		} else if (frame[0] == 4 && type == 0x02 && size >= 2 && (message == SSC_REPORT_SMALL || message == SSC_REPORT_LARGE)) {
			report(value + 2, MIN(size - 2, (size_t)(value[0] | value[1] << 8)));
		}
		at += 3 + size;
	}
	if ((result != 0 || answer != 0) && hub.refused++ < 16) {
		printf("sensors: the hub refused a request: result %#x, its answer %u\n", result, answer);
	}
}

static void
hub_server(__unused void *context, bool arrived, uint32_t service, __unused uint32_t number, __unused uint32_t instance,
    uint32_t node, uint32_t port)
{
	if (service != QMI_SSC) {
		return;
	}
	lck_mtx_lock(&hub_lock);
	if (arrived && hub.peer == 0) {
		hub.node = node;
		hub.peer = port;
	} else if (!arrived && node == hub.node && port == hub.peer) {
		hub.peer = 0;
		bzero(hub.sensor, sizeof(hub.sensor));
	}
	wakeup(&hub);
	lck_mtx_unlock(&hub_lock);
	printf("sensors: the sensor hub (service %u) %s, node %u port %u\n", QMI_SSC, arrived ? "is there" : "HAS GONE", node, port);
}

/* ---- the thread --------------------------------------------------------------------------------------- */

static void
nap(uint32_t ms)
{
	struct timespec time = { ms / 1000, (long)(ms % 1000) * 1000000 };

	lck_mtx_lock(&hub_lock);
	msleep(&hub, &hub_lock, PZERO, "sensors-hub", &time);
	lck_mtx_unlock(&hub_lock);
}

/* The stream of S started or stopped, if that is a change. */
static void
follow(unsigned s, bool on)
{
	struct pb body = { .length = 0 };
	int error;

	on = on && hub.sensor[s].found;
	if (on == hub.sensor[s].on) {
		return;
	}
	pb_fixed32(&body, 1, RATE_5_HZ);
	error = !on ? request(hub.sensor[s].low, hub.sensor[s].high, MSG_DISABLE, NULL) :
	    s == ACCEL ? request(hub.sensor[s].low, hub.sensor[s].high, MSG_STREAM, &body) :
	    request(hub.sensor[s].low, hub.sensor[s].high, MSG_ON_CHANGE, NULL);
	printf("sensors: \"%s\" %s after %u events: %d\n", types[s], on ? "started" : "stopped", hub.sensor[s].events, error);
	if (error == 0) {
		hub.sensor[s].on = on;
	}
}

static void
hub_thread(__unused void *parameter, __unused wait_result_t result)
{
	const unsigned kinds = hub.stage == 1 ? KINDS : NEEDED;
	unsigned rounds = 0, published = 0, asked = 0;
	bool service = false, failed = false;
	uint64_t next_round = 0;
	char files[120];

	/*
	 * The hub knows its sensors only once its registry is read, some 35 s after the DSP is up on the other phone: they are asked for
	 * every 5 s for three minutes, with updates on.
	 */
	while (hub.wanted) {
		bool lit = zijin_display_lit(), looking = false, accel;

		for (unsigned s = 0; s < kinds; s++) {
			looking = looking || !hub.sensor[s].found;
			if (hub.sensor[s].found && !(asked & 1u << s) && request(hub.sensor[s].low, hub.sensor[s].high, MSG_ATTRIBUTES, NULL) == 0) {
				asked |= 1u << s;
			}
		}
		looking = looking && rounds < 36;
		if (looking && hub.peer != 0 && now_ms() >= next_round) {
			next_round = now_ms() + 5000;
			if (++rounds % 6 == 0) {
				zijin_sensors_rpc_state(files, sizeof(files));
				printf("sensors: after %u s: accelerometer %s, orientation detector %s; its files: %s\n", rounds * 5,
				    hub.sensor[ACCEL].found ? "there" : "NOT THERE", hub.sensor[ORIENT].found ? "there" : "NOT THERE", files);
			}
			for (unsigned s = 0; s < kinds; s++) {
				struct pb body = { .length = 0 };

				if (!hub.sensor[s].found) {
					pb_bytes(&body, 1, types[s], strlen(types[s]));
					pb_number(&body, 2, 1);         /* tell again when that changes */
					pb_number(&body, 3, 1);         /* the default one only */
					request(LOOKUP_ID, LOOKUP_ID, MSG_LOOKUP, &body);
				}
			}
		}
		/* (the samples stand in for the hub's detector if a minute has not brought that) */
		accel = hub.stage == 2 || hub.stage == 4 || (hub.stage == 3 && !hub.sensor[ORIENT].found && rounds >= 12);
		if (hub.peer != 0) {
			follow(ACCEL, lit && accel);
			follow(ORIENT, lit && (hub.stage == 2 || hub.stage == 3));
		}
		if (hub.stage >= 3 && hub.orientation != 0 && !failed) {
			uint32_t orientation = hub.orientation;

			if (!service) {
				service = zijin_orientation_start();
				failed = !service;
			}
			if (service && orientation != published && zijin_orientation_publish(orientation)) {
				published = orientation;
			}
		}
		/* (woken at once by what the hub says; the screen's going on and off is looked at) */
		nap(!lit || (hub.stage == 1 && !looking) ? 1000 : 250);
	}
	follow(ACCEL, false);
	follow(ORIENT, false);
	hub.runs = false;
	thread_terminate(current_thread());
}

void
hakios_ssc_dsp_up(const struct hakios_qrtr_ops *transport)
{
	thread_t thread;

	if (!PE_parse_boot_argn("sensors", &hub.stage, sizeof(hub.stage)) || hub.stage == 0 || transport == NULL || hub.port != NULL) {
		return;
	}
	hub.transport = transport;
	hub.port = transport->open(hub_receive, hub_server, NULL);
	if (hub.port == NULL || transport->lookup(hub.port, QMI_SSC, 1, 0) != 0) {
		printf("sensors: no port on the audio DSP's router\n");
		return;
	}
	hub.wanted = hub.runs = true;
	if (kernel_thread_start(hub_thread, NULL, &thread) != KERN_SUCCESS) {
		hub.runs = false;
		return;
	}
	thread_deallocate(thread);
}

void
hakios_ssc_dsp_down(void)
{
	if (hub.port == NULL) {
		return;
	}
	lck_mtx_lock(&hub_lock);
	hub.wanted = false;
	wakeup(&hub);
	lck_mtx_unlock(&hub_lock);
	for (unsigned ms = 0; ms < 2000 && hub.runs; ms += 10) {
		delay_for_interval(10, NSEC_PER_MSEC);
	}
	hub.transport->close(hub.port);
	hub.port = NULL;
	hub.peer = 0;
}
