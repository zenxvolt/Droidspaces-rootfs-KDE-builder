/*
 * ds-camera-provider: Android's camera HAL (AIDL, Android 13) for the
 * Droidspaces Waydroid rootfs.
 *
 * Pictures come from the Anland app, which opens the phone's real cameras
 * (anland-source), and the bridge on the Linux side hands over the connection
 * to it (../src/camera-link.h). Nothing runs until an app opens a camera.
 * Android's Flashlight tile reaches the light through here too (torch.h).
 */
#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/TorchModeStatus.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <sys/system_properties.h>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../src/camera-link.h"
#include "anland-source.h"
#include "characteristics.h"
#include "log.h"
#include "session.h"
#include "torch.h"

using namespace aidl::android::hardware::camera;
using common::Status;
using common::TorchModeStatus;
using device::CameraMetadata;
using ndk::ScopedAStatus;

static const char kDevicePrefix[] = "device@1.1/internal/";
static const char kInstance[] = "android.hardware.camera.provider.ICameraProvider/internal/0";

static ScopedAStatus fail(Status s)
{
    return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(s));
}

/* Buffers can only be filled when they are those of gpu/gralloc_dmaheap.c. */
static bool gpuMode()
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get("ro.hardware.gralloc", v);
    return !strcmp(v, "gbm");
}

/* ------------------------------------------------------------------------- */

/* Tells Android about the light, in order, and never from within its calls. */
class TorchNews {
public:
    TorchNews() : mThread([this] { run(); }) {}
    void setCallback(const std::shared_ptr<provider::ICameraProviderCallback> &cb)
    {
        std::lock_guard<std::mutex> l(mLock);
        mCallback = cb;
    }
    void tell(const std::string &device, TorchModeStatus s)
    {
        std::lock_guard<std::mutex> l(mLock);
        mQueue.push_back({ device, s });
        mChanged.notify_one();
    }

private:
    void run()
    {
        std::unique_lock<std::mutex> l(mLock);
        for (;;) {
            mChanged.wait(l, [&] { return !mQueue.empty(); });
            auto item = mQueue.front();
            mQueue.pop_front();
            auto cb = mCallback;
            l.unlock();
            if (cb)
                cb->torchModeStatusChange(item.first, item.second);
            l.lock();
        }
    }
    std::mutex mLock;
    std::condition_variable mChanged;
    std::deque<std::pair<std::string, TorchModeStatus>> mQueue;
    std::shared_ptr<provider::ICameraProviderCallback> mCallback;
    std::thread mThread;
};

/* ------------------------------------------------------------------------- */

class Device : public device::BnCameraDevice {
public:
    Device(const CameraKind &kind, AnlandSource *source, Torch *torch, TorchNews *news)
        : mKind(kind), mName(kDevicePrefix + std::to_string(kind.index)), mSource(source), mTorch(torch),
          mNews(news)
    {
    }
    const std::string &name() const { return mName; }
    bool flash() const { return mKind.flash; }

    ScopedAStatus getCameraCharacteristics(CameraMetadata *out) override
    {
        characteristics(mKind, out);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getPhysicalCameraCharacteristics(const std::string &, CameraMetadata *) override
    {
        return fail(Status::ILLEGAL_ARGUMENT);
    }
    ScopedAStatus getResourceCost(common::CameraResourceCost *out) override
    {
        out->resourceCost = 100;
        return ScopedAStatus::ok();
    }
    ScopedAStatus isStreamCombinationSupported(const device::StreamConfiguration &c, bool *out) override
    {
        *out = mKind.pictures && streamsSupported(c);
        return ScopedAStatus::ok();
    }

    ScopedAStatus open(const std::shared_ptr<device::ICameraDeviceCallback> &callback,
                       std::shared_ptr<device::ICameraDeviceSession> *out) override
    {
        if (!callback)
            return fail(Status::ILLEGAL_ARGUMENT);
        if (!mKind.pictures) {
            ALOGE("camera %d: pictures need the GPU mode", mKind.index);
            return fail(Status::CAMERA_DISCONNECTED);
        }
        {
            std::lock_guard<std::mutex> l(mLock);
            if (mInUse)
                return fail(Status::CAMERA_IN_USE);
            mInUse = true;
        }
        /* Right after the app was opened its cameras may not be there yet. */
        if (!mSource->waitFor(mKind.index, 1500)) {
            ALOGE("camera %d: the Anland app does not share it. Its camera switch and the camera "
                  "permission must be on", mKind.index);
            release();
            return fail(Status::CAMERA_DISCONNECTED);
        }
        if (mKind.flash) {
            mTorch->set(false);
            mNews->tell(mName, TorchModeStatus::NOT_AVAILABLE);
        }
        ALOGI("camera %d: opened", mKind.index);
        *out = ndk::SharedRefBase::make<Session>(mKind, mSource, mKind.flash ? mTorch : nullptr, callback, [this] {
            ALOGI("camera %d: closed", mKind.index);
            release();
            if (mKind.flash)
                mNews->tell(mName, TorchModeStatus::AVAILABLE_OFF);
        });
        return ScopedAStatus::ok();
    }
    ScopedAStatus openInjectionSession(const std::shared_ptr<device::ICameraDeviceCallback> &,
                                       std::shared_ptr<device::ICameraInjectionSession> *) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }

