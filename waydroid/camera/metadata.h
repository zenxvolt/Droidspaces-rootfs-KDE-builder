/* Android's camera metadata, a list of tagged values, as a C++ object. */
#pragma once

#include <aidl/android/hardware/camera/device/CameraMetadata.h>
#include <system/camera_metadata.h>

#include <vector>

#include "log.h"

class Metadata {
public:
    Metadata() : mBuf(allocate_camera_metadata(100, 8192)) {}
    ~Metadata() { free_camera_metadata(mBuf); }
    Metadata(const Metadata &) = delete;
    Metadata &operator=(const Metadata &) = delete;

    /* Adds everything from metadata that came from Android. False if it is bad. */
    bool append(const std::vector<uint8_t> &raw)
    {
        auto *other = reinterpret_cast<const camera_metadata_t *>(raw.data());
        size_t size = raw.size();
        if (raw.empty() || validate_camera_metadata_structure(other, &size) != 0)
            return false;
        reserve(get_camera_metadata_entry_count(other), get_camera_metadata_data_count(other));
        return append_camera_metadata(mBuf, other) == 0;
    }

    void append(const Metadata &other)
    {
        reserve(get_camera_metadata_entry_count(other.mBuf), get_camera_metadata_data_count(other.mBuf));
        append_camera_metadata(mBuf, other.mBuf);
    }

    /* Sets a value, whether or not there is one already. */
    template <typename T> void put(uint32_t tag, const std::vector<T> &v)
    {
        camera_metadata_entry_t e;
        int rc;
        reserve(1, v.size() * sizeof(T) + 8);
        if (find_camera_metadata_entry(mBuf, tag, &e) == 0)
            rc = update_camera_metadata_entry(mBuf, e.index, v.data(), v.size(), nullptr);
        else
            rc = add_camera_metadata_entry(mBuf, tag, v.data(), v.size());
        if (rc)
            ALOGE("metadata: cannot set tag 0x%x: %d", tag, rc);
    }
    void u8(uint32_t tag, std::vector<uint8_t> v) { put(tag, v); }
    void i32(uint32_t tag, std::vector<int32_t> v) { put(tag, v); }
    void i64(uint32_t tag, std::vector<int64_t> v) { put(tag, v); }
    void f32(uint32_t tag, std::vector<float> v) { put(tag, v); }

    /* The values, or nothing when the tag is missing or of another type. */
    std::vector<int32_t> ints(uint32_t tag) const
    {
        camera_metadata_ro_entry_t e;
        std::vector<int32_t> out;
        if (find_camera_metadata_ro_entry(mBuf, tag, &e) != 0)
            return out;
        for (size_t i = 0; i < e.count; i++) {
            if (e.type == TYPE_BYTE)
                out.push_back(e.data.u8[i]);
            else if (e.type == TYPE_INT32)
                out.push_back(e.data.i32[i]);
        }
        return out;
    }
    int32_t get(uint32_t tag, int32_t otherwise) const
    {
        auto v = ints(tag);
        return v.empty() ? otherwise : v[0];
    }

    std::vector<int32_t> tags() const
    {
        std::vector<int32_t> out;
        camera_metadata_ro_entry_t e;
        for (size_t i = 0; i < get_camera_metadata_entry_count(mBuf); i++)
            if (get_camera_metadata_ro_entry(mBuf, i, &e) == 0)
                out.push_back(int32_t(e.tag));
        return out;
    }

    void copyTo(aidl::android::hardware::camera::device::CameraMetadata *out)
    {
        sort_camera_metadata(mBuf);
        size_t size = get_camera_metadata_compact_size(mBuf);
        out->metadata.resize(size);
        copy_camera_metadata(out->metadata.data(), size, mBuf);
    }

private:
    void reserve(size_t entries, size_t data)
    {
        entries += get_camera_metadata_entry_count(mBuf);
        data += get_camera_metadata_data_count(mBuf);
        if (entries <= get_camera_metadata_entry_capacity(mBuf) &&
            data <= get_camera_metadata_data_capacity(mBuf))
            return;
        camera_metadata_t *bigger = allocate_camera_metadata(entries * 2, data * 2);
        append_camera_metadata(bigger, mBuf);
        free_camera_metadata(mBuf);
        mBuf = bigger;
    }
    camera_metadata_t *mBuf;
};
