// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Focus check for far scenes (focus-check): a few RAW16 frames at lens
// positions around the one autofocus chose, and which position is sharpest.
// Autofocus judges the small viewfinder frames and now and then stops too
// near by an amount only the full photo shows. No Android dependencies.
#ifndef PROCAM_FOCUS_CHECK_H
#define PROCAM_FOCUS_CHECK_H
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define FOCUS_CHECK_COLUMNS 16
#define FOCUS_CHECK_ROWS 12
#define FOCUS_CHECK_TILES (FOCUS_CHECK_COLUMNS * FOCUS_CHECK_ROWS)
#define FOCUS_CHECK_MAX_FRAMES 8
#define FOCUS_CHECK_LEAN 0.2f

struct focus_check_frame {
    float distance;                    // lens position (dioptres, as reported)
    float fine[FOCUS_CHECK_TILES];     // energy of the finest detail, noise included
    float coarse[FOCUS_CHECK_TILES];   // of ten times coarser detail, which focus hardly changes
    float mean[FOCUS_CHECK_TILES];     // brightness over black
    bool usable[FOCUS_CHECK_TILES];    // not clipped
};

struct focus_check_result {
    bool valid;
    float distance;      // the sharpest position
    float gain;          // detail there against the position given, log2 of amplitude
    float centre;        // the sharpest position for the middle of the frame alone (-1: unknown)
    float curvature;     // log2 per dioptre squared, negative
    int tiles;
    int centre_tiles;
    const char *reason;  // why not valid
};

// data: one RAW16 plane, little endian. green_first: the top left pixel of
// the 2x2 colour filter cell is green (RGGB and BGGR: false). Works on the
// mean of the two greens. Returns 0, or -1 for a frame that cannot be
// measured. Every second row is enough (about 1.5 million samples of 12 MP).
static inline int focus_check_measure(const uint8_t *data, size_t length, int width, int height,
                                      int row_stride, bool green_first, float black, float white,
                                      struct focus_check_frame *frame)
{
    enum { MAX_WIDTH = 8192, BOX = 8 };
    const int w = width / 2, h = height / 2;
    if (!data || w < 16 * FOCUS_CHECK_COLUMNS || w > MAX_WIDTH || h < 16 * FOCUS_CHECK_ROWS ||
            row_stride < 2 * width || white <= black) return -1;
    if ((size_t)(height - 1) * (size_t)row_stride + 2 * (size_t)width > length) return -1;
    const int tile_w = w / FOCUS_CHECK_COLUMNS, tile_h = h / FOCUS_CHECK_ROWS;
    const int32_t clip = (int32_t)(2 * (black + 0.97f * (white - black)));
    static _Thread_local int32_t line[MAX_WIDTH], sum[MAX_WIDTH + 1];
    for (int ty = 0; ty < FOCUS_CHECK_ROWS; ++ty) {
        double fine[FOCUS_CHECK_COLUMNS] = { 0 }, coarse[FOCUS_CHECK_COLUMNS] = { 0 };
        double level[FOCUS_CHECK_COLUMNS] = { 0 };
        int clipped[FOCUS_CHECK_COLUMNS] = { 0 }, rows = 0;
        for (int y = ty * tile_h; y < (ty + 1) * tile_h; y += 2, ++rows) {
            const uint8_t *top = data + (size_t)(2 * y) * (size_t)row_stride;
            const uint8_t *bottom = top + row_stride;
            const int a = green_first ? 0 : 2, b = green_first ? 2 : 0; // byte offsets
            for (int x = 0; x < w; ++x) {
                const uint8_t *p = top + 4 * x + a, *q = bottom + 4 * x + b;
                line[x] = (p[0] | (p[1] << 8)) + (q[0] | (q[1] << 8));
            }
            sum[0] = 0;
            for (int x = 0; x < w; ++x) sum[x + 1] = sum[x] + line[x];
            for (int tx = 0; tx < FOCUS_CHECK_COLUMNS; ++tx) {
                const int from = tx * tile_w, to = from + tile_w;
                int64_t f = 0, c = 0;
                int over = 0;
                for (int x = from + 1; x < to - 1; ++x) {
                    const int32_t d = line[x + 1] - line[x - 1];
                    f += (int64_t)d * d;
                    over += line[x] >= clip;
                }
                for (int x = from + BOX; x <= to - BOX; x += 2) {
                    const int32_t d = sum[x + BOX] - 2 * sum[x] + sum[x - BOX];
                    c += (int64_t)d * d;
                }
                fine[tx] += (double)f / (tile_w - 2);
                coarse[tx] += (double)c / ((tile_w - 2 * BOX) / 2 + 1) / BOX;
                level[tx] += (double)(sum[to] - sum[from]) / tile_w;
                clipped[tx] += over;
            }
        }
        for (int tx = 0; tx < FOCUS_CHECK_COLUMNS; ++tx) {
            const int i = ty * FOCUS_CHECK_COLUMNS + tx;
            frame->fine[i] = (float)(fine[tx] / rows);
            frame->coarse[i] = (float)(coarse[tx] / rows);
            frame->mean[i] = (float)(level[tx] / rows - 2 * black);
            frame->usable[i] = clipped[tx] * 100 < rows * tile_w && frame->mean[i] > 0;
        }
    }
    return 0;
}

