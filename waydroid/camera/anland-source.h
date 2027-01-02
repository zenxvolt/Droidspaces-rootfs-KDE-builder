/*
 * The phone's cameras, as the Anland app shares them.
 *
 * Protocol: Anland's consumers/anland_v5/.../jni/camera_service.h. The app packs
 * each picture into one of two slots of shared memory and says which one; the
 * slot belongs to us until we answer. Nothing tells us when a camera could not
 * be started, so a size that brings no picture is given up after a while.
 */
#pragma once

#include <stdint.h>

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/* A picture in 4:2:0. Chroma is interleaved; vFirst tells NV21 from NV12. */
struct Frame {
    int width = 0, height = 0;
    bool vFirst = true;
    uint64_t number = 0;    /* counts up; 0 = none */
    int64_t timestampNs = 0; /* CLOCK_MONOTONIC, when it arrived */
    std::vector<uint8_t> data;
    const uint8_t *y() const { return data.data(); }
    const uint8_t *uv() const { return data.data() + size_t(width) * height; }
};

struct Size {
    int w, h;
    bool operator==(const Size &o) const { return w == o.w && h == o.h; }
};

class AnlandSource {
public:
    explicit AnlandSource(std::string path);

    /* Waits until the app offers this camera. */
    bool waitFor(int camera, int timeoutMs);

    /* Switches the camera on. The sizes are tried in turn until one works. */
    void start(int camera, std::vector<Size> sizes);
    void stop(int camera);

    /* The newest picture after number "after"; null when none comes in time. */
    std::shared_ptr<const Frame> next(int camera, uint64_t after, int timeoutMs);

private:
    static constexpr int kMax = 8;
    struct Camera {
        int stream = -1;
        uint8_t *shm = nullptr;
        size_t slotBytes = 0, mapBytes = 0;
        Size max{ 0, 0 };
        bool wanted = false;  /* an app uses it */
        bool running = false; /* the phone was told to */
        std::vector<Size> sizes;
        size_t attempt = 0;
        int64_t startedNs = 0;
        uint64_t count = 0;
        std::shared_ptr<const Frame> newest;
        std::shared_ptr<Frame> spare;
    };

    void run();
    bool connectBridge();
    bool readBridge();
    void dropCamerasLocked();
    void dropAllLocked();
    void readControl();
    void readStream(int camera);
    void sendStartLocked(int camera);
    void sendStopLocked(int camera);
    void checkStartedLocked();
    bool sendControlLocked(uint8_t type, const void *payload, uint16_t len);
    void sendStreamLocked(int camera, uint8_t type, uint8_t slot);
    void wake();

    std::string mPath;
    std::mutex mLock;
    std::condition_variable mChanged;
    int mBridge = -1, mControl = -1, mWake = -1;
    int mCount = 0;
    std::vector<uint8_t> mReply;
    Camera mCameras[kMax];
    std::thread mThread;
};
