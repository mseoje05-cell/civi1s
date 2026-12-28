/*
 * The orientation of the phone, from the accelerometer (ST LSM6DSO) behind the sensor hub on the audio DSP. Boot-arg sensors=N:
 *   1  the hub gets its registry (SensorsRpc.c) and says which sensors it has (SensorsHub.c)
 *   2  ... and the accelerometer's samples and the orientation go to the log
 *   3  ... and the orientation goes to iPadOS (ZijinOrientationHid.cpp), from the hub's own detector (on change only)
 *   4  as 3, but from the accelerometer's samples
 * Without it nothing is done. The streams run only while the screen is on.
 */
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif
bool zijin_display_lit(void);                   /* ZijinDisplay/DisplayHooks.cpp */
bool zijin_orientation_start(void);             /* the HID service; blocks a few seconds at most */
bool zijin_orientation_publish(uint32_t state); /* a UIDeviceOrientation; false while the event driver is not there yet */
#ifdef __cplusplus
}
#endif
