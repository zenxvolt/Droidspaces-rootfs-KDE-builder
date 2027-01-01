/* See vibrator.h. */
#define _GNU_SOURCE
#include "vibrator.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <wayland-server-core.h>

void logmsg(const char *level, const char *fmt, ...);
extern int g_verbose;

/* Strength, of 0x7fff. Chosen by feel on a Poco F5: key presses (Android asks
 * for 10 to 30 ms) are pleasant when weak; the usual "medium" of 0x5fff is
 * harsh for both. */
#define SHORT_MS  40
#define SHORT_LEVEL 0x2800
#define LONG_LEVEL  0x3800
#define HAS(bits, n) ((bits)[(n) / (8 * sizeof(long))] >> ((n) % (8 * sizeof(long))) & 1)

static int g_device = -1, g_duration = -1;
static struct ff_effect g_effect = { .id = -1 };
static long g_ms;
static int g_percent = 100;
static bool g_warned;

/* The last number in a FIFO; false when nothing was written. */
static bool last_number(int fd, long *value)
{
    char buf[256];
    bool found = false;
    ssize_t n;
    while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
        buf[n] = 0;
        for (char *p = buf; *p;) {
            char *end;
            long v = strtol(p, &end, 10);
            if (end == p) {
                p++;
                continue;
            }
            *value = v;
            found = true;
            p = end;
        }
    }
    return found;
}

static void play(int on)
{
    struct input_event e = { .type = EV_FF, .code = (uint16_t)g_effect.id, .value = on };
    if (write(g_device, &e, sizeof(e)) != (ssize_t)sizeof(e) && !g_warned) {
        g_warned = true;
        logmsg("W", "vibration: the phone's haptics device refuses: %s", strerror(errno));
    }
}

static int on_activate(int fd, uint32_t mask, void *data)
{
    (void)mask;
    (void)data;
    long on = 0;
    last_number(g_duration, &g_ms);     /* written just before */
    if (!last_number(fd, &on))
        return 0;
    if (!on || g_ms <= 0 || g_percent == 0) {
        if (g_effect.id >= 0)
            play(0);
        return 0;
    }
    g_effect.replay.length = (uint16_t)(g_ms > 65535 ? 65535 : g_ms);
    int level = (g_ms <= SHORT_MS ? SHORT_LEVEL : LONG_LEVEL) * g_percent / 100;
    if (level > 0x7fff)
        level = 0x7fff;
    if (g_effect.type == FF_CONSTANT) {
        g_effect.u.constant.level = (int16_t)level;
    } else {
        g_effect.u.rumble.strong_magnitude = (uint16_t)(2 * level);
        g_effect.u.rumble.weak_magnitude = (uint16_t)(2 * level);
    }
    if (ioctl(g_device, EVIOCSFF, &g_effect) < 0) {
        if (!g_warned)
            logmsg("W", "vibration: cannot prepare an effect: %s", strerror(errno));
        g_warned = true;
        return 0;
    }
    if (g_verbose)
        logmsg("D", "vibration: %ld ms", g_ms);
    play(1);
    return 0;
}

static int open_fifo(const char *dir, const char *name)
{
    char path[PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    /* Read and write: the FIFO then never reports "closed by the writer", and
     * the vibrator service never waits for a reader. */
    int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd >= 0 && (fstat(fd, &st) < 0 || !S_ISFIFO(st.st_mode))) {
        close(fd);
        fd = -1;
    }
    return fd;
}

void vibrator_start(struct wl_event_loop *loop, const char *dir, const char *device,
                    int percent)
{
    unsigned long bits[FF_MAX / (8 * sizeof(long)) + 1] = { 0 };
    char name[80] = "";
    if (access(device, F_OK) < 0)
        return;
    g_percent = percent < 0 ? 0 : percent > 300 ? 300 : percent;
    int activate = open_fifo(dir, "activate");
    g_duration = open_fifo(dir, "duration");
    g_device = open(device, O_RDWR | O_CLOEXEC);
    if (activate < 0 || g_duration < 0 || g_device < 0 ||
        ioctl(g_device, EVIOCGBIT(EV_FF, sizeof(bits)), bits) < 0) {
        logmsg("W", "vibration: cannot use %s: %s", device, strerror(errno));
        goto fail;
    }
    if (HAS(bits, FF_CONSTANT)) {
        g_effect.type = FF_CONSTANT;
    } else if (HAS(bits, FF_RUMBLE)) {
        g_effect.type = FF_RUMBLE;
    } else {
        logmsg("W", "vibration: %s offers no effect that can be used", device);
        goto fail;
    }
    if (!wl_event_loop_add_fd(loop, activate, WL_EVENT_READABLE, on_activate, NULL))
        goto fail;
    ioctl(g_device, EVIOCGNAME(sizeof(name) - 1), name);
    logmsg("I", "vibration: Android uses the phone's \"%s\"", name);
    return;
fail:
    if (activate >= 0)
        close(activate);
    if (g_duration >= 0)
        close(g_duration);
    if (g_device >= 0)
        close(g_device);
    g_duration = g_device = -1;
}
