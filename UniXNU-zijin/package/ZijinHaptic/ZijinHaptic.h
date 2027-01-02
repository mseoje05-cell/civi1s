/* The vibration motor: haptic.c (the chip) and BoardHaptic.cpp (the way of iPadOS's samples to it). */
#ifndef ZIJIN_HAPTIC_H
#define ZIJIN_HAPTIC_H

#include <mach/mach_types.h>

__BEGIN_DECLS
void zijin_haptic_play(const int16_t *samples, uint32_t count);         /* one channel, 48 kHz; never waits */
void zijin_haptic_command(const char *arguments);                       /* `haptic ...` on the USB log port */
void ZijinHapticStart(void);
__END_DECLS

#endif /* ZIJIN_HAPTIC_H */
