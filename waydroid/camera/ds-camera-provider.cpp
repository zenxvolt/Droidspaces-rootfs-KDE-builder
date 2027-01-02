/*
 * ds-camera-provider: Android's camera HAL (AIDL, Android 13) for the
 * Droidspaces Waydroid rootfs.
 *
 * First stage: one back camera that exists for its torch. Android's Flashlight
 * tile and torch apps reach the light only through the camera service, which
 * asks a provider like this one. Opening the camera is refused for now.
 *
 * The light is a directory with the phone's LED-class files (/dev/ds-torch,
 * prepared by /sbin/init): torch_N sets the current, switch_N turns it on.
 */
#define LOG_TAG "ds-camera"

#include <aidl/android/hardware/camera/common/Status.h>
#include <aidl/android/hardware/camera/common/TorchModeStatus.h>
#include <aidl/android/hardware/camera/device/BnCameraDevice.h>
#include <aidl/android/hardware/camera/provider/BnCameraProvider.h>
#include <android/binder_manager.h>
#include <android/binder_process.h>
#include <android/log.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <system/camera_metadata.h>
#include <unistd.h>

#include <mutex>
#include <string>
#include <vector>

#define ALOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define ALOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

/* system/graphics.h */
enum : int32_t {
    HAL_PIXEL_FORMAT_BLOB = 0x21,
    HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED = 0x22,
    HAL_PIXEL_FORMAT_YCBCR_420_888 = 0x23,
};

using namespace aidl::android::hardware::camera;
using common::Status;
using common::TorchModeStatus;
using device::CameraMetadata;
using ndk::ScopedAStatus;

static const char kDevice[] = "device@1.1/internal/0";
static const char kInstance[] = "android.hardware.camera.provider.ICameraProvider/internal/0";

static ScopedAStatus fail(Status s)
{
    return ScopedAStatus::fromServiceSpecificError(static_cast<int32_t>(s));
}

/* ------------------------------------------------------------------------- */

class Torch {
public:
    explicit Torch(const char *dir) : mDir(dir)
    {
        DIR *d = opendir(dir);
        while (dirent *e = d ? readdir(d) : nullptr) {
            if (!strncmp(e->d_name, "torch_", 6))
                mLights.push_back(e->d_name);
            else if (!strncmp(e->d_name, "switch_", 7))
                mSwitches.push_back(e->d_name);
        }
        if (d)
            closedir(d);
        ALOGI("torch: %zu light(s), %zu switch(es) in %s", mLights.size(), mSwitches.size(), dir);
    }
    bool present() const { return !mLights.empty(); }
    bool set(bool on)
    {
        bool ok = true;
        if (on)
            for (auto &l : mLights)
                ok &= write(l, kCurrent);
        for (auto &s : mSwitches)
            ok &= write(s, on ? 1 : 0);
        if (!on && mSwitches.empty())
            for (auto &l : mLights)
                ok &= write(l, 0);
        return ok;
    }

private:
    static constexpr int kCurrent = 65; /* mA; what a Poco F5 uses for its own torch */
    bool write(const std::string &name, int value)
    {
        std::string path = mDir + "/" + name + "/brightness";
        int fd = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        char text[16];
        int n = snprintf(text, sizeof(text), "%d\n", value);
        bool ok = fd >= 0 && ::write(fd, text, n) == n;
        if (!ok)
            ALOGE("torch: cannot write %s: %s", path.c_str(), strerror(errno));
        if (fd >= 0)
            close(fd);
        return ok;
    }
    std::string mDir;
    std::vector<std::string> mLights, mSwitches;
};

/* ------------------------------------------------------------------------- */

class Metadata {
public:
    Metadata() : mBuf(allocate_camera_metadata(80, 4096)) {}
    ~Metadata() { free_camera_metadata(mBuf); }
    template <typename T> void add(uint32_t tag, const std::vector<T> &v)
    {
        int rc = add_camera_metadata_entry(mBuf, tag, v.data(), v.size());
        if (rc)
            ALOGE("metadata: cannot add tag 0x%x: %d", tag, rc);
    }
    void u8(uint32_t tag, std::vector<uint8_t> v) { add(tag, v); }
    void i32(uint32_t tag, std::vector<int32_t> v) { add(tag, v); }
    void i64(uint32_t tag, std::vector<int64_t> v) { add(tag, v); }
    void f32(uint32_t tag, std::vector<float> v) { add(tag, v); }
    void copyTo(CameraMetadata *out)
    {
        sort_camera_metadata(mBuf);
        size_t size = get_camera_metadata_compact_size(mBuf);
        out->metadata.resize(size);
        copy_camera_metadata(out->metadata.data(), size, mBuf);
    }

private:
    camera_metadata_t *mBuf;
};

