/*
 * Stands in for the Anland app's camera service and the bridge's camera broker,
 * with a moving test picture instead of a camera.
 *
 * Usage: fake-anland-camera SOCKET [FORMAT [REFUSED_WIDTH]]
 *   FORMAT: 0 I420, 1 NV12, 2 NV21 (default). Starting a camera at
 *   REFUSED_WIDTH silently gives no pictures, as the app does for a size that
 *   the phone does not have. SIGUSR1 makes the app go away, or come back.
 *
 * The picture: eight colour bars (white yellow cyan green magenta red blue
 * black), a white block in the top left corner, a black one in the bottom
 * right, a QR code, and a grey box moving along the middle. Camera 1 has the bars reversed.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../src/camera-link.h"

#define CAMERAS 2
#define MAX_W 1920
#define MAX_H 1440
#define SLOT (MAX_W * MAX_H * 3 / 2)

struct msg { uint8_t type, slot; uint16_t fmt; uint32_t a, b; } __attribute__((packed));

static int format = 2, refused;
static int control[2], stream[CAMERAS][2], shm[CAMERAS];
static uint8_t *mem[CAMERAS];
static volatile int width[CAMERAS], height[CAMERAS];
static volatile sig_atomic_t toggle;

static void on_usr1(int s) { (void)s; toggle = 1; }

static void send_fds(int sock, const void *data, size_t size, const int *fds, int n)
{
    char c[CMSG_SPACE(sizeof(int) * 9)] = { 0 };
    struct iovec iov = { (void *)data, size };
    struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
    if (n) {
        m.msg_control = c;
        m.msg_controllen = CMSG_SPACE(sizeof(int) * n);
        struct cmsghdr *h = CMSG_FIRSTHDR(&m);
        h->cmsg_level = SOL_SOCKET;
        h->cmsg_type = SCM_RIGHTS;
        h->cmsg_len = CMSG_LEN(sizeof(int) * n);
        memcpy(CMSG_DATA(h), fds, sizeof(int) * n);
    }
    if (sendmsg(sock, &m, MSG_NOSIGNAL) < 0)
        perror("sendmsg");
}

/* A QR code: https://example.com/ds-camera */
static const char *const qr[] = {
    "11111110110010010001001111111",
    "10000010110111010101101000001",
    "10111010111011001000001011101",
    "10111010100001000011001011101",
    "10111010110010001011001011101",
    "10000010000100010001001000001",
    "11111110101010101010101111111",
    "00000000111000111101000000000",
    "01101011010101000101101011111",
    "11000000000001100000111100101",
    "11001110000110011000000101011",
    "01000000110011111111111100010",
    "00001010001111101101001100000",
    "10111001010100010110111100011",
    "11011010011001101010010100111",
    "00010100000101001111100100001",
    "10111010110101010010111101001",
    "01100001011010110100111000111",
    "10011010101111000010010011111",
    "01000100110101010101001001000",
    "10001111101000001100111110010",
    "00000000111011100101100010011",
    "11111110100110100011101010111",
    "10000010010110011100100010011",
    "10111010111010001010111111010",
    "10111010001111111000110010100",
    "10111010110111011001000111001",
    "10000010111011101101110100010",
    "11111110011110011101110010011",
};
#define QR (int)(sizeof(qr) / sizeof(qr[0]))

static void draw(int cam, uint8_t *p, int w, int h, int n)
{
    static const uint8_t bars[8][3] = { /* Y U V of pure colours, full range */
        { 255, 128, 128 }, { 226, 0, 149 }, { 179, 171, 0 }, { 150, 43, 21 },
        { 105, 213, 235 }, { 76, 84, 255 }, { 29, 255, 107 }, { 0, 128, 128 } };
    uint8_t *uv = p + w * h;
    int box = n * 8 % w;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            int b = x * 8 / w;
            const uint8_t *c = bars[cam ? 7 - b : b];
            uint8_t v[3] = { c[0], c[1], c[2] };
            if (x < w / 10 && y < h / 6) v[0] = 255, v[1] = v[2] = 128;
            if (x >= w - w / 10 && y >= h - h / 6) v[0] = 0, v[1] = v[2] = 128;
            if (y > h / 2 - h / 16 && y < h / 2 + h / 16 && x >= box && x < box + w / 8) v[0] = v[1] = v[2] = 128;
            /* The code, with a white border, in the middle of the upper half. */
            int unit = h / 3 / (QR + 8), qx = x - w / 2 + (QR + 8) * unit / 2;
            if (qx >= 0 && qx < (QR + 8) * unit && y < (QR + 8) * unit) {
                int cx = qx / unit - 4, cy = y / unit - 4;
                bool dark = cx >= 0 && cy >= 0 && cx < QR && cy < QR && qr[cy][cx] == '1';
                v[0] = dark ? 0 : 255, v[1] = v[2] = 128;
            }
            p[y * w + x] = v[0];
            if ((x | y) & 1)
                continue;
            int at = y / 2 * (w / 2) + x / 2;
            if (format == 0) { uv[at] = v[1]; uv[w * h / 4 + at] = v[2]; }
            else if (format == 1) { uv[2 * at] = v[1]; uv[2 * at + 1] = v[2]; }
            else { uv[2 * at] = v[2]; uv[2 * at + 1] = v[1]; }
        }
}

