/* See session.h. */
#include "session.h"

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/device/CameraBlob.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <algorithm>

using aidl::android::hardware::camera::common::Status;
using aidl::android::hardware::common::NativeHandle;
using aidl::android::hardware::graphics::common::BufferUsage;
using aidl::android::hardware::graphics::common::PixelFormat;
using ndk::ScopedAStatus;

static ScopedAStatus failure(Status s)
{
    return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(s));
}

/* ------------------------------------------------------------------------- */
/* Buffers                                                                   */
/* ------------------------------------------------------------------------- */

/* The handle is the one of gpu/gralloc_dmaheap.c: a dma-buf and these numbers. */
std::shared_ptr<Buffer> Buffer::import(const NativeHandle &h)
{
    constexpr int kMagic = 0x60585350;
    if (h.fds.size() != 1 || h.ints.size() < 7 || h.ints[0] != kMagic) {
        ALOGE("unknown kind of buffer (%zu fds, %zu ints)", h.fds.size(), h.ints.size());
        return nullptr;
    }
    auto b = std::make_shared<Buffer>();
    b->width = h.ints[2];
    b->height = h.ints[3];
    b->format = h.ints[4];
    b->stride = size_t(h.ints[6]);
    b->mFd = fcntl(h.fds[0].get(), F_DUPFD_CLOEXEC, 0);
    off_t size = lseek(b->mFd, 0, SEEK_END);
    if (size <= 0)
        return nullptr;
    void *map = mmap(nullptr, size_t(size), PROT_READ | PROT_WRITE, MAP_SHARED, b->mFd, 0);
    if (map == MAP_FAILED) {
        ALOGE("cannot map a buffer: %s", strerror(errno));
        return nullptr;
    }
    b->data = static_cast<uint8_t *>(map);
    b->size = size_t(size);
    return b;
}

Buffer::~Buffer()
{
    if (data)
        munmap(data, size);
    if (mFd >= 0)
        ::close(mFd);
}

void Buffer::sync(bool start)
{
    dma_buf_sync s = { uint64_t(DMA_BUF_SYNC_WRITE | (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END)) };
    while (ioctl(mFd, DMA_BUF_IOCTL_SYNC, &s) < 0 && (errno == EINTR || errno == EAGAIN)) {
    }
}

static dev::StreamBuffer done(int32_t stream, int64_t id, bool ok)
{
    dev::StreamBuffer b;
    b.streamId = stream;
    b.bufferId = id;
    b.status = ok ? dev::BufferStatus::OK : dev::BufferStatus::ERROR;
    return b;
}

static dev::CaptureResult emptyResult(int32_t number)
{
    dev::CaptureResult r;
    r.frameNumber = number;
    r.inputBuffer.streamId = -1;
    return r;
}

/* ------------------------------------------------------------------------- */
/* What Android calls                                                        */
/* ------------------------------------------------------------------------- */

Session::Session(const CameraKind &kind, AnlandSource *source, Torch *torch,
                 std::shared_ptr<dev::ICameraDeviceCallback> callback, std::function<void()> closed)
    : mKind(kind), mSource(source), mTorch(torch), mCallback(std::move(callback)),
      mClosed(std::move(closed))
{
    mWorker = std::thread([this] { work(); });
    mDeveloper = std::thread([this] { develop(); });
}

Session::~Session() { shutDown(); }

ScopedAStatus Session::close()
{
    shutDown();
    return ScopedAStatus::ok();
}

void Session::shutDown()
{
    {
        std::lock_guard<std::mutex> l(mLock);
        if (mClosing)
            return;
        mClosing = true;
    }
    drain();
    {
        std::lock_guard<std::mutex> l(mLock);
        mExit = true;
        mChanged.notify_all();
    }
    mWorker.join();
    mDeveloper.join();
    mSource->stop(mKind.index);
    light(false);
    mBuffers.clear();
    mClosed();
}

/* Every request that is still open fails now; photos are finished. */
void Session::drain()
{
    std::unique_lock<std::mutex> l(mLock);
    mFlushing = true;
    mChanged.notify_all();
    mChanged.wait(l, [&] { return mRequests.empty() && !mBusy && mPhotos.empty() && !mDeveloping; });
    mFlushing = false;
}

ScopedAStatus Session::flush()
{
    drain();
    return ScopedAStatus::ok();
}

