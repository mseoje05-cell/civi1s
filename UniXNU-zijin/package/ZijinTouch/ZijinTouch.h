// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define ZIJIN_TOUCH_CONTACTS 10

/* The fingers on the glass, by the chip's contact number. */
struct ZijinTouchFrame {
	uint16_t active;                /* a bit per contact */
	uint16_t x[ZIJIN_TOUCH_CONTACTS], y[ZIJIN_TOUCH_CONTACTS];      /* 0..32767 */
};

#define ZIJIN_KEY_PICTURE 1    /* the bits of the HID report */
#define ZIJIN_KEY_POWER 2
#define ZIJIN_KEY_UP    4
#define ZIJIN_KEY_DOWN  8

#ifdef __cplusplus
extern "C" {
#endif
bool zijin_touch_hid_start(void);
void zijin_touch_hid_frame(const struct ZijinTouchFrame *frame);
bool zijin_keys_hid_start(void);
bool zijin_keys_hid_report(uint32_t pressed);
void zijin_pause(uint32_t us, uint32_t rest_ms);               /* ZijinPower/ZijinRest.c */
#ifdef __cplusplus
}
#endif
