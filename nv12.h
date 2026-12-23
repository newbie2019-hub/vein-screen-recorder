// BGRA (a Windows desktop picture) -> NV12 for source.c: BT.709, limited range, each chroma
// sample from its 2x2 block's mean. Plain integer loops the compiler vectorises (about twice
// as fast as swscale here). `w` and `h` are even; `stride` is the NV12 planes' row length.
#pragma once
#include <stddef.h>
#include <stdint.h>

static void bgra_to_nv12(const uint8_t *restrict src, size_t pitch, uint8_t *restrict y, uint8_t *restrict uv,
                         int w, int h, size_t stride) {
    for (int r = 0; r < h; r++) {
        const uint8_t *p = src + r * pitch;
        uint8_t *o = y + r * stride;
        for (int x = 0; x < w; x++) o[x] = (uint8_t)(((47 * p[4 * x + 2] + 157 * p[4 * x + 1] + 16 * p[4 * x] + 128) >> 8) + 16);
    }
    for (int r = 0; r < h / 2; r++) {
        const uint8_t *p = src + 2 * r * pitch, *q = p + pitch;
        uint8_t *o = uv + r * stride;
        for (int x = 0; x < w / 2; x++) {
            int b = (p[8 * x] + p[8 * x + 4] + q[8 * x] + q[8 * x + 4] + 2) >> 2;
            int g = (p[8 * x + 1] + p[8 * x + 5] + q[8 * x + 1] + q[8 * x + 5] + 2) >> 2;
            int d = (p[8 * x + 2] + p[8 * x + 6] + q[8 * x + 2] + q[8 * x + 6] + 2) >> 2;
            o[2 * x] = (uint8_t)(((-26 * d - 87 * g + 112 * b + 128) >> 8) + 128);
            o[2 * x + 1] = (uint8_t)(((112 * d - 102 * g - 10 * b + 128) >> 8) + 128);
        }
    }
}