ScopedAStatus Session::configureStreams(const dev::StreamConfiguration &c, std::vector<dev::HalStream> *out)
{
    if (!streamsSupported(c)) {
        ALOGE("camera %d: an app wants streams that do not exist", mKind.index);
        return failure(Status::ILLEGAL_ARGUMENT);
    }
    Size need = { 640, 480 };
    out->clear();
    {
        std::lock_guard<std::mutex> l(mLock);
        if (mClosing)
            return failure(Status::INTERNAL_ERROR);
        if (!mRequests.empty() || mBusy || !mPhotos.empty() || mDeveloping)
            return failure(Status::INTERNAL_ERROR);
        mStreams.clear();
        for (const dev::Stream &s : c.streams) {
            mStreams[s.id] = s;
            need.w = std::max(need.w, s.width);
            need.h = std::max(need.h, s.height);
            dev::HalStream h;
            h.id = s.id;
            h.overrideFormat = int32_t(s.format) == HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED
                                   ? PixelFormat(HAL_PIXEL_FORMAT_RGBA_8888)
                                   : s.format;
            h.producerUsage = BufferUsage(int64_t(BufferUsage::CPU_WRITE_OFTEN) |
                                          int64_t(BufferUsage::CAMERA_OUTPUT));
            h.maxBuffers = 4;
            h.overrideDataSpace = s.dataSpace;
            ALOGI("camera %d: stream %d, %dx%d, format 0x%x", mKind.index, s.id, s.width, s.height,
                  int(s.format));
            out->push_back(std::move(h));
        }
        for (auto i = mBuffers.begin(); i != mBuffers.end();)
            i = mStreams.count(i->first.first) ? std::next(i) : mBuffers.erase(i);
        mSettings = nullptr;
    }

    /* The smallest size that is enough for all; the others in case the phone
     * does not have it. */
    Size best = pictureSizes().front();
    for (Size s : pictureSizes())
        if (s.w >= need.w && s.h >= need.h && s.w * s.h < best.w * best.h)
            best = s;
    std::vector<Size> sizes = { best };
    for (Size s : { Size{ 1920, 1080 }, Size{ 1280, 720 }, Size{ 640, 480 } })
        if (!(s == best))
            sizes.push_back(s);
    mSource->start(mKind.index, sizes);
    return ScopedAStatus::ok();
}

ScopedAStatus Session::constructDefaultRequestSettings(dev::RequestTemplate type, dev::CameraMetadata *out)
{
    return defaultRequest(mKind, type, out) ? ScopedAStatus::ok() : failure(Status::ILLEGAL_ARGUMENT);
}

/* No shared-memory queues: all metadata goes through binder. */
ScopedAStatus Session::getCaptureRequestMetadataQueue(Queue *out)
{
    *out = Queue();
    return ScopedAStatus::ok();
}

ScopedAStatus Session::getCaptureResultMetadataQueue(Queue *out)
{
    *out = Queue();
    return ScopedAStatus::ok();
}

ScopedAStatus Session::isReconfigurationRequired(const dev::CameraMetadata &, const dev::CameraMetadata &,
                                                 bool *out)
{
    *out = false;
    return ScopedAStatus::ok();
}

ScopedAStatus Session::signalStreamFlush(const std::vector<int32_t> &, int32_t) { return ScopedAStatus::ok(); }

ScopedAStatus Session::switchToOffline(const std::vector<int32_t> &, dev::CameraOfflineSessionInfo *,
                                       std::shared_ptr<dev::ICameraOfflineSession> *)
{
    return failure(Status::OPERATION_NOT_SUPPORTED);
}

ScopedAStatus Session::repeatingRequestEnd(int32_t, const std::vector<int32_t> &) { return ScopedAStatus::ok(); }

