#!/usr/bin/env python3
"""Make Waydroid's vibrator service write to /dev/ds-vibrator.

It writes to /sys/class/leds/vibrator, which many phones do not have and which
is read-only in the container anyway. /sbin/init puts the phone's motor behind
the new path (setup_vibrator in ds-waydroid-init.c). The replacement has the
same length, so the program stays as it is otherwise.

Usage: redirect-vibrator.py ROOTFS
"""
import os
import sys

OLD = b"/sys/class/leds/vibrator/"
NEW = b"/dev/ds-vibrator".ljust(len(OLD), b"/")


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    path = os.path.join(sys.argv[1], "vendor/bin/hw/android.hardware.vibrator@1.0-service.waydroid")
    if not os.path.isfile(path):
        print("no Waydroid vibrator service in this image; Android will not vibrate")
        return
    with open(path, "rb") as f:
        data = f.read()
    if data.count(OLD) != 3:
        sys.exit(f"error: {path} is not the program this script knows ({data.count(OLD)} paths)")
    with open(path, "r+b") as f:
        f.write(data.replace(OLD, NEW))
    print("Android's vibrator service now uses /dev/ds-vibrator")


if __name__ == "__main__":
    main()
