/* See characteristics.h. */
#include "characteristics.h"

#include <algorithm>

#include "metadata.h"

using namespace aidl::android::hardware::camera::device;
using aidl::android::hardware::graphics::common::BufferUsage;

const std::vector<Size> &pictureSizes()
{
    static const std::vector<Size> sizes = {
        { 1920, 1080 }, { 1440, 1080 }, { 1280, 960 }, { 1280, 720 },
        { 640, 480 },   { 320, 240 },   { 176, 144 },
    };
    return sizes;
}

/* The app keeps the back camera focused all the time and we cannot steer it;
 * these modes exist because apps ask for them without looking. */
static std::vector<uint8_t> focusModes(const CameraKind &kind)
{
    if (kind.front || !kind.pictures)
        return { ANDROID_CONTROL_AF_MODE_OFF };
    return { ANDROID_CONTROL_AF_MODE_OFF, ANDROID_CONTROL_AF_MODE_AUTO,
             ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO, ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE };
}

/* Settings that an app may make. */
static void requestSettings(const CameraKind &kind, RequestTemplate type, Metadata &m)
{
    bool video = type == RequestTemplate::VIDEO_RECORD || type == RequestTemplate::VIDEO_SNAPSHOT;
    uint8_t intent = ANDROID_CONTROL_CAPTURE_INTENT_PREVIEW;
    switch (type) {
    case RequestTemplate::STILL_CAPTURE: intent = ANDROID_CONTROL_CAPTURE_INTENT_STILL_CAPTURE; break;
    case RequestTemplate::VIDEO_RECORD: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_RECORD; break;
    case RequestTemplate::VIDEO_SNAPSHOT: intent = ANDROID_CONTROL_CAPTURE_INTENT_VIDEO_SNAPSHOT; break;
    default: break;
    }
    bool focus = focusModes(kind).size() > 1;
    m.u8(ANDROID_COLOR_CORRECTION_ABERRATION_MODE, { ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST });
    m.u8(ANDROID_CONTROL_AE_ANTIBANDING_MODE, { ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO });
    m.i32(ANDROID_CONTROL_AE_EXPOSURE_COMPENSATION, { 0 });
    m.u8(ANDROID_CONTROL_AE_LOCK, { ANDROID_CONTROL_AE_LOCK_OFF });
    m.u8(ANDROID_CONTROL_AE_MODE, { ANDROID_CONTROL_AE_MODE_ON });
    m.i32(ANDROID_CONTROL_AE_TARGET_FPS_RANGE, { video ? 30 : 15, 30 });
    m.u8(ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER, { ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_IDLE });
    m.u8(ANDROID_CONTROL_AF_MODE,
         { uint8_t(!focus  ? ANDROID_CONTROL_AF_MODE_OFF
                   : video ? ANDROID_CONTROL_AF_MODE_CONTINUOUS_VIDEO
                           : ANDROID_CONTROL_AF_MODE_CONTINUOUS_PICTURE) });
    m.u8(ANDROID_CONTROL_AF_TRIGGER, { ANDROID_CONTROL_AF_TRIGGER_IDLE });
    m.u8(ANDROID_CONTROL_AWB_LOCK, { ANDROID_CONTROL_AWB_LOCK_OFF });
    m.u8(ANDROID_CONTROL_AWB_MODE, { ANDROID_CONTROL_AWB_MODE_AUTO });
    m.u8(ANDROID_CONTROL_CAPTURE_INTENT, { intent });
    m.u8(ANDROID_CONTROL_EFFECT_MODE, { ANDROID_CONTROL_EFFECT_MODE_OFF });
    m.u8(ANDROID_CONTROL_MODE, { ANDROID_CONTROL_MODE_AUTO });
    m.u8(ANDROID_CONTROL_SCENE_MODE, { ANDROID_CONTROL_SCENE_MODE_DISABLED });
    m.u8(ANDROID_CONTROL_VIDEO_STABILIZATION_MODE, { ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF });
    m.u8(ANDROID_FLASH_MODE, { ANDROID_FLASH_MODE_OFF });
    m.i32(ANDROID_JPEG_ORIENTATION, { 0 });
    m.u8(ANDROID_JPEG_QUALITY, { 92 });
    m.u8(ANDROID_JPEG_THUMBNAIL_QUALITY, { 90 });
    m.i32(ANDROID_JPEG_THUMBNAIL_SIZE, { 0, 0 });
    m.f32(ANDROID_LENS_FOCAL_LENGTH, { kind.front ? 3.0f : 4.7f });
    m.u8(ANDROID_LENS_OPTICAL_STABILIZATION_MODE, { ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF });
    m.u8(ANDROID_NOISE_REDUCTION_MODE, { ANDROID_NOISE_REDUCTION_MODE_FAST });
    m.i32(ANDROID_SCALER_CROP_REGION, { 0, 0, kActiveWidth, kActiveHeight });
    m.i32(ANDROID_SENSOR_TEST_PATTERN_MODE, { ANDROID_SENSOR_TEST_PATTERN_MODE_OFF });
    m.u8(ANDROID_STATISTICS_FACE_DETECT_MODE, { ANDROID_STATISTICS_FACE_DETECT_MODE_OFF });
    m.u8(ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE, { ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF });
}