static void *camera(void *arg)
{
    int cam = (int)(intptr_t)arg, fd = stream[cam][0], n = 0, busy[2] = { 0, 0 };
    for (;;) {
        struct pollfd p = { fd, POLLIN, 0 };
        poll(&p, 1, 33);
        struct msg m;
        while (recv(fd, &m, sizeof(m), MSG_DONTWAIT) == sizeof(m)) {
            if (m.type == 1) {
                struct msg offer = { 2, 0, 0, SLOT, 0 };
                send_fds(fd, &offer, sizeof(offer), &shm[cam], 1);
            } else if (m.type == 4 && m.slot < 2)
                busy[m.slot] = 0;
        }
        static __thread struct timespec last;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if ((now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000 < 33)
            continue;
        int w = width[cam], h = height[cam], slot = n & 1;
        if (!w || w == refused || busy[slot])
            continue;
        last = now;
        /* Drawing is slow, so the slots keep their pictures for a while; the
         * rate stays near 30 per second. */
        static __thread int drawn[2];
        if (drawn[slot] != w * 65536 + h || n % 8 == slot * 4)
            draw(cam, mem[cam] + slot * SLOT, w, h, n);
        drawn[slot] = w * 65536 + h;
        n++;
        busy[slot] = 1;
        struct msg ready = { 3, slot, format, w, h };
        send(fd, &ready, sizeof(ready), MSG_NOSIGNAL);
    }
    return NULL;
}

static void *commands(void *arg)
{
    (void)arg;
    uint8_t h[4], p[64];
    while (recv(control[0], h, 4, MSG_WAITALL) == 4) {
        unsigned len = h[2] | h[3] << 8;
        if (len && recv(control[0], p, len, MSG_WAITALL) != (ssize_t)len)
            break;
        uint16_t wh[2];
        if (h[0] == 1) {
            uint16_t max[] = { MAX_W, MAX_H, MAX_W, MAX_H };
            uint8_t r[4 + 1 + sizeof(max)] = { 0x81, 0, 1 + sizeof(max), 0, CAMERAS };
            memcpy(r + 5, max, sizeof(max));
            send(control[0], r, sizeof(r), MSG_NOSIGNAL);
        } else if (h[0] == 2 && p[0] < CAMERAS) {
            memcpy(wh, p + 1, 4);
            printf("start %d %dx%d%s\n", p[0], wh[0], wh[1], width[p[0]] ? " IGNORED, already on" : "");
            if (!width[p[0]]) { height[p[0]] = wh[1]; width[p[0]] = wh[0]; }
        } else if (h[0] == 3 && p[0] < CAMERAS) {
            printf("stop %d\n", p[0]);
            width[p[0]] = 0;
        }
    }
    return NULL;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        return 2;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 2) format = atoi(argv[2]);
    if (argc > 3) refused = atoi(argv[3]);
    signal(SIGPIPE, SIG_IGN);
    struct sigaction sa = { .sa_handler = on_usr1 };
    sigaction(SIGUSR1, &sa, NULL);
    socketpair(AF_UNIX, SOCK_STREAM, 0, control);
    pthread_t t;
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    pthread_create(&t, NULL, commands, NULL);
    for (int i = 0; i < CAMERAS; i++) {
        socketpair(AF_UNIX, SOCK_SEQPACKET, 0, stream[i]);
        shm[i] = memfd_create("camera", 0);
        if (ftruncate(shm[i], SLOT * 2)) return 1;
        mem[i] = mmap(NULL, SLOT * 2, PROT_READ | PROT_WRITE, MAP_SHARED, shm[i], 0);
        pthread_create(&t, NULL, camera, (void *)(intptr_t)i);
    }
    pthread_sigmask(SIG_UNBLOCK, &block, NULL);

    struct sockaddr_un a = { .sun_family = AF_UNIX };
    strncpy(a.sun_path, argv[1], sizeof(a.sun_path) - 1);
    unlink(argv[1]);
    int s = socket(AF_UNIX, SOCK_SEQPACKET, 0), client = -1, there = 1;
    if (bind(s, (void *)&a, sizeof(a)) || listen(s, 4) || chmod(argv[1], 0666)) {
        perror(argv[1]);
        return 1;
    }
    for (;;) {
        struct pollfd p[2] = { { s, POLLIN, 0 }, { client, 0, 0 } };
        poll(p, 2, -1);
        int fresh = p[0].revents & POLLIN ? accept(s, NULL, NULL) : -1;
        if (fresh >= 0) {
            if (client >= 0) close(client);
            client = fresh;
            printf("client\n");
        } else if (p[1].revents & (POLLHUP | POLLERR)) {
            close(client);
            client = -1;
            printf("client gone\n");
        }
        if (toggle) {
            toggle = 0;
            there = !there;
            printf("app %s\n", there ? "back" : "away");
            if (!there) width[0] = width[1] = 0; /* the app stops recording */
        } else if (fresh < 0)
            continue;
        if (client < 0)
            continue;
        struct camera_link_msg m = { CAMERA_LINK_VERSION, there ? CAMERAS : 0 };
        int fds[1 + CAMERAS] = { control[1], stream[0][1], stream[1][1] };
        send_fds(client, &m, sizeof(m), fds, there ? 1 + CAMERAS : 0);
    }
}