    ScopedAStatus setTorchMode(bool on) override
    {
        if (!mKind.flash)
            return fail(Status::OPERATION_NOT_SUPPORTED);
        std::lock_guard<std::mutex> l(mLock);
        if (mInUse)
            return fail(Status::CAMERA_IN_USE);
        if (!mTorch->set(on))
            return fail(Status::INTERNAL_ERROR);
        ALOGI("torch %s", on ? "on" : "off");
        mNews->tell(mName, on ? TorchModeStatus::AVAILABLE_ON : TorchModeStatus::AVAILABLE_OFF);
        return ScopedAStatus::ok();
    }
    ScopedAStatus turnOnTorchWithStrengthLevel(int32_t) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus getTorchStrengthLevel(int32_t *) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }

private:
    void release()
    {
        std::lock_guard<std::mutex> l(mLock);
        mInUse = false;
    }
    const CameraKind mKind;
    const std::string mName;
    AnlandSource *mSource;
    Torch *mTorch;
    TorchNews *mNews;
    std::mutex mLock;
    bool mInUse = false;
};

/* ------------------------------------------------------------------------- */

class Provider : public provider::BnCameraProvider {
public:
    explicit Provider(const char *torchDir, const char *link) : mTorch(torchDir), mSource(link)
    {
        mTorch.set(false);
        bool pictures = gpuMode();
        /* The app lists a phone's cameras in Android's order: back, front. */
        for (int i = 0; i < 2; i++) {
            CameraKind kind = { i, i == 1, i == 0 && mTorch.present(), pictures };
            if (pictures || kind.flash)
                mDevices.push_back(ndk::SharedRefBase::make<Device>(kind, &mSource, &mTorch, &mNews));
        }
        ALOGI("%zu camera(s), %s", mDevices.size(), pictures ? "with pictures" : "without pictures");
    }
    ScopedAStatus setCallback(const std::shared_ptr<provider::ICameraProviderCallback> &cb) override
    {
        if (!cb)
            return fail(Status::ILLEGAL_ARGUMENT);
        mNews.setCallback(cb);
        for (auto &d : mDevices)
            if (d->flash())
                mNews.tell(d->name(), TorchModeStatus::AVAILABLE_OFF);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getVendorTags(std::vector<common::VendorTagSection> *out) override
    {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraIdList(std::vector<std::string> *out) override
    {
        out->clear();
        for (auto &d : mDevices)
            out->push_back(d->name());
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraDeviceInterface(const std::string &name,
                                           std::shared_ptr<device::ICameraDevice> *out) override
    {
        for (auto &d : mDevices)
            if (d->name() == name) {
                *out = d;
                return ScopedAStatus::ok();
            }
        return fail(Status::ILLEGAL_ARGUMENT);
    }
    ScopedAStatus notifyDeviceStateChange(int64_t) override { return ScopedAStatus::ok(); }
    ScopedAStatus getConcurrentCameraIds(
        std::vector<provider::ConcurrentCameraIdCombination> *out) override
    {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus isConcurrentStreamCombinationSupported(
        const std::vector<provider::CameraIdAndStreamCombination> &, bool *out) override
    {
        *out = false;
        return ScopedAStatus::ok();
    }

private:
    Torch mTorch;
    AnlandSource mSource;
    TorchNews mNews;
    std::vector<std::shared_ptr<Device>> mDevices;
};

int main(int argc, char **argv)
{
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto provider = ndk::SharedRefBase::make<Provider>(argc > 1 ? argv[1] : "/dev/ds-torch",
                                                       argc > 2 ? argv[2] : CAMERA_LINK_PATH);
    binder_status_t rc = AServiceManager_addService(provider->asBinder().get(), kInstance);
    if (rc != STATUS_OK) {
        ALOGE("cannot register %s: %d", kInstance, rc);
        return 1;
    }
    ALOGI("camera provider ready");
    ABinderProcess_startThreadPool();
    ABinderProcess_joinThreadPool();
    return 1;
}
