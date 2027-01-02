/* See anland-source.h. */
#include "anland-source.h"

#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "../src/camera-link.h"
#include "log.h"

namespace {

/* ---- Anland's messages ---- */

struct CtrlHeader {
    uint8_t type, reserved;
    uint16_t len;
} __attribute__((packed));
constexpr uint8_t kGetInfo = 0x01, kStartRecord = 0x02, kStopRecord = 0x03, kInfoReply = 0x81;

struct StreamMsg {
    uint8_t type, slot;
    uint16_t format;
    uint32_t a, b;
} __attribute__((packed));
constexpr uint8_t kGetShm = 1, kShmOffer = 2, kReady = 3, kDone = 4;
constexpr int kSlots = 2;
constexpr uint16_t kI420 = 0, /* NV12 = 1, */ kNv21 = 2;

/* A camera needs up to about a second for its first picture. */
constexpr int64_t kStartTimeoutNs = 3000000000;

int64_t nowNs()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ll + t.tv_nsec;
}

/* Receives one message and the descriptors with it. */
ssize_t receive(int fd, void *buf, size_t size, int *fds, int maxFds, int *count)
{
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int) * 16)];
    iovec iov = { buf, size };
    msghdr m = {};
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = control;
    m.msg_controllen = sizeof(control);
    ssize_t n;
    do {
        n = recvmsg(fd, &m, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    *count = 0;
    if (n < 0)
        return n;
    for (cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS)
            continue;
        int got = int((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (int i = 0; i < got; i++) {
            int one;
            memcpy(&one, CMSG_DATA(c) + i * sizeof(int), sizeof(int));
            if (*count < maxFds)
                fds[(*count)++] = one;
            else
                close(one);
        }
    }
    return n;
}

} // namespace

AnlandSource::AnlandSource(std::string path) : mPath(std::move(path))
{
    mWake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    mThread = std::thread([this] { run(); });
}

void AnlandSource::wake()
{
    uint64_t one = 1;
    if (write(mWake, &one, sizeof(one)) < 0) { /* already awake */ }
}

/* ------------------------------------------------------------------------- */
/* For the camera sessions                                                   */
/* ------------------------------------------------------------------------- */

bool AnlandSource::waitFor(int camera, int timeoutMs)
{
    wake(); /* in case it rests before it tries the bridge again */
    std::unique_lock<std::mutex> l(mLock);
    return mChanged.wait_for(l, std::chrono::milliseconds(timeoutMs),
                             [&] { return camera < mCount && mCameras[camera].shm; });
}

void AnlandSource::start(int camera, std::vector<Size> sizes)
{
    if (camera < 0 || camera >= kMax || sizes.empty())
        return;
    std::lock_guard<std::mutex> l(mLock);
    Camera &c = mCameras[camera];
    if (c.wanted && c.sizes[0] == sizes[0])
        return;
    if (c.running)
        sendStopLocked(camera); /* the app ignores a new size otherwise */
    c.wanted = true;
    c.sizes = std::move(sizes);
    c.attempt = 0;
    c.newest = nullptr;
    sendStartLocked(camera);
    wake();
}

void AnlandSource::stop(int camera)
{
    if (camera < 0 || camera >= kMax)
        return;
    std::lock_guard<std::mutex> l(mLock);
    Camera &c = mCameras[camera];
    if (c.running)
        sendStopLocked(camera);
    c.wanted = false;
    c.newest = nullptr;
    c.spare = nullptr;
    mChanged.notify_all();
}

std::shared_ptr<const Frame> AnlandSource::next(int camera, uint64_t after, int timeoutMs)
{
    std::unique_lock<std::mutex> l(mLock);
    Camera &c = mCameras[camera];
    mChanged.wait_for(l, std::chrono::milliseconds(timeoutMs),
                      [&] { return !c.wanted || (c.newest && c.newest->number > after); });
    return c.newest && c.newest->number > after ? c.newest : nullptr;
}

/* ------------------------------------------------------------------------- */
/* Talking to the app. mLock is held.                                        */
/* ------------------------------------------------------------------------- */

bool AnlandSource::sendControlLocked(uint8_t type, const void *payload, uint16_t len)
{
    uint8_t buf[64];
    CtrlHeader h = { type, 0, len };
    if (mControl < 0 || sizeof(h) + len > sizeof(buf))
        return false;
    memcpy(buf, &h, sizeof(h));
    if (len)
        memcpy(buf + sizeof(h), payload, len);
    /* A few bytes on an otherwise idle socket: all or nothing. */
    return send(mControl, buf, sizeof(h) + len, MSG_NOSIGNAL | MSG_DONTWAIT) ==
           ssize_t(sizeof(h) + len);
}

void AnlandSource::sendStreamLocked(int camera, uint8_t type, uint8_t slot)
{
    StreamMsg m = { type, slot, 0, 0, 0 };
    if (send(mCameras[camera].stream, &m, sizeof(m), MSG_NOSIGNAL | MSG_DONTWAIT) < 0)
        ALOGE("camera %d: cannot answer the Anland app: %s", camera, strerror(errno));
}

void AnlandSource::sendStartLocked(int camera)
{
    Camera &c = mCameras[camera];
    if (camera >= mCount || !c.shm)
        return; /* sent as soon as the app is there */
    Size s = c.sizes[c.attempt];
    if (size_t(s.w) * s.h * 3 / 2 > c.slotBytes) {
        ALOGI("camera %d: %dx%d is more than it has, using %dx%d", camera, s.w, s.h, c.max.w, c.max.h);
        s = c.max;
    }
    uint16_t w = uint16_t(s.w), h = uint16_t(s.h);
    uint8_t p[5] = { uint8_t(camera) };
    memcpy(p + 1, &w, 2);
    memcpy(p + 3, &h, 2);
    c.running = sendControlLocked(kStartRecord, p, sizeof(p));
    c.startedNs = nowNs();
    ALOGI("camera %d: on, %dx%d", camera, s.w, s.h);
}

void AnlandSource::sendStopLocked(int camera)
{
    uint8_t id = uint8_t(camera);
    sendControlLocked(kStopRecord, &id, 1);
    mCameras[camera].running = false;
    ALOGI("camera %d: off", camera);
}

void AnlandSource::checkStartedLocked()
{
    for (int i = 0; i < mCount; i++) {
        Camera &c = mCameras[i];
        int64_t since = c.newest ? c.newest->timestampNs : c.startedNs;
        if (!c.running || nowNs() - since < kStartTimeoutNs)
            continue;
        ALOGE("camera %d: no picture at %dx%d", i, c.sizes[c.attempt].w, c.sizes[c.attempt].h);
        sendStopLocked(i);
        /* A size that worked before is not to blame. */
        if (!c.newest)
            c.attempt = (c.attempt + 1) % c.sizes.size();
        c.newest = nullptr;
        sendStartLocked(i);
    }
}

/* ------------------------------------------------------------------------- */
/* The thread that listens                                                   */
/* ------------------------------------------------------------------------- */

void AnlandSource::dropCamerasLocked()
{
    for (Camera &c : mCameras) {
        if (c.shm)
            munmap(c.shm, c.mapBytes);
        if (c.stream >= 0)
            close(c.stream);
        c.shm = nullptr;
        c.stream = -1;
        c.running = false;
        c.newest = nullptr; /* "wanted" stays: it goes on when the app is back */
    }
    if (mControl >= 0)
        close(mControl);
    mControl = -1;
    mCount = 0;
    mReply.clear();
    mChanged.notify_all();
}

void AnlandSource::dropAllLocked()
{
    dropCamerasLocked();
    if (mBridge >= 0)
        close(mBridge);
    mBridge = -1;
}

bool AnlandSource::connectBridge()
{
    sockaddr_un a = {};
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, mPath.c_str(), sizeof(a.sun_path) - 1);
    int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd >= 0 && connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a)) == 0) {
        mBridge = fd;
        return true;
    }
    if (fd >= 0)
        close(fd);
    return false;
}