static inline float focus_check_select(float *values, int count, int rank)
{
    for (int i = 1; i < count; ++i) {
        const float v = values[i];
        int k = i;
        for (; k > 0 && values[k - 1] > v; --k) values[k] = values[k - 1];
        values[k] = v;
    }
    return values[rank];
}

// Least squares parabola through the points; false unless it has a maximum.
// Sharpness over the lens position is a bell curve, a parabola in log2 only
// near its top: the sharpest points count most.
static inline bool focus_check_peak(const float *x, const float *y, int count,
                                    float *peak, float *curvature)
{
    float top = y[0];
    for (int i = 1; i < count; ++i) if (y[i] > top) top = y[i];
    double w[FOCUS_CHECK_MAX_FRAMES], sw = 0, mx = 0, my = 0;
    for (int i = 0; i < count; ++i) {
        w[i] = exp2(4.0 * (y[i] - top));
        sw += w[i]; mx += w[i] * x[i]; my += w[i] * y[i];
    }
    mx /= sw; my /= sw;
    double s2 = 0, s3 = 0, s4 = 0, sy = 0, s2y = 0;
    for (int i = 0; i < count; ++i) {
        const double u = x[i] - mx, v = y[i] - my, uw = u * w[i];
        s2 += uw * u; s3 += uw * u * u; s4 += uw * u * u * u; sy += uw * v; s2y += uw * u * v;
    }
    const double q = s4 - s2 * s2 / sw;
    const double det = s2 * q - s3 * s3;
    if (!(det > 1e-9)) return false;
    const double b = (sy * q - s2y * s3) / det, a = (s2 * s2y - s3 * sy) / det;
    *curvature = (float)a;
    if (!(a < 0)) return false;
    *peak = (float)(mx - b / (2 * a));
    return true;
}

// The typical tile's sharpness at each position; tiles picked by the mask.
static inline void focus_check_curve(float scores[][FOCUS_CHECK_TILES], const bool *use, int count,
                                     float *curve)
{
    float values[FOCUS_CHECK_TILES];
    for (int k = 0; k < count; ++k) {
        int n = 0;
        for (int i = 0; i < FOCUS_CHECK_TILES; ++i) if (use[i]) values[n++] = scores[k][i];
        // The mean of the middle half: neither one tile a branch waves
        // through nor the coarse steps of a plain median.
        focus_check_select(values, n, 0);
        const int from = n / 4, to = n - n / 4;
        float total = 0;
        for (int i = from; i < to; ++i) total += values[i];
        curve[k] = total / (to - from);
    }
}