ScopedAStatus Session::processCaptureRequest(const std::vector<dev::CaptureRequest> &requests,
                                             const std::vector<dev::BufferCache> &remove, int32_t *out)
{
    *out = 0;
    std::lock_guard<std::mutex> l(mLock);
    if (mClosing)
        return failure(Status::INTERNAL_ERROR);
    for (const dev::BufferCache &b : remove)
        mBuffers.erase({ b.streamId, b.bufferId });
    for (const dev::CaptureRequest &in : requests) {
        if (in.fmqSettingsSize > 0 || in.inputBuffer.streamId != -1 || in.outputBuffers.empty())
            return failure(Status::ILLEGAL_ARGUMENT);
        if (!in.settings.metadata.empty()) {
            auto m = std::make_shared<Metadata>();
            if (!m->append(in.settings.metadata))
                return failure(Status::ILLEGAL_ARGUMENT);
            mSettings = m;
        }
        if (!mSettings)
            return failure(Status::ILLEGAL_ARGUMENT);
        Request r;
        r.number = in.frameNumber;
        r.settings = mSettings;
        for (const dev::StreamBuffer &b : in.outputBuffers) {
            auto s = mStreams.find(b.streamId);
            if (s == mStreams.end())
                return failure(Status::ILLEGAL_ARGUMENT);
            auto key = std::make_pair(b.streamId, b.bufferId);
            auto known = mBuffers.find(key);
            if (known == mBuffers.end()) {
                auto fresh = Buffer::import(b.buffer);
                if (!fresh)
                    return failure(Status::INTERNAL_ERROR);
                known = mBuffers.emplace(key, std::move(fresh)).first;
            }
            Output o;
            o.streamId = b.streamId;
            o.bufferId = b.bufferId;
            o.buffer = known->second;
            o.size = { s->second.width, s->second.height };
            o.format = int32_t(s->second.format);
            if (!b.acquireFence.fds.empty())
                o.fence = ndk::ScopedFileDescriptor(
                    fcntl(b.acquireFence.fds[0].get(), F_DUPFD_CLOEXEC, 0));
            r.outputs.push_back(std::move(o));
        }
        mRequests.push_back(std::move(r));
        ++*out;
    }
    mChanged.notify_all();
    return ScopedAStatus::ok();
}

/* ------------------------------------------------------------------------- */
/* The thread that answers the requests                                      */
/* ------------------------------------------------------------------------- */

void Session::work()
{
    std::unique_lock<std::mutex> l(mLock);
    for (;;) {
        mChanged.wait(l, [&] { return mExit || !mRequests.empty(); });
        if (mRequests.empty())
            return;
        Request r = std::move(mRequests.front());
        mRequests.pop_front();
        mBusy = true;
        l.unlock();
        handle(r);
        r = Request();
        l.lock();
        mBusy = false;
        mChanged.notify_all();
    }
}

bool Session::interrupted()
{
    std::lock_guard<std::mutex> l(mLock);
    return mFlushing || mExit;
}

/* The count-th new picture from now. */
std::shared_ptr<const Frame> Session::nextFrame(int count)
{
    /* Long enough for the phone to try two sizes, or for the user to come back
     * to the Anland app. */
    constexpr int kSliceMs = 100, kSlices = 80;
    std::shared_ptr<const Frame> f;
    for (int i = 0; i < kSlices && !interrupted(); i++) {
        f = mSource->next(mKind.index, mLastFrame, kSliceMs);
        if (!f)
            continue;
        mLastFrame = f->number;
        i = 0;
        if (--count == 0)
            return f;
    }
    return nullptr;
}

static bool looksDark(const Frame &f)
{
    uint64_t sum = 0, n = 0;
    for (int y = 0; y < f.height; y += 16)
        for (int x = 0; x < f.width; x += 16, n++)
            sum += f.y()[size_t(y) * f.width + x];
    return n && sum / n < 45;
}

void Session::light(bool on)
{
    if (on == mLight || !mTorch)
        return;
    mTorch->set(on);
    mLight = on;
}

