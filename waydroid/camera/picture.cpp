/* See picture.h. */
#include "picture.h"

#include <string.h>
#include <time.h>

#include <algorithm>
#include <cmath>

#ifdef __aarch64__
#include <arm_neon.h>
#endif

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#define STBI_WRITE_NO_STDIO
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "stb_image_write.h"
#pragma clang diagnostic pop

Crop cropFor(const Frame &f, int outW, int outH, float zoom, float offX, float offY)
{
    float w = f.width, h = f.height;
    if (w * outH > h * outW)
        w = h * outW / outH;
    else
        h = w * outH / outW;
    zoom = std::max(zoom, 1.0f);
    Crop c;
    c.w = std::clamp(int(std::lround(w / zoom)) & ~1, 2, f.width);
    c.h = std::clamp(int(std::lround(h / zoom)) & ~1, 2, f.height);
    float cx = f.width * (0.5f + offX), cy = f.height * 0.5f + f.width * offY;
    c.x = std::clamp(int(std::lround(cx - c.w * 0.5f)), 0, f.width - c.w) & ~1;
    c.y = std::clamp(int(std::lround(cy - c.h * 0.5f)), 0, f.height - c.h) & ~1;
    return c;
}

namespace {

/* Gives the rows of one plane in the wanted size, by bilinear interpolation.
 * N = bytes per pixel: 1 for brightness, 2 for colour. */
template <int N> class Plane {
public:
    Plane(const uint8_t *src, size_t stride, int sw, int sh, int dw, int dh)
        : mSrc(src), mStride(stride), mSh(sh), mDw(dw), mSame(sw == dw && sh == dh)
    {
        if (mSame)
            return;
        mX.resize(size_t(dw));
        mRow.resize(size_t(dw) * N);
        mStep = (int64_t(sh) << 16) / dh;
        int64_t step = (int64_t(sw) << 16) / dw;
        for (int i = 0; i < dw; i++) {
            int64_t p = std::max<int64_t>(0, step * i + step / 2 - 32768);
            int at = int(p >> 16);
            mX[size_t(i)] = at >= sw - 1 ? At{ sw - 1, sw - 1, 0 } : At{ at, at + 1, int(p >> 8) & 255 };
        }
    }
    const uint8_t *row(int i)
    {
        if (mSame)
            return mSrc + size_t(i) * mStride;
        int64_t p = std::max<int64_t>(0, mStep * i + mStep / 2 - 32768);
        int at = std::min(int(p >> 16), mSh - 1), below = std::min(at + 1, mSh - 1);
        int fy = int(p >> 8) & 255;
        const uint8_t *a = mSrc + size_t(at) * mStride, *b = mSrc + size_t(below) * mStride;
        uint8_t *out = mRow.data();
        for (int x = 0; x < mDw; x++) {
            const At &t = mX[size_t(x)];
            for (int n = 0; n < N; n++) {
                int top = a[t.a * N + n] * (256 - t.f) + a[t.b * N + n] * t.f;
                int bottom = b[t.a * N + n] * (256 - t.f) + b[t.b * N + n] * t.f;
                *out++ = uint8_t((top * (256 - fy) + bottom * fy + 32768) >> 16);
            }
        }
        return mRow.data();
    }

private:
    struct At {
        int a, b, f;
    };
    const uint8_t *mSrc;
    size_t mStride;
    int mSh, mDw;
    bool mSame;
    int64_t mStep = 0;
    std::vector<At> mX;
    std::vector<uint8_t> mRow;
};

struct Planes {
    Plane<1> y;
    Plane<2> uv;
    Planes(const Frame &f, const Crop &c, int w, int h)
        : y(f.y() + size_t(c.y) * f.width + c.x, size_t(f.width), c.w, c.h, w, h),
          uv(f.uv() + size_t(c.y / 2) * f.width + c.x, size_t(f.width), c.w / 2, c.h / 2, w / 2, h / 2)
    {
    }
};

inline uint8_t clip(int v) { return uint8_t(std::clamp(v, 0, 255)); }

/* Full-range BT.601, which is what Android's cameras give (and JPEG uses). */
void rowToRgba(const uint8_t *y, const uint8_t *uv, bool vFirst, int w, uint8_t *out)
{
    int x = 0;
#ifdef __aarch64__
    const uint8x8_t half = vdup_n_u8(128);
    for (; x + 16 <= w; x += 16) {
        uint8x16_t luma = vld1q_u8(y + x);
        uint8x8x2_t c = vld2_u8(uv + x);
        int16x8_t v = vreinterpretq_s16_u16(vsubl_u8(c.val[vFirst ? 0 : 1], half));
        int16x8_t u = vreinterpretq_s16_u16(vsubl_u8(c.val[vFirst ? 1 : 0], half));
        int16x8_t dr = vrshrq_n_s16(vmulq_n_s16(v, 179), 7);
        int16x8_t dg = vrshrq_n_s16(vmlaq_n_s16(vmulq_n_s16(u, 44), v, 91), 7);
        int16x8_t db = vrshrq_n_s16(vmulq_n_s16(u, 227), 7);
        int16x8_t lo = vreinterpretq_s16_u16(vmovl_u8(vget_low_u8(luma)));
        int16x8_t hi = vreinterpretq_s16_u16(vmovl_high_u8(luma));
        uint8x16x4_t p;
        p.val[0] = vcombine_u8(vqmovun_s16(vaddq_s16(lo, vzip1q_s16(dr, dr))),
                               vqmovun_s16(vaddq_s16(hi, vzip2q_s16(dr, dr))));
        p.val[1] = vcombine_u8(vqmovun_s16(vsubq_s16(lo, vzip1q_s16(dg, dg))),
                               vqmovun_s16(vsubq_s16(hi, vzip2q_s16(dg, dg))));
        p.val[2] = vcombine_u8(vqmovun_s16(vaddq_s16(lo, vzip1q_s16(db, db))),
                               vqmovun_s16(vaddq_s16(hi, vzip2q_s16(db, db))));
        p.val[3] = vdupq_n_u8(255);
        vst4q_u8(out + x * 4, p);
    }
#endif
    for (; x < w; x++) {
        int v = uv[(x & ~1) + (vFirst ? 0 : 1)] - 128, u = uv[(x & ~1) + (vFirst ? 1 : 0)] - 128;
        out[x * 4] = clip(y[x] + ((v * 179 + 64) >> 7));
        out[x * 4 + 1] = clip(y[x] - ((u * 44 + v * 91 + 64) >> 7));
        out[x * 4 + 2] = clip(y[x] + ((u * 227 + 64) >> 7));
        out[x * 4 + 3] = 255;
    }
}

} // namespace

