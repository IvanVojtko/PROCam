// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Highlight headroom of a RAW16 frame (capture-raw-meter): how close the
// brightest part of the scene is to the sensor's clip level at the exposure
// the frame was taken with. The burst planner exposes for that instead of
// guessing from the tone-mapped viewfinder. No Android dependencies.
#ifndef PROCAM_RAW_METER_H
#define PROCAM_RAW_METER_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

struct raw_meter_stats {
    // Brightest 0.1% of the 2x2 cells, each by its strongest pixel, as a
    // share of the range between black and white level (1 = clipped).
    float peak;
    // The brightest 1%, same measure: what a lit wall or a window does,
    // where peak already follows a lamp.
    float bright;
    // Share of cells with a pixel at 97% of the range or above.
    float clipped;
    // The median cell, same measure.
    float median;
    int cells;
};

// data: one RAW16 plane, little endian, row_stride bytes per row; black: per
// position of the 2x2 colour filter cell. Every fourth cell in both
// directions (about 200 000 cells of a 12 MP frame). Returns 0, or -1 for a
// frame that cannot be measured.
static inline int raw_meter_measure(const uint8_t *data, size_t length, int width, int height,
                                    int row_stride, const int32_t black[4], int32_t white,
                                    struct raw_meter_stats *stats)
{
    enum { RAW_METER_BINS = 1024 };
    unsigned histogram[RAW_METER_BINS];
    memset(histogram, 0, sizeof(histogram));
    memset(stats, 0, sizeof(*stats));
    if (!data || width < 16 || height < 16 || row_stride < 2 * width || white <= 0) return -1;
    if ((size_t)(height - 1) * (size_t)row_stride + 2 * (size_t)width > length) return -1;
    float scale[4];
    for (int k = 0; k < 4; ++k) {
        const int32_t range = white - black[k];
        if (range <= 0) return -1;
        scale[k] = 1.0f / (float)range;
    }
    unsigned cells = 0, clipped = 0;
    for (int y = 0; y + 1 < height; y += 8) {
        const uint8_t *rows[2] = { data + (size_t)y * (size_t)row_stride,
                                   data + (size_t)(y + 1) * (size_t)row_stride };
        for (int x = 0; x + 1 < width; x += 8) {
            float top = 0.0f;
            for (int k = 0; k < 4; ++k) {
                const uint8_t *pixel = rows[k >> 1] + 2 * (x + (k & 1));
                const float value = (float)((int32_t)(pixel[0] | (pixel[1] << 8)) - black[k]) * scale[k];
                if (value > top) top = value;
            }
            if (top >= 0.97f) ++clipped;
            int bin = (int)(top * (RAW_METER_BINS - 1) + 0.5f);
            if (bin >= RAW_METER_BINS) bin = RAW_METER_BINS - 1;
            ++histogram[bin];
            ++cells;
        }
    }
    if (!cells) return -1;
    unsigned above = 0;
    int peak = 0, bright = 0, median = 0;
    for (int bin = RAW_METER_BINS - 1; bin >= 0; --bin) {
        above += histogram[bin];
        if (!peak && above * 1000ull > cells) peak = bin;
        if (!bright && above * 100ull > cells) bright = bin;
        if (above * 2ull >= cells) {
            median = bin;
            break;
        }
    }
    stats->peak = (float)peak / (RAW_METER_BINS - 1);
    stats->bright = (float)bright / (RAW_METER_BINS - 1);
    stats->median = (float)median / (RAW_METER_BINS - 1);
    stats->clipped = (float)clipped / (float)cells;
    stats->cells = (int)cells;
    return 0;
}

#endif