/* False when the bridge is gone. */
bool AnlandSource::readBridge()
{
    camera_link_msg m = {};
    int fds[1 + CAMERA_LINK_MAX], count = 0;
    ssize_t n = receive(mBridge, &m, sizeof(m), fds, 1 + CAMERA_LINK_MAX, &count);
    if (n < 0)
        return errno == EAGAIN;
    bool usable = n == sizeof(m) && m.version == CAMERA_LINK_VERSION &&
                  m.cameras <= CAMERA_LINK_MAX && count == int(m.cameras ? m.cameras + 1 : 0);
    if (!usable) {
        for (int i = 0; i < count; i++)
            close(fds[i]);
        if (n)
            ALOGE("the bridge sent something unknown");
        return false;
    }
    std::lock_guard<std::mutex> l(mLock);
    dropCamerasLocked();
    if (!m.cameras)
        return true;
    mControl = fds[0];
    for (uint32_t i = 0; i < m.cameras; i++)
        mCameras[i].stream = fds[1 + i];
    mCount = int(m.cameras);
    ALOGI("the Anland app shares %d camera(s)", mCount);
    /* The app keeps these sockets for as long as its window lives, so there may
     * be old messages in them. They are harmless: a picture is only taken from
     * a camera that was asked for, and its slot is given back either way. */
    sendControlLocked(kGetInfo, nullptr, 0);
    for (int i = 0; i < mCount; i++) {
        /* One may still be on if we crashed: nobody else would switch it off. */
        uint8_t id = uint8_t(i);
        sendControlLocked(kStopRecord, &id, 1);
        sendStreamLocked(i, kGetShm, 0);
    }
    return true;
}