void Session::handle(Request &r)
{
    if (interrupted() || mBroken) {
        fail(r);
        return;
    }
    const Metadata &m = *r.settings;
    bool photo = false;
    for (const Output &o : r.outputs)
        photo |= o.format == HAL_PIXEL_FORMAT_BLOB;

    int ae = m.get(ANDROID_CONTROL_AE_MODE, ANDROID_CONTROL_AE_MODE_ON);
    bool still = photo || m.get(ANDROID_CONTROL_CAPTURE_INTENT, 0) == ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE;
    bool torch = m.get(ANDROID_FLASH_MODE, 0) == ANDROID_FLASH_MODE_TORCH && ae == ANDROID_CONTROL_AE_MODE_ON;
    bool flash = still && (ae == ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH ||
                           (ae == ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH && mDark));
    if (!mTorch)
        torch = flash = false;
    bool wasOn = mLight;
    light(torch || flash);
    /* The phone needs a moment to adjust to the new light. */
    std::shared_ptr<const Frame> f = nextFrame(flash && !wasOn ? 15 : 1);
    if (flash && !torch)
        light(false);
    if (!f) {
        bool gone = !interrupted();
        fail(r);
        if (gone) {
            ALOGE("camera %d: no more pictures", mKind.index);
            mBroken = true;
            notifyError(0, -1, dev::ErrorCode::ERROR_DEVICE);
        }
        return;
    }
    if (!torch && !flash)
        mDark = looksDark(*f);

    std::vector<dev::NotifyMsg> msgs(1);
    dev::ShutterMsg s;
    s.frameNumber = r.number;
    s.timestamp = s.readoutTimestamp = f->timestampNs;
    msgs[0].set<dev::NotifyMsg::Tag::shutter>(s);
    mCallback->notify(msgs);

    float zoom = 1, offX = 0, offY = 0;
    auto region = m.ints(ANDROID_SCALER_CROP_REGION);
    if (region.size() == 4 && region[2] > 0 && region[3] > 0) {
        zoom = std::min(float(kActiveWidth) / region[2], float(kActiveHeight) / region[3]);
        offX = (region[0] + region[2] * 0.5f - kActiveWidth * 0.5f) / kActiveWidth;
        offY = (region[1] + region[3] * 0.5f - kActiveHeight * 0.5f) / kActiveWidth;
    }

    std::vector<Photo> photos;
    std::vector<dev::CaptureResult> results;
    results.push_back(emptyResult(r.number));
    result(r, *f, flash, &results[0]);
    for (Output &o : r.outputs) {
        Crop c = cropFor(*f, o.size.w, o.size.h, zoom, offX, offY);
        if (o.format == HAL_PIXEL_FORMAT_BLOB) {
            photos.push_back({ r.number, f, c, m.get(ANDROID_JPEG_QUALITY, 92),
                               m.get(ANDROID_JPEG_ORIENTATION, 0), std::move(o) });
            continue;
        }
        bool ok = fill(o, *f, c);
        if (!ok)
            notifyError(r.number, o.streamId, dev::ErrorCode::ERROR_BUFFER);
        results[0].outputBuffers.push_back(done(o.streamId, o.bufferId, ok));
    }
    send(std::move(results));
    std::lock_guard<std::mutex> l(mLock);
    for (Photo &p : photos)
        mPhotos.push_back(std::move(p));
    mChanged.notify_all();
}

static void waitFence(const ndk::ScopedFileDescriptor &fence)
{
    if (fence.get() < 0)
        return;
    pollfd p = { fence.get(), POLLIN, 0 };
    if (poll(&p, 1, 1000) == 0)
        ALOGE("a buffer is still in use after a second");
}

bool Session::fill(const Output &o, const Frame &f, const Crop &c)
{
    Buffer &b = *o.buffer;
    waitFence(o.fence);
    size_t rows = size_t(o.size.h), width = size_t(o.size.w);
    bool yuv = o.format == HAL_PIXEL_FORMAT_YCBCR_420_888;
    if (b.width < o.size.w || b.height < o.size.h || b.stride < (yuv ? width : width * 4) ||
        b.size < (yuv ? b.stride * (size_t(b.height) + rows / 2) : b.stride * rows) ||
        b.format != (yuv ? HAL_PIXEL_FORMAT_YCBCR_420_888 : HAL_PIXEL_FORMAT_RGBA_8888)) {
        ALOGE("stream %d: odd buffer %dx%d, format 0x%x, stride %zu", o.streamId, b.width, b.height, b.format,
              b.stride);
        return false;
    }
    b.begin();
    if (yuv)
        toNv12(f, c, o.size.w, o.size.h, b.data, b.stride, b.data + b.stride * b.height, b.stride);
    else
        toRgba(f, c, o.size.w, o.size.h, b.data, b.stride);
    b.end();
    return true;
}

