/*
 * Vibration on phones whose motor is a force-feedback input device.
 *
 * Waydroid's vibrator service writes plain numbers to the files "duration" and
 * "activate" of the old LED-class vibrator. /sbin/init decides what is behind
 * them (/dev/ds-vibrator): the phone's real files where it has them, or two
 * FIFOs that end here and a private copy of the phone's haptics device.
 */
#ifndef VIBRATOR_H
#define VIBRATOR_H

struct wl_event_loop;

/* Does nothing when the FIFOs or the device are not there. percent: strength,
 * 100 = as intended, 0 = off. */
void vibrator_start(struct wl_event_loop *loop, const char *dir, const char *device,
                    int percent);

#endif
