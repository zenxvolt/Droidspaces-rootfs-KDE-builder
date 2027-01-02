/* What Android is told about the cameras. */
#pragma once

#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <aidl/android/hardware/camera/device/RequestTemplate.h>
#include <aidl/android/hardware/camera/device/StreamConfiguration.h>

#include "anland-source.h"

/* system/graphics.h */
enum : int32_t {
    HAL_PIXEL_FORMAT_RGBA_8888 = 1,
    HAL_PIXEL_FORMAT_BLOB = 0x21,
    HAL_PIXEL_FORMAT_IMPLEMENTATION_DEFINED = 0x22,
    HAL_PIXEL_FORMAT_YCBCR_420_888 = 0x23,
};

/* The whole area that crop regions refer to. Pictures span its full width. */
constexpr int kActiveWidth = 1920, kActiveHeight = 1440;
constexpr int kJpegMaxSize = 1920 * 1080 * 2;

struct CameraKind {
    int index; /* in the Anland app's list */
    bool front;
    bool flash;
    bool pictures; /* false: exists only for its torch */
};

const std::vector<Size> &pictureSizes(); /* largest first */

void characteristics(const CameraKind &kind,
                     aidl::android::hardware::camera::device::CameraMetadata *out);

/* False for a template we do not have. */
bool defaultRequest(const CameraKind &kind,
                    aidl::android::hardware::camera::device::RequestTemplate type,
                    aidl::android::hardware::camera::device::CameraMetadata *out);

bool streamsSupported(const aidl::android::hardware::camera::device::StreamConfiguration &c);
