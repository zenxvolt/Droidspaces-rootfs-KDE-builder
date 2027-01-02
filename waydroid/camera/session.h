/* A camera in use by an app. */
#pragma once

#include <aidl/android/hardware/camera/device/BnCameraDeviceSession.h>
#include <aidl/android/hardware/camera/device/ICameraDeviceCallback.h>

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "anland-source.h"
#include "characteristics.h"
#include "metadata.h"
#include "picture.h"
#include "torch.h"

namespace dev = aidl::android::hardware::camera::device;

/* One of Android's graphics buffers, mapped. */
class Buffer {
public:
    static std::shared_ptr<Buffer> import(const aidl::android::hardware::common::NativeHandle &h);
    ~Buffer();
    void begin() { sync(true); }
    void end() { sync(false); }
    uint8_t *data = nullptr;
    size_t size = 0, stride = 0;
    int width = 0, height = 0, format = 0;

private:
    void sync(bool start);
    int mFd = -1;
};

class Session : public dev::BnCameraDeviceSession {
public:
    Session(const CameraKind &kind, AnlandSource *source, Torch *torch,
            std::shared_ptr<dev::ICameraDeviceCallback> callback, std::function<void()> closed);
    ~Session() override;

    ndk::ScopedAStatus close() override;
    ndk::ScopedAStatus configureStreams(const dev::StreamConfiguration &c,
                                        std::vector<dev::HalStream> *out) override;
    ndk::ScopedAStatus constructDefaultRequestSettings(dev::RequestTemplate type,
                                                       dev::CameraMetadata *out) override;
    ndk::ScopedAStatus flush() override;
    using Queue = aidl::android::hardware::common::fmq::MQDescriptor<
        int8_t, aidl::android::hardware::common::fmq::SynchronizedReadWrite>;
    ndk::ScopedAStatus getCaptureRequestMetadataQueue(Queue *out) override;
    ndk::ScopedAStatus getCaptureResultMetadataQueue(Queue *out) override;
    ndk::ScopedAStatus isReconfigurationRequired(const dev::CameraMetadata &, const dev::CameraMetadata &,
                                                 bool *out) override;
    ndk::ScopedAStatus processCaptureRequest(const std::vector<dev::CaptureRequest> &requests,
                                             const std::vector<dev::BufferCache> &remove,
                                             int32_t *out) override;
    ndk::ScopedAStatus signalStreamFlush(const std::vector<int32_t> &, int32_t) override;
    ndk::ScopedAStatus switchToOffline(const std::vector<int32_t> &, dev::CameraOfflineSessionInfo *,
                                       std::shared_ptr<dev::ICameraOfflineSession> *) override;
    ndk::ScopedAStatus repeatingRequestEnd(int32_t, const std::vector<int32_t> &) override;

private:
    struct Output {
        int32_t streamId;
        int64_t bufferId;
        std::shared_ptr<Buffer> buffer;
        ndk::ScopedFileDescriptor fence;
        Size size;
        int32_t format;
    };
    struct Request {
        int32_t number;
        std::shared_ptr<const Metadata> settings;
        std::vector<Output> outputs;
    };
    struct Photo {
        int32_t number;
        std::shared_ptr<const Frame> frame;
        Crop crop;
        int quality, orientation;
        Output output;
    };

    void work();
    void develop();
    void handle(Request &r);
    std::shared_ptr<const Frame> nextFrame(int count = 1);
    bool interrupted();
    void drain();
    void shutDown();
    void fail(Request &r);
    bool fill(const Output &o, const Frame &f, const Crop &c);
    void light(bool on);
    void result(const Request &r, const Frame &f, bool fired, dev::CaptureResult *out);
    void send(std::vector<dev::CaptureResult> results);
    void notifyError(int32_t number, int32_t stream, dev::ErrorCode code);

    const CameraKind mKind;
    AnlandSource *mSource;
    Torch *mTorch;
    std::shared_ptr<dev::ICameraDeviceCallback> mCallback;
    std::function<void()> mClosed;

    std::mutex mLock;
    std::condition_variable mChanged;
    std::map<int32_t, dev::Stream> mStreams;
    std::map<std::pair<int32_t, int64_t>, std::shared_ptr<Buffer>> mBuffers;
    std::shared_ptr<const Metadata> mSettings;
    std::deque<Request> mRequests;
    std::deque<Photo> mPhotos;
    bool mBusy = false, mDeveloping = false, mFlushing = false, mExit = false, mClosing = false;

    /* Only for the thread that works on requests. */
    uint64_t mLastFrame = 0;
    bool mLight = false, mDark = false, mBroken = false;
    int mFocusMode = -1;
    uint8_t mFocusState = 0;

    std::thread mWorker, mDeveloper;
};