// frames: at different positions, "current" the one autofocus had chosen.
static inline struct focus_check_result focus_check_decide(
    const struct focus_check_frame *frames, int count, float current)
{
    struct focus_check_result result = { false, current, 0, -1, 0, 0, 0, "frames" };
    if (count < 4 || count > FOCUS_CHECK_MAX_FRAMES) return result;
    // Noise, from the frames themselves: the energy it leaves grows with
    // brightness, and the flattest tiles (sky, walls) hold little else.
    static _Thread_local float share[FOCUS_CHECK_MAX_FRAMES * FOCUS_CHECK_TILES];
    static _Thread_local float scores[FOCUS_CHECK_MAX_FRAMES][FOCUS_CHECK_TILES];
    int n = 0;
    for (int k = 0; k < count; ++k)
        for (int i = 0; i < FOCUS_CHECK_TILES; ++i)
            if (frames[k].usable[i]) share[n++] = frames[k].fine[i] / frames[k].mean[i];
    result.reason = "clipped";
    if (n < count * 12) return result;
    const float noise = focus_check_select(share, n, n / 50);
    int nearest = 0;
    float low = frames[0].distance, high = low;
    for (int k = 1; k < count; ++k) {
        if (frames[k].distance > frames[nearest].distance) nearest = k;
        if (frames[k].distance < low) low = frames[k].distance;
        if (frames[k].distance > high) high = frames[k].distance;
    }
    bool centre[FOCUS_CHECK_TILES], all[FOCUS_CHECK_TILES];
    for (int i = 0; i < FOCUS_CHECK_TILES; ++i) {
        const int x = i % FOCUS_CHECK_COLUMNS, y = i / FOCUS_CHECK_COLUMNS;
        bool textured = true;
        float total = 0;
        int best = 0;
        for (int k = 0; k < count && textured; ++k) {
            const float base = noise * frames[k].mean[i];
            const float fine = frames[k].fine[i] - base, coarse = frames[k].coarse[i] - base;
            textured = frames[k].usable[i] && fine > 0.5f * base && coarse > 4 * base;
            if (!textured) break;
            scores[k][i] = 0.5f * log2f(fine / coarse);
            total += scores[k][i];
            if (scores[k][i] > scores[best][i]) best = k;
        }
        for (int k = 0; k < count && textured; ++k) scores[k][i] -= total / count;
        centre[i] = textured && x >= FOCUS_CHECK_COLUMNS / 3 && x < FOCUS_CHECK_COLUMNS - FOCUS_CHECK_COLUMNS / 3 &&
                    y >= FOCUS_CHECK_ROWS / 4 && y < FOCUS_CHECK_ROWS - FOCUS_CHECK_ROWS / 4;
        // Sharpest at the nearest position: something in the foreground.
        all[i] = textured && best != nearest;
        result.centre_tiles += centre[i];
        result.tiles += all[i];
    }
    result.reason = "texture";
    if (result.tiles < 6 || result.centre_tiles < 3) return result;
    float x[FOCUS_CHECK_MAX_FRAMES], curve[FOCUS_CHECK_MAX_FRAMES], middle[FOCUS_CHECK_MAX_FRAMES];
    for (int k = 0; k < count; ++k) x[k] = frames[k].distance;
    focus_check_curve(scores, all, count, curve);
    focus_check_curve(scores, centre, count, middle);
    float peak, bend, centre_bend;
    result.reason = "no-peak";
    if (!focus_check_peak(x, curve, count, &peak, &bend) || bend > -0.1f ||
            !focus_check_peak(x, middle, count, &result.centre, &centre_bend) || centre_bend > -0.1f)
        return result;
    result.curvature = bend;
    // What the picture is of is in the middle: the rest of the frame moves
    // the choice only a little. On the Jolla Phone (2026) the left edge is
    // sharpest at 0.8 when right of the centre is at 1.27; 1.1 keeps 97% of
    // the detail everywhere.
    if (peak < result.centre - FOCUS_CHECK_LEAN) peak = result.centre - FOCUS_CHECK_LEAN;
    if (peak > result.centre + FOCUS_CHECK_LEAN) peak = result.centre + FOCUS_CHECK_LEAN;
    // Only between the positions tried: a peak beyond them is a guess.
    result.reason = "outside";
    if (peak < low || peak > high || result.centre < low || result.centre > high) return result;
    result.reason = "";
    result.valid = true;
    result.distance = peak < 0 ? 0 : peak;
    result.gain = -bend * (current - peak) * (current - peak);
    return result;
}

#endif