static void characteristics(bool torch, CameraMetadata *out)
{
    const int32_t w = 1280, h = 720;
    Metadata m;
    m.u8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, { ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_EXTERNAL });
    m.u8(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
         { ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE });
    m.u8(ANDROID_LENS_FACING, { ANDROID_LENS_FACING_BACK });
    m.i32(ANDROID_SENSOR_ORIENTATION, { 90 });
    m.u8(ANDROID_FLASH_INFO_AVAILABLE,
         { uint8_t(torch ? ANDROID_FLASH_INFO_AVAILABLE_TRUE : ANDROID_FLASH_INFO_AVAILABLE_FALSE) });
    m.i32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, { 0, 0, w, h });
    m.i32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, { 0, 0, w, h });
    m.i32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, { w, h });
    m.f32(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, { 5.0f, 2.8f });
    m.u8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, { ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN });
    m.f32(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, { 4.3f });
    m.i32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, { 15, 30, 30, 30 });
    m.u8(ANDROID_CONTROL_AE_AVAILABLE_MODES, { ANDROID_CONTROL_AE_MODE_ON });
    m.u8(ANDROID_CONTROL_AF_AVAILABLE_MODES, { ANDROID_CONTROL_AF_MODE_OFF });
    m.u8(ANDROID_CONTROL_AWB_AVAILABLE_MODES, { ANDROID_CONTROL_AWB_MODE_AUTO });
    m.u8(ANDROID_CONTROL_AVAILABLE_MODES, { ANDROID_CONTROL_MODE_AUTO });
    m.i32(ANDROID_CONTROL_MAX_REGIONS, { 0, 0, 0 });
    m.f32(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, { 1.0f });
    m.i32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, { 0, 2, 1 });
    m.i32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, { 1 });
    m.u8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, { 4 });
    m.i32(ANDROID_SYNC_MAX_LATENCY, { ANDROID_SYNC_MAX_LATENCY_UNKNOWN });
    m.i32(ANDROID_JPEG_MAX_SIZE, { w * h * 3 });
    m.i32(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, { 0, 0, 320, 180 });
    std::vector<int32_t> configs;
    std::vector<int64_t> durations, stalls;
    for (int32_t f : { HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, HAL_PIXEL_FORMAT_YCBCR_420_888,
                       HAL_PIXEL_FORMAT_BLOB }) {
        configs.insert(configs.end(),
                       { f, w, h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT });
        durations.insert(durations.end(), { f, w, h, 33333333 });
        stalls.insert(stalls.end(), { f, w, h, f == HAL_PIXEL_FORMAT_BLOB ? 100000000 : 0 });
    }
    m.i32(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configs);
    m.i64(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations);
    m.i64(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stalls);
    m.copyTo(out);
}

/* ------------------------------------------------------------------------- */

class Provider;

class Device : public device::BnCameraDevice {
public:
    Device(Provider *p, Torch *t) : mProvider(p), mTorch(t) {}
    ScopedAStatus getCameraCharacteristics(CameraMetadata *out) override
    {
        characteristics(mTorch->present(), out);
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
    ScopedAStatus isStreamCombinationSupported(const device::StreamConfiguration &, bool *out) override
    {
        *out = false;
        return ScopedAStatus::ok();
    }
    ScopedAStatus open(const std::shared_ptr<device::ICameraDeviceCallback> &,
                       std::shared_ptr<device::ICameraDeviceSession> *) override
    {
        ALOGI("an app wants the camera; there is no picture yet");
        return fail(Status::CAMERA_DISCONNECTED);
    }
    ScopedAStatus openInjectionSession(const std::shared_ptr<device::ICameraDeviceCallback> &,
                                       std::shared_ptr<device::ICameraInjectionSession> *) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus setTorchMode(bool on) override;
    ScopedAStatus turnOnTorchWithStrengthLevel(int32_t) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }
    ScopedAStatus getTorchStrengthLevel(int32_t *) override
    {
        return fail(Status::OPERATION_NOT_SUPPORTED);
    }

private:
    Provider *mProvider;
    Torch *mTorch;
};

class Provider : public provider::BnCameraProvider {
public:
    explicit Provider(const char *torchDir) : mTorch(torchDir)
    {
        mTorch.set(false);
        mDevice = ndk::SharedRefBase::make<Device>(this, &mTorch);
    }
    ScopedAStatus setCallback(const std::shared_ptr<provider::ICameraProviderCallback> &cb) override
    {
        if (!cb)
            return fail(Status::ILLEGAL_ARGUMENT);
        {
            std::lock_guard<std::mutex> l(mLock);
            mCallback = cb;
        }
        if (mTorch.present())
            torchChanged(false);
        return ScopedAStatus::ok();
    }
    void torchChanged(bool on)
    {
        std::lock_guard<std::mutex> l(mLock);
        if (mCallback)
            mCallback->torchModeStatusChange(
                kDevice, on ? TorchModeStatus::AVAILABLE_ON : TorchModeStatus::AVAILABLE_OFF);
    }
    ScopedAStatus getVendorTags(std::vector<common::VendorTagSection> *out) override
    {
        out->clear();
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraIdList(std::vector<std::string> *out) override
    {
        out->clear();
        if (mTorch.present())
            out->push_back(kDevice);
        return ScopedAStatus::ok();
    }
    ScopedAStatus getCameraDeviceInterface(const std::string &name,
                                           std::shared_ptr<device::ICameraDevice> *out) override
    {
        if (name != kDevice)
            return fail(Status::ILLEGAL_ARGUMENT);
        *out = mDevice;
        return ScopedAStatus::ok();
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
    std::shared_ptr<Device> mDevice;
    std::mutex mLock;
    std::shared_ptr<provider::ICameraProviderCallback> mCallback;
};

ScopedAStatus Device::setTorchMode(bool on)
{
    if (!mTorch->present())
        return fail(Status::OPERATION_NOT_SUPPORTED);
    if (!mTorch->set(on))
        return fail(Status::INTERNAL_ERROR);
    ALOGI("torch %s", on ? "on" : "off");
    mProvider->torchChanged(on);
    return ScopedAStatus::ok();
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : "/dev/ds-torch";
    ABinderProcess_setThreadPoolMaxThreadCount(4);
    auto provider = ndk::SharedRefBase::make<Provider>(dir);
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