bool defaultRequest(const CameraKind &kind, RequestTemplate type, CameraMetadata *out)
{
    if (type < RequestTemplate::PREVIEW || type > RequestTemplate::ZERO_SHUTTER_LAG)
        return false;
    Metadata m;
    requestSettings(kind, type, m);
    m.copyTo(out);
    return true;
}

void characteristics(const CameraKind &kind, CameraMetadata *out)
{
    Metadata m, settings;
    requestSettings(kind, RequestTemplate::PREVIEW, settings);
    std::vector<int32_t> requestKeys = settings.tags(), resultKeys = requestKeys;
    for (uint32_t t : { ANDROID_CONTROL_AE_STATE, ANDROID_CONTROL_AF_STATE, ANDROID_CONTROL_AWB_STATE,
                        ANDROID_FLASH_STATE, ANDROID_LENS_STATE, ANDROID_REQUEST_PIPELINE_DEPTH,
                        ANDROID_SENSOR_TIMESTAMP, ANDROID_STATISTICS_LENS_SHADING_MAP_MODE,
                        ANDROID_STATISTICS_SCENE_FLICKER })
        resultKeys.push_back(int32_t(t));

    m.u8(ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL, { ANDROID_INFO_SUPPORTED_HARDWARE_LEVEL_LIMITED });
    m.u8(ANDROID_REQUEST_AVAILABLE_CAPABILITIES,
         { ANDROID_REQUEST_AVAILABLE_CAPABILITIES_BACKWARD_COMPATIBLE });
    m.i32(ANDROID_REQUEST_AVAILABLE_REQUEST_KEYS, requestKeys);
    m.i32(ANDROID_REQUEST_AVAILABLE_RESULT_KEYS, resultKeys);
    m.i32(ANDROID_REQUEST_MAX_NUM_OUTPUT_STREAMS, { 0, 3, 1 });
    m.i32(ANDROID_REQUEST_MAX_NUM_INPUT_STREAMS, { 0 });
    m.i32(ANDROID_REQUEST_PARTIAL_RESULT_COUNT, { 1 });
    m.u8(ANDROID_REQUEST_PIPELINE_MAX_DEPTH, { 4 });
    m.i32(ANDROID_SYNC_MAX_LATENCY, { ANDROID_SYNC_MAX_LATENCY_UNKNOWN });

    m.u8(ANDROID_LENS_FACING, { uint8_t(kind.front ? ANDROID_LENS_FACING_FRONT : ANDROID_LENS_FACING_BACK) });
    m.f32(ANDROID_LENS_INFO_AVAILABLE_FOCAL_LENGTHS, { kind.front ? 3.0f : 4.7f });
    m.f32(ANDROID_LENS_INFO_AVAILABLE_APERTURES, { kind.front ? 2.4f : 1.8f });
    m.f32(ANDROID_LENS_INFO_AVAILABLE_FILTER_DENSITIES, { 0.0f });
    m.u8(ANDROID_LENS_INFO_AVAILABLE_OPTICAL_STABILIZATION, { ANDROID_LENS_OPTICAL_STABILIZATION_MODE_OFF });
    m.u8(ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION,
         { ANDROID_LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED });
    bool focus = focusModes(kind).size() > 1;
    m.f32(ANDROID_LENS_INFO_MINIMUM_FOCUS_DISTANCE, { focus ? 10.0f : 0.0f });
    m.f32(ANDROID_LENS_INFO_HYPERFOCAL_DISTANCE, { focus ? 0.2f : 0.0f });

    m.i32(ANDROID_SENSOR_ORIENTATION, { kind.front ? 270 : 90 });
    m.i32(ANDROID_SENSOR_INFO_ACTIVE_ARRAY_SIZE, { 0, 0, kActiveWidth, kActiveHeight });
    m.i32(ANDROID_SENSOR_INFO_PRE_CORRECTION_ACTIVE_ARRAY_SIZE, { 0, 0, kActiveWidth, kActiveHeight });
    m.i32(ANDROID_SENSOR_INFO_PIXEL_ARRAY_SIZE, { kActiveWidth, kActiveHeight });
    m.f32(ANDROID_SENSOR_INFO_PHYSICAL_SIZE, { kind.front ? 4.0f : 6.4f, kind.front ? 3.0f : 4.8f });
    m.i64(ANDROID_SENSOR_INFO_MAX_FRAME_DURATION, { 200000000 });
    m.u8(ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE, { ANDROID_SENSOR_INFO_TIMESTAMP_SOURCE_UNKNOWN });
    m.i32(ANDROID_SENSOR_AVAILABLE_TEST_PATTERN_MODES, { ANDROID_SENSOR_TEST_PATTERN_MODE_OFF });

    std::vector<uint8_t> ae = { ANDROID_CONTROL_AE_MODE_ON };
    if (kind.flash)
        ae.insert(ae.end(), { ANDROID_CONTROL_AE_MODE_ON_AUTO_FLASH, ANDROID_CONTROL_AE_MODE_ON_ALWAYS_FLASH });
    m.u8(ANDROID_FLASH_INFO_AVAILABLE,
         { uint8_t(kind.flash ? ANDROID_FLASH_INFO_AVAILABLE_TRUE : ANDROID_FLASH_INFO_AVAILABLE_FALSE) });
    m.u8(ANDROID_CONTROL_AE_AVAILABLE_MODES, ae);
    m.u8(ANDROID_CONTROL_AE_AVAILABLE_ANTIBANDING_MODES, { ANDROID_CONTROL_AE_ANTIBANDING_MODE_AUTO });
    m.i32(ANDROID_CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES, { 15, 30, 30, 30 });
    m.i32(ANDROID_CONTROL_AE_COMPENSATION_RANGE, { 0, 0 });
    m.put(ANDROID_CONTROL_AE_COMPENSATION_STEP, std::vector<camera_metadata_rational_t>{ { 0, 1 } });
    m.u8(ANDROID_CONTROL_AE_LOCK_AVAILABLE, { ANDROID_CONTROL_AE_LOCK_AVAILABLE_FALSE });
    m.u8(ANDROID_CONTROL_AWB_LOCK_AVAILABLE, { ANDROID_CONTROL_AWB_LOCK_AVAILABLE_FALSE });
    m.u8(ANDROID_CONTROL_AF_AVAILABLE_MODES, focusModes(kind));
    m.u8(ANDROID_CONTROL_AWB_AVAILABLE_MODES, { ANDROID_CONTROL_AWB_MODE_AUTO });
    m.u8(ANDROID_CONTROL_AVAILABLE_MODES, { ANDROID_CONTROL_MODE_AUTO });
    m.u8(ANDROID_CONTROL_AVAILABLE_EFFECTS, { ANDROID_CONTROL_EFFECT_MODE_OFF });
    m.u8(ANDROID_CONTROL_AVAILABLE_SCENE_MODES, { ANDROID_CONTROL_SCENE_MODE_DISABLED });
    m.u8(ANDROID_CONTROL_AVAILABLE_VIDEO_STABILIZATION_MODES,
         { ANDROID_CONTROL_VIDEO_STABILIZATION_MODE_OFF });
    m.i32(ANDROID_CONTROL_MAX_REGIONS, { 0, 0, 0 });

    m.u8(ANDROID_COLOR_CORRECTION_AVAILABLE_ABERRATION_MODES,
         { ANDROID_COLOR_CORRECTION_ABERRATION_MODE_FAST });
    m.u8(ANDROID_NOISE_REDUCTION_AVAILABLE_NOISE_REDUCTION_MODES, { ANDROID_NOISE_REDUCTION_MODE_FAST });
    m.u8(ANDROID_STATISTICS_INFO_AVAILABLE_FACE_DETECT_MODES, { ANDROID_STATISTICS_FACE_DETECT_MODE_OFF });
    m.i32(ANDROID_STATISTICS_INFO_MAX_FACE_COUNT, { 0 });
    m.u8(ANDROID_STATISTICS_INFO_AVAILABLE_HOT_PIXEL_MAP_MODES,
         { ANDROID_STATISTICS_HOT_PIXEL_MAP_MODE_OFF });

    m.f32(ANDROID_SCALER_AVAILABLE_MAX_DIGITAL_ZOOM, { 4.0f });
    m.u8(ANDROID_SCALER_CROPPING_TYPE, { ANDROID_SCALER_CROPPING_TYPE_FREEFORM });
    m.i32(ANDROID_JPEG_MAX_SIZE, { kJpegMaxSize });
    m.i32(ANDROID_JPEG_AVAILABLE_THUMBNAIL_SIZES, { 0, 0 });
    std::vector<int32_t> configs;
    std::vector<int64_t> durations, stalls;
    for (int32_t f : { HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED, HAL_PIXEL_FORMAT_YCBCR_420_888,
                       HAL_PIXEL_FORMAT_BLOB })
        for (Size s : pictureSizes()) {
            configs.insert(configs.end(),
                           { f, s.w, s.h, ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS_OUTPUT });
            durations.insert(durations.end(), { f, s.w, s.h, 33333333 });
            stalls.insert(stalls.end(), { f, s.w, s.h, f == HAL_PIXEL_FORMAT_BLOB ? 200000000 : 0 });
        }
    m.i32(ANDROID_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, configs);
    m.i64(ANDROID_SCALER_AVAILABLE_MIN_FRAME_DURATIONS, durations);
    m.i64(ANDROID_SCALER_AVAILABLE_STALL_DURATIONS, stalls);

    std::vector<int32_t> keys = m.tags();
    keys.push_back(int32_t(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS));
    m.i32(ANDROID_REQUEST_AVAILABLE_CHARACTERISTICS_KEYS, keys);
    m.copyTo(out);
}

bool streamsSupported(const StreamConfiguration &c)
{
    int pictures = 0, jpegs = 0;
    if (c.operationMode != StreamConfigurationMode::NORMAL_MODE)
        return false;
    for (const Stream &s : c.streams) {
        const auto &sizes = pictureSizes();
        if (s.streamType != StreamType::OUTPUT || s.rotation != StreamRotation::ROTATION_0 ||
            !s.physicalCameraId.empty() ||
            std::find(sizes.begin(), sizes.end(), Size{ s.width, s.height }) == sizes.end())
            return false;
        switch (int32_t(s.format)) {
        case HAL_PIXEL_FORMAT_BLOB: jpegs++; break;
        case HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED:
        case HAL_PIXEL_FORMAT_YCBCR_420_888: pictures++; break;
        default: return false;
        }
    }
    return pictures <= 3 && jpegs <= 1 && pictures + jpegs > 0;
}