void toNv12(const Frame &f, const Crop &c, int w, int h, uint8_t *y, size_t yStride, uint8_t *uv,
            size_t uvStride)
{
    Planes p(f, c, w, h);
    for (int i = 0; i < h; i++)
        memcpy(y + size_t(i) * yStride, p.y.row(i), size_t(w));
    for (int i = 0; i < h / 2; i++) {
        const uint8_t *in = p.uv.row(i);
        uint8_t *out = uv + size_t(i) * uvStride;
        if (!f.vFirst) {
            memcpy(out, in, size_t(w));
            continue;
        }
        int x = 0;
#ifdef __aarch64__
        for (; x + 16 <= w; x += 16)
            vst1q_u8(out + x, vrev16q_u8(vld1q_u8(in + x)));
#endif
        for (; x + 1 < w; x += 2) {
            out[x] = in[x + 1];
            out[x + 1] = in[x];
        }
    }
}

void toRgba(const Frame &f, const Crop &c, int w, int h, uint8_t *out, size_t stride)
{
    Planes p(f, c, w, h);
    const uint8_t *uv = nullptr;
    for (int i = 0; i < h; i++) {
        if (!(i & 1))
            uv = p.uv.row(i / 2);
        rowToRgba(p.y.row(i), uv, f.vFirst, w, out + size_t(i) * stride);
    }
}

/* ------------------------------------------------------------------------- */

namespace {

/* The Exif block that goes behind a JPEG's first two bytes. */
std::vector<uint8_t> exif(int w, int h, int orientation)
{
    std::vector<uint8_t> t; /* little-endian TIFF */
    auto u16 = [&](unsigned v) { t.push_back(uint8_t(v)), t.push_back(uint8_t(v >> 8)); };
    auto u32 = [&](unsigned v) { u16(v & 0xffff), u16(v >> 16); };
    auto entry = [&](unsigned tag, unsigned type, unsigned count, unsigned value) {
        u16(tag), u16(type), u32(count), u32(value);
    };
    constexpr unsigned kShort = 3, kLong = 4, kText = 2, kUndefined = 7;
    unsigned o = orientation == 90 ? 6 : orientation == 180 ? 3 : orientation == 270 ? 8 : 1;
    char when[20] = "";
    time_t now = time(nullptr);
    tm local = {};
    localtime_r(&now, &local);
    strftime(when, sizeof(when), "%Y:%m:%d %H:%M:%S", &local);

    u16(0x4949), u16(42), u32(8);
    constexpr unsigned kMain = 3, kSub = 5;
    unsigned sub = 8 + 2 + kMain * 12 + 4, text = sub + 2 + kSub * 12 + 4;
    u16(kMain);
    entry(0x0112, kShort, 1, o);
    entry(0x0132, kText, 20, text);
    entry(0x8769, kLong, 1, sub);
    u32(0);
    u16(kSub);
    entry(0x9000, kUndefined, 4, 0x30323230); /* "0220" */
    entry(0x9003, kText, 20, text);
    entry(0xa001, kShort, 1, 1); /* sRGB */
    entry(0xa002, kLong, 1, unsigned(w));
    entry(0xa003, kLong, 1, unsigned(h));
    u32(0);
    t.insert(t.end(), when, when + 20);

    size_t len = 2 + 6 + t.size();
    std::vector<uint8_t> out = { 0xff, 0xe1, uint8_t(len >> 8), uint8_t(len), 'E', 'x', 'i', 'f', 0, 0 };
    out.insert(out.end(), t.begin(), t.end());
    return out;
}

} // namespace

std::vector<uint8_t> toJpeg(const Frame &f, const Crop &c, int w, int h, int quality,
                            int orientation, size_t maxBytes)
{
    std::vector<uint8_t> rgba(size_t(w) * h * 4), jpeg;
    toRgba(f, c, w, h, rgba.data(), size_t(w) * 4);
    std::vector<uint8_t> info = exif(w, h, orientation);
    for (quality = std::clamp(quality, 1, 100); quality > 0; quality -= 15) {
        jpeg.clear();
        jpeg.reserve(size_t(w) * h / 2);
        stbi_write_jpg_to_func(
            [](void *to, void *data, int size) {
                auto *p = static_cast<uint8_t *>(data);
                auto *v = static_cast<std::vector<uint8_t> *>(to);
                v->insert(v->end(), p, p + size);
            },
            &jpeg, w, h, 4, rgba.data(), quality);
        if (jpeg.size() > 2 && jpeg.size() + info.size() <= maxBytes) {
            jpeg.insert(jpeg.begin() + 2, info.begin(), info.end());
            return jpeg;
        }
    }
    return {};
}
