/* SPDX-FileCopyrightText: 2026 ProCam Contributors
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * lensremap.h -- the lens distortion correction of an interleaved 8-bit
 * picture (RGB888, or RGBX with 4 bytes a pixel) through a grid of
 * lensdist.h, which itself only remaps single planes (RAWfish-ir's frames
 * are YUV). Catmull-Rom on every channel: the photos are corrected after
 * ProCam's sharpening, and bilinear would soften them. Outside the source:
 * its edge, repeated. Plain C, tested on a PC (tests/lensdist_test.c). */
#ifndef PROCAM_LENSREMAP_H
#define PROCAM_LENSREMAP_H

#include "lensdist.h"

/* Rows [y0, y1) of the corrected picture (dw pixels wide, rows dst_stride
 * bytes apart) from the source (sw x sh, src_stride), both with `bpp` bytes
 * a pixel (3 or 4; with 4 the 4th byte is copied from the nearest source
 * pixel). g: built for the corrected frame's size (ld_grid_build). rx, ry:
 * scratch of g->gw floats each. */
static inline void ld_remap_interleaved(const ld_grid_t *g, const uint8_t *src, int sw, int sh, size_t src_stride,
                                        uint8_t *dst, int dw, size_t dst_stride, int bpp, int y0, int y1,
                                        float *rx, float *ry)
{
    int x, y, c;
    const int channels = bpp == 4 ? 3 : bpp;
    for (y = y0; y < y1; ++y) {
        uint8_t *out = dst + (size_t)y * dst_stride;
        ld_grid_row(g, y, rx, ry);
        for (x = 0; x < dw; ++x, out += bpp) {
            double t = (double)x / g->step;
            int i = (int)t, ix, iy, k, l;
            float f, su, sv, tx, ty, wx[4], wy[4], acc[3] = { 0, 0, 0 };
            if (i > g->gw - 2) i = g->gw - 2;
            f = (float)(t - i);
            su = rx[i] + (rx[i + 1] - rx[i]) * f;
            sv = ry[i] + (ry[i + 1] - ry[i]) * f;
            if (su < 0) su = 0;
            if (sv < 0) sv = 0;
            if (su > sw - 1) su = (float)(sw - 1);
            if (sv > sh - 1) sv = (float)(sh - 1);
            ix = (int)su; iy = (int)sv;
            tx = su - ix; ty = sv - iy;
            wx[0] = ((-tx + 2) * tx - 1) * tx * 0.5f; wx[1] = ((3 * tx - 5) * tx * tx + 2) * 0.5f;
            wx[2] = ((-3 * tx + 4) * tx + 1) * tx * 0.5f; wx[3] = (tx - 1) * tx * tx * 0.5f;
            wy[0] = ((-ty + 2) * ty - 1) * ty * 0.5f; wy[1] = ((3 * ty - 5) * ty * ty + 2) * 0.5f;
            wy[2] = ((-3 * ty + 4) * ty + 1) * ty * 0.5f; wy[3] = (ty - 1) * ty * ty * 0.5f;
            if (ix >= 1 && iy >= 1 && ix + 2 < sw && iy + 2 < sh) {
                const uint8_t *p = src + (size_t)(iy - 1) * src_stride + (size_t)(ix - 1) * bpp;
                for (l = 0; l < 4; ++l, p += src_stride)
                    for (c = 0; c < channels; ++c)
                        acc[c] += wy[l] * (wx[0] * p[c] + wx[1] * p[bpp + c] + wx[2] * p[2 * bpp + c] + wx[3] * p[3 * bpp + c]);
            } else {
                for (l = 0; l < 4; ++l) {
                    int yy = iy - 1 + l;
                    yy = yy < 0 ? 0 : yy >= sh ? sh - 1 : yy;
                    for (k = 0; k < 4; ++k) {
                        int xx = ix - 1 + k;
                        const uint8_t *p;
                        xx = xx < 0 ? 0 : xx >= sw ? sw - 1 : xx;
                        p = src + (size_t)yy * src_stride + (size_t)xx * bpp;
                        for (c = 0; c < channels; ++c) acc[c] += wy[l] * wx[k] * p[c];
                    }
                }
            }
            for (c = 0; c < channels; ++c) out[c] = ld_clip8(acc[c]);
            if (bpp == 4) out[3] = src[(size_t)(int)(sv + 0.5f) * src_stride + (size_t)(int)(su + 0.5f) * 4 + 3];
        }
    }
}

#endif
