/* Cuts, scales and converts a camera picture. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "anland-source.h"

struct Crop {
    int x, y, w, h; /* all even */
};

/* The part of a frame that is shown in an outW x outH picture: as much as fits
 * that shape, made smaller by the zoom (>= 1), around a centre that is given as
 * an offset from the frame's middle in frame widths. */
Crop cropFor(const Frame &f, int outW, int outH, float zoom, float offX, float offY);

/* To NV12. */
void toNv12(const Frame &f, const Crop &c, int w, int h, uint8_t *y, size_t yStride, uint8_t *uv,
            size_t uvStride);

/* To R, G, B, 255. */
void toRgba(const Frame &f, const Crop &c, int w, int h, uint8_t *out, size_t stride);

/* A JPEG file of at most maxBytes; the orientation is in degrees clockwise and
 * only noted in the file, as cameras do. Empty when it does not fit. */
std::vector<uint8_t> toJpeg(const Frame &f, const Crop &c, int w, int h, int quality,
                            int orientation, size_t maxBytes);