void AnlandSource::readControl()
{
    uint8_t buf[256];
    ssize_t n = recv(mControl, buf, sizeof(buf), MSG_DONTWAIT);
    if (n <= 0) {
        if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
            std::lock_guard<std::mutex> l(mLock);
            dropCamerasLocked();
        }
        return;
    }
    std::lock_guard<std::mutex> l(mLock);
    mReply.insert(mReply.end(), buf, buf + n);
    CtrlHeader h;
    while (mReply.size() >= sizeof(h)) {
        memcpy(&h, mReply.data(), sizeof(h));
        if (mReply.size() < sizeof(h) + h.len)
            break;
        const uint8_t *p = mReply.data() + sizeof(h);
        if (h.type == kInfoReply && h.len >= 1)
            for (int i = 0; i < p[0] && i < mCount && 1 + (i + 1) * 4 <= h.len; i++) {
                uint16_t wh[2];
                memcpy(wh, p + 1 + i * 4, 4);
                mCameras[i].max = { wh[0], wh[1] };
                ALOGI("camera %d: up to %dx%d", i, wh[0], wh[1]);
            }
        mReply.erase(mReply.begin(), mReply.begin() + long(sizeof(h) + h.len));
    }
}

void AnlandSource::readStream(int camera)
{
    Camera &c = mCameras[camera];
    StreamMsg m;
    int fd = -1, count = 0;
    ssize_t n = receive(c.stream, &m, sizeof(m), &fd, 1, &count);
    if (n != sizeof(m)) {
        if (count)
            close(fd);
        if (n == 0 || (n < 0 && errno != EAGAIN)) {
            std::lock_guard<std::mutex> l(mLock);
            dropCamerasLocked();
        }
        return;
    }

    if (m.type == kShmOffer && count == 1) {
        size_t bytes = size_t(m.a) * kSlots;
        struct stat st = {};
        /* ashmem reports no size through fstat, but does through lseek. */
        off_t size = lseek(fd, 0, SEEK_END);
        if (size <= 0 && fstat(fd, &st) == 0)
            size = st.st_size;
        void *map = m.a && (size <= 0 || size_t(size) >= bytes)
                        ? mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0)
                        : MAP_FAILED;
        close(fd);
        std::lock_guard<std::mutex> l(mLock);
        if (map == MAP_FAILED) {
            ALOGE("camera %d: cannot map its %zu bytes: %s", camera, bytes, strerror(errno));
            return;
        }
        if (c.shm)
            munmap(c.shm, c.mapBytes);
        c.shm = static_cast<uint8_t *>(map);
        c.slotBytes = m.a;
        c.mapBytes = bytes;
        if (c.wanted && !c.running)
            sendStartLocked(camera);
        mChanged.notify_all();
        return;
    }
    if (count)
        close(fd);
    if (m.type != kReady || m.slot >= kSlots)
        return;

    size_t luma = size_t(m.a) * m.b;
    bool wanted;
    std::shared_ptr<Frame> f;
    {
        std::lock_guard<std::mutex> l(mLock);
        wanted = c.wanted && c.running;
        if (c.spare && c.spare.use_count() == 1)
            f = std::move(c.spare);
        std::atomic_thread_fence(std::memory_order_acquire);
        c.spare = nullptr;
    }
    bool sane = m.a >= 16 && m.b >= 16 && m.a <= 16384 && m.b <= 16384 && !(m.a & 1) && !(m.b & 1) &&
                c.shm && luma * 3 / 2 <= c.slotBytes && m.format <= kNv21;
    if (wanted && sane) {
        if (!f)
            f = std::make_shared<Frame>();
        f->width = int(m.a);
        f->height = int(m.b);
        f->vFirst = m.format == kNv21;
        f->timestampNs = nowNs();
        f->data.resize(luma * 3 / 2);
        const uint8_t *src = c.shm + m.slot * c.slotBytes;
        if (m.format == kI420) { /* to NV12 */
            memcpy(f->data.data(), src, luma);
            const uint8_t *u = src + luma, *v = u + luma / 4;
            uint8_t *out = f->data.data() + luma;
            for (size_t i = 0; i < luma / 4; i++) {
                out[2 * i] = u[i];
                out[2 * i + 1] = v[i];
            }
        } else {
            memcpy(f->data.data(), src, luma * 3 / 2);
        }
    }
    std::lock_guard<std::mutex> l(mLock);
    if (c.stream >= 0)
        sendStreamLocked(camera, kDone, m.slot); /* the phone waits for this */
    if (!wanted || !sane || !c.wanted)
        return;
    if (!c.newest)
        ALOGI("camera %d: first picture, %ux%u, after %lld ms", camera, m.a, m.b,
              static_cast<long long>((nowNs() - c.startedNs) / 1000000));
    f->number = ++c.count;
    /* The picture before is reused once no session looks at it any more. */
    c.spare = std::const_pointer_cast<Frame>(c.newest);
    c.newest = f;
    mChanged.notify_all();
}