void Session::result(const Request &r, const Frame &f, bool fired, dev::CaptureResult *out)
{
    Metadata m;
    const Metadata &in = *r.settings;
    m.append(in);

    int mode = in.get(ANDROID_CONTROL_AF_MODE, ANDROID_CONTROL_AF_MODE_OFF);
    int trigger = in.get(ANDROID_CONTROL_AF_TRIGGER, ANDROID_CONTROL_AF_TRIGGER_IDLE);
    bool continuous = mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE ||
                      mode == ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO;
    uint8_t rest = continuous ? ANDROID_CONTROL_AF_STATE_PASSIVE_FOCUSED : ANDROID_CONTROL_AF_STATE_INACTIVE;
    if (mode != mFocusMode || trigger == ANDROID_CONTROL_AF_TRIGGER_CANCEL)
        mFocusState = rest;
    if (trigger == ANDROID_CONTROL_AF_TRIGGER_START && mode != ANDROID_CONTROL_AF_MODE_OFF)
        mFocusState = ANDROID_CONTROL_AF_STATE_FOCUSED_LOCKED;
    mFocusMode = mode;

    bool measuring = in.get(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, 0) ==
                     ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_START;
    bool needsFlash = mTorch && mDark && in.get(ANDROID_CONTROL_AE_MODE, 0) == ANDROID_CONTROL_AE_MODE_ON;
    m.u8(ANDROID_CONTROL_AE_STATE, { uint8_t(measuring    ? ANDROID_CONTROL_AE_STATE_PRECAPTURE
                                             : needsFlash ? ANDROID_CONTROL_AE_STATE_FLASH_REQUIRED
                                                          : ANDROID_CONTROL_AE_STATE_CONVERGED) });
    m.u8(ANDROID_CONTROL_AF_STATE, { mFocusState });
    m.u8(ANDROID_CONTROL_AWB_STATE, { ANDROID_CONTROL_AWB_STATE_CONVERGED });
    m.u8(ANDROID_FLASH_STATE, { uint8_t(!mTorch          ? ANDROID_FLASH_STATE_UNAVAILABLE
                                        : mLight || fired ? ANDROID_FLASH_STATE_FIRED
                                                          : ANDROID_FLASH_STATE_READY) });
    m.u8(ANDROID_LENS_STATE, { ANDROID_LENS_STATE_STATIONARY });
    m.u8(ANDROID_REQUEST_PIPELINE_DEPTH, { 2 });
    m.i64(ANDROID_SENSOR_TIMESTAMP, { f.timestampNs });
    m.u8(ANDROID_STATISTICS_LENS_SHADING_MAP_MODE, { ANDROID_STATISTICS_LENS_SHADING_MAP_MODE_OFF });
    m.u8(ANDROID_STATISTICS_SCENE_FLICKER, { ANDROID_STATISTICS_SCENE_FLICKER_NONE });
    m.copyTo(&out->result);
    out->partialResult = 1;
}

void Session::fail(Request &r)
{
    notifyError(r.number, -1, dev::ErrorCode::ERROR_REQUEST);
    std::vector<dev::CaptureResult> results;
    results.push_back(emptyResult(r.number));
    for (const Output &o : r.outputs)
        results[0].outputBuffers.push_back(done(o.streamId, o.bufferId, false));
    send(std::move(results));
}

void Session::notifyError(int32_t number, int32_t stream, dev::ErrorCode code)
{
    std::vector<dev::NotifyMsg> msgs(1);
    dev::ErrorMsg e;
    e.frameNumber = number;
    e.errorStreamId = stream;
    e.errorCode = code;
    msgs[0].set<dev::NotifyMsg::Tag::error>(e);
    mCallback->notify(msgs);
}

void Session::send(std::vector<dev::CaptureResult> results)
{
    ScopedAStatus s = mCallback->processCaptureResult(results);
    if (!s.isOk())
        ALOGE("camera %d: Android did not take a result: %s", mKind.index, s.getDescription().c_str());
}

/* ------------------------------------------------------------------------- */
/* The thread that makes JPEG files, so that the preview goes on meanwhile   */
/* ------------------------------------------------------------------------- */

void Session::develop()
{
    std::unique_lock<std::mutex> l(mLock);
    for (;;) {
        mChanged.wait(l, [&] { return mExit || !mPhotos.empty(); });
        if (mPhotos.empty())
            return;
        Photo p = std::move(mPhotos.front());
        mPhotos.pop_front();
        mDeveloping = true;
        l.unlock();

        Buffer &b = *p.output.buffer;
        struct {
            int32_t id, size;
        } end = { int32_t(dev::CameraBlobId::JPEG), 0 };
        static_assert(sizeof(end) == 8);
        size_t room = std::min(b.size, size_t(std::max(b.width, 0)));
        bool ok = room > sizeof(end);
        if (ok) {
            auto jpeg = toJpeg(*p.frame, p.crop, p.output.size.w, p.output.size.h, p.quality,
                               p.orientation, room - sizeof(end));
            ok = !jpeg.empty();
            if (ok) {
                waitFence(p.output.fence);
                end.size = int32_t(jpeg.size());
                b.begin();
                memcpy(b.data, jpeg.data(), jpeg.size());
                memcpy(b.data + room - sizeof(end), &end, sizeof(end));
                b.end();
                ALOGI("camera %d: photo %dx%d, %zu bytes", mKind.index, p.output.size.w, p.output.size.h,
                      jpeg.size());
            }
        }
        if (!ok)
            notifyError(p.number, p.output.streamId, dev::ErrorCode::ERROR_BUFFER);
        std::vector<dev::CaptureResult> results;
        results.push_back(emptyResult(p.number));
        results[0].outputBuffers.push_back(done(p.output.streamId, p.output.bufferId, ok));
        send(std::move(results));
        p = Photo();
        l.lock();
        mDeveloping = false;
        mChanged.notify_all();
    }
}