void AnlandSource::run()
{
    for (;;) {
        if (mBridge < 0 && !connectBridge()) {
            pollfd w = { mWake, POLLIN, 0 };
            uint64_t ignored;
            if (poll(&w, 1, 5000) > 0 && read(mWake, &ignored, sizeof(ignored)) > 0)
                usleep(100000);
            continue;
        }
        pollfd p[3 + kMax];
        int n = 0;
        p[n++] = { mWake, POLLIN, 0 };
        p[n++] = { mBridge, POLLIN, 0 };
        int cameras;
        bool running = false;
        {
            std::lock_guard<std::mutex> l(mLock);
            cameras = mCount;
            if (cameras)
                p[n++] = { mControl, POLLIN, 0 };
            for (int i = 0; i < cameras; i++) {
                p[n++] = { mCameras[i].stream, POLLIN, 0 };
                running |= mCameras[i].running;
            }
        }
        if (poll(p, nfds_t(n), running ? 500 : -1) < 0 && errno != EINTR)
            usleep(100000);
        if (p[0].revents) {
            uint64_t ignored;
            if (read(mWake, &ignored, sizeof(ignored)) < 0) { /* nothing to do */ }
        }
        if (p[1].revents && !readBridge()) {
            std::lock_guard<std::mutex> l(mLock);
            dropAllLocked();
            continue;
        }
        if (p[1].revents)
            continue; /* the descriptors may have changed */
        if (cameras && p[2].revents)
            readControl();
        for (int i = 0; i < cameras && mCount; i++)
            if (p[3 + i].revents)
                readStream(i);
        std::lock_guard<std::mutex> l(mLock);
        checkStartedLocked();
    }
}
