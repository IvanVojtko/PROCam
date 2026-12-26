// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "rawpipelinemath.h"
#include "raisr.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace RawPipeline {
namespace {

const double Pi = 3.14159265358979323846;

inline int clampIndex(int value, int size)
{
    return value < 0 ? 0 : value >= size ? size - 1 : value;
}

// Reflect about the edge pixel; keeps the parity of mosaic coordinates.
inline int reflect(int p, int size)
{
    if (p < 0) p = -p;
    if (p >= size) p = 2 * size - 2 - p;
    return clampIndex(p, size);
}

const double Luma[3] = {0.2126, 0.7152, 0.0722};

// sRGB OETF/EOTF through tables; inputs are clamped to [0, 1].
struct Curve {
    static const int Size = 4096;
    float encode[Size + 1];
    float decode[Size + 1];
    Curve()
    {
        for (int i = 0; i <= Size; ++i) {
            encode[i] = float(srgbEncode(double(i) / Size));
            decode[i] = float(srgbDecode(double(i) / Size));
        }
    }
    static float lookup(const float *table, float x)
    {
        if (!(x > 0.0f)) return table[0];
        if (x >= 1.0f) return table[Size];
        const float position = x * Size;
        const int index = int(position);
        const float fraction = position - index;
        return table[index] + (table[index + 1] - table[index]) * fraction;
    }
    float toGamma(float x) const { return lookup(encode, x); }
    float toLinear(float x) const { return lookup(decode, x); }
};

const Curve &curve()
{
    static const Curve instance;
    return instance;
}

// --- Image pyramids ----------------------------------------------------------

struct Image {
    int width = 0, height = 0;
    std::vector<float> data;
    Image() {}
    Image(int w, int h) : width(w), height(h), data(std::size_t(w) * h) {}
    float at(int x, int y) const { return data[std::size_t(clampIndex(y, height)) * width + clampIndex(x, width)]; }
};

// An image somebody else holds.
struct ImageView {
    int width = 0, height = 0;
    const float *data = nullptr;
    ImageView() {}
    ImageView(int w, int h, const float *d) : width(w), height(h), data(d) {}
    ImageView(const Image &image) : width(image.width), height(image.height), data(image.data.data()) {}
    float at(int x, int y) const { return data[std::size_t(clampIndex(y, height)) * width + clampIndex(x, width)]; }
};

Image boxDown(const ImageView &source, int factor)
{
    Image out(std::max(1, source.width / factor), std::max(1, source.height / factor));
    const float scale = 1.0f / float(factor * factor);
    parallelFor(0, out.height, [&](int y) {
        if (factor == 2 && source.width >= 2 && source.height >= 2) {
            const float *top = source.data + std::size_t(2 * y) * source.width, *bottom = top + source.width;
            float *row = &out.data[std::size_t(y) * out.width];
            for (int x = 0; x < out.width; ++x)
                row[x] = (top[2 * x] + top[2 * x + 1] + bottom[2 * x] + bottom[2 * x + 1]) * scale;
            return;
        }
        for (int x = 0; x < out.width; ++x) {
            float sum = 0.0f;
            for (int dy = 0; dy < factor; ++dy) {
                const float *row = &source.data[std::size_t(std::min(y * factor + dy, source.height - 1)) * source.width];
                for (int dx = 0; dx < factor; ++dx) sum += row[std::min(x * factor + dx, source.width - 1)];
            }
            out.data[std::size_t(y) * out.width + x] = sum * scale;
        }
    });
    return out;
}

// Burt-Adelson REDUCE: 5-tap binomial blur, then decimate. `sample(x, y)`
// supplies source values with clamped coordinates, so level 0 can be a
// function of another image instead of a stored buffer.
template <typename Sample>
Image reduce(int width, int height, Sample sample)
{
    static const float taps[5] = {1.0f / 16, 4.0f / 16, 6.0f / 16, 4.0f / 16, 1.0f / 16};
    Image out((width + 1) / 2, (height + 1) / 2);
    parallelFor(0, out.height, [&](int y) {
        for (int x = 0; x < out.width; ++x) {
            float sum = 0.0f;
            for (int j = 0; j < 5; ++j) {
                const int sy = clampIndex(2 * y + j - 2, height);
                float row = 0.0f;
                for (int i = 0; i < 5; ++i) row += taps[i] * sample(clampIndex(2 * x + i - 2, width), sy);
                sum += taps[j] * row;
            }
            out.data[std::size_t(y) * out.width + x] = sum;
        }
    });
    return out;
}

// EXPAND by bilinear interpolation; position x maps to coarse x / 2, the
// inverse of the decimation in reduce().
inline float expandAt(const Image &coarse, int x, int y)
{
    const int cx = x >> 1, cy = y >> 1;
    const float fx = (x & 1) ? 0.5f : 0.0f, fy = (y & 1) ? 0.5f : 0.0f;
    const float a = coarse.at(cx, cy), b = coarse.at(cx + 1, cy);
    const float c = coarse.at(cx, cy + 1), d = coarse.at(cx + 1, cy + 1);
    return (a + (b - a) * fx) * (1.0f - fy) + (c + (d - c) * fx) * fy;
}

// --- FFT ---------------------------------------------------------------------

// Four floats, added and multiplied together (GCC vector extension: NEON on
// the phone, SSE on a PC).
typedef float Lanes __attribute__((vector_size(16)));

struct Fft16 {
    float cosTable16[10], sinTable16[10]; // W16^m for m = n2 * k1 <= 9
    Fft16()
    {
        for (int m = 0; m < 10; ++m) {
            cosTable16[m] = float(std::cos(2 * Pi * m / 16));
            sinTable16[m] = float(std::sin(2 * Pi * m / 16));
        }
    }
    // 16-point DFT as 4x4 (two radix-4 stages with constant twiddles); T is
    // float, or Lanes for four transforms at once.
    template <typename T>
    void run(T *re, T *im, int stride, bool inverse) const
    {
        const float sign = inverse ? 1.0f : -1.0f;
        T yr[4][4], yi[4][4];
        // Stage 1: 4-point DFTs over n1 of x[4 n1 + n2], times W16^(n2 k1).
        for (int n2 = 0; n2 < 4; ++n2) {
            const T x0r = re[n2 * stride], x0i = im[n2 * stride];
            const T x1r = re[(n2 + 4) * stride], x1i = im[(n2 + 4) * stride];
            const T x2r = re[(n2 + 8) * stride], x2i = im[(n2 + 8) * stride];
            const T x3r = re[(n2 + 12) * stride], x3i = im[(n2 + 12) * stride];
            const T a0r = x0r + x2r, a0i = x0i + x2i, a1r = x0r - x2r, a1i = x0i - x2i;
            const T b0r = x1r + x3r, b0i = x1i + x3i, b1r = x1r - x3r, b1i = x1i - x3i;
            // X1 = a1 + sign*i*b1, X3 = a1 - sign*i*b1.
            T outr[4] = {a0r + b0r, a1r - sign * b1i, a0r - b0r, a1r + sign * b1i};
            T outi[4] = {a0i + b0i, a1i + sign * b1r, a0i - b0i, a1i - sign * b1r};
            for (int k1 = 0; k1 < 4; ++k1) {
                const int m = n2 * k1;
                const float wr = cosTable16[m], wi = sign * sinTable16[m];
                yr[n2][k1] = outr[k1] * wr - outi[k1] * wi;
                yi[n2][k1] = outr[k1] * wi + outi[k1] * wr;
            }
        }
        // Stage 2: 4-point DFTs over n2 give X[k1 + 4 k2].
        for (int k1 = 0; k1 < 4; ++k1) {
            const T a0r = yr[0][k1] + yr[2][k1], a0i = yi[0][k1] + yi[2][k1];
            const T a1r = yr[0][k1] - yr[2][k1], a1i = yi[0][k1] - yi[2][k1];
            const T b0r = yr[1][k1] + yr[3][k1], b0i = yi[1][k1] + yi[3][k1];
            const T b1r = yr[1][k1] - yr[3][k1], b1i = yi[1][k1] - yi[3][k1];
            re[k1 * stride] = a0r + b0r;
            im[k1 * stride] = a0i + b0i;
            re[(k1 + 4) * stride] = a1r - sign * b1i;
            im[(k1 + 4) * stride] = a1i + sign * b1r;
            re[(k1 + 8) * stride] = a0r - b0r;
            im[(k1 + 8) * stride] = a0i - b0i;
            re[(k1 + 12) * stride] = a1r + sign * b1i;
            im[(k1 + 12) * stride] = a1i - sign * b1r;
        }
    }
};

const Fft16 &fft()
{
    static const Fft16 instance;
    return instance;
}

// --- Merge tiles -------------------------------------------------------------

struct TileTables {
    float window[MergeTileSize];
    // Radial frequency in [0, 1] for spatial noise shaping (0 at DC).
    float radius[MergeTileSize * MergeTileSize];
    // NoiseSpectrum band per coefficient (DC with the first), and how many
    // coefficients each band has.
    uint8_t band[MergeTileSize * MergeTileSize];
    int bandSize[NoiseSpectrum::Bands];
    TileTables()
    {
        std::fill(bandSize, bandSize + NoiseSpectrum::Bands, 0);
        for (int i = 0; i < MergeTileSize; ++i)
            window[i] = float(0.5 - 0.5 * std::cos(2 * Pi * (i + 0.5) / MergeTileSize));
        for (int ky = 0; ky < MergeTileSize; ++ky) {
            for (int kx = 0; kx < MergeTileSize; ++kx) {
                const double fx = std::min(kx, MergeTileSize - kx), fy = std::min(ky, MergeTileSize - ky);
                radius[ky * MergeTileSize + kx] = float(std::sqrt(fx * fx + fy * fy) / (8 * std::sqrt(2.0)));
                const int b = std::max(0, std::min(NoiseSpectrum::Bands - 1,
                                                   int(std::sqrt(fx * fx + fy * fy) + 0.5) - 1));
                band[ky * MergeTileSize + kx] = uint8_t(b);
                if (kx || ky) ++bandSize[b];
            }
        }
    }
};

const TileTables &tileTables()
{
    static const TileTables instance;
    return instance;
}

void loadTile(const std::vector<float> &plane, int width, int height, int originX, int originY,
              float *tile)
{
    const bool inside = originX >= 0 && originY >= 0 && originX + MergeTileSize <= width
            && originY + MergeTileSize <= height;
    for (int y = 0; y < MergeTileSize; ++y) {
        float *out = tile + y * MergeTileSize;
        if (inside) {
            const float *row = &plane[std::size_t(originY + y) * width + originX];
            std::copy(row, row + MergeTileSize, out);
        } else {
            const float *row = &plane[std::size_t(reflect(originY + y, height)) * width];
            for (int x = 0; x < MergeTileSize; ++x) out[x] = row[reflect(originX + x, width)];
        }
    }
}

// `in` with rows and columns swapped.
void transpose16(const Lanes *in, Lanes *out)
{
    typedef int32_t Order __attribute__((vector_size(16)));
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            const Lanes *r = in + y * 16 + x;
            const Lanes p = __builtin_shuffle(r[0], r[4], Order{0, 4, 1, 5});
            const Lanes q = __builtin_shuffle(r[0], r[4], Order{2, 6, 3, 7});
            const Lanes s = __builtin_shuffle(r[8], r[12], Order{0, 4, 1, 5});
            const Lanes t = __builtin_shuffle(r[8], r[12], Order{2, 6, 3, 7});
            Lanes *o = out + x * 16 + y;
            o[0] = __builtin_shuffle(p, s, Order{0, 1, 4, 5});
            o[4] = __builtin_shuffle(p, s, Order{2, 3, 6, 7});
            o[8] = __builtin_shuffle(q, t, Order{0, 1, 4, 5});
            o[12] = __builtin_shuffle(q, t, Order{2, 3, 6, 7});
        }
    }
}

// Rows, then columns, four at a time: the same operations as one by one
// (fftFourAtATime compares them), nearly three times as fast.
void forward2d(float *re, float *im)
{
    const Fft16 &f = fft();
    Lanes ar[64], ai[64], br[64], bi[64];
    std::memcpy(ar, re, sizeof(ar));
    std::memcpy(ai, im, sizeof(ai));
    transpose16(ar, br);
    transpose16(ai, bi);
    for (int i = 0; i < 4; ++i) f.run(br + i, bi + i, 4, false);
    transpose16(br, ar);
    transpose16(bi, ai);
    for (int i = 0; i < 4; ++i) f.run(ar + i, ai + i, 4, false);
    std::memcpy(re, ar, sizeof(ar));
    std::memcpy(im, ai, sizeof(ai));
}

} // namespace

// --- Basic helpers -------------------------------------------------------------

double srgbEncode(double linear)
{
    linear = std::max(0.0, std::min(1.0, linear));
    return linear <= 0.0031308 ? 12.92 * linear : 1.055 * std::pow(linear, 1 / 2.4) - 0.055;
}

double srgbDecode(double encoded)
{
    encoded = std::max(0.0, std::min(1.0, encoded));
    return encoded <= 0.04045 ? encoded / 12.92 : std::pow((encoded + 0.055) / 1.055, 2.4);
}

int phaseChannel(int cfa, int phase)
{
    static const int channels[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
    return channels[cfa & 3][phase & 3];
}

int mergeTileCount(int planeSize)
{
    return (planeSize + MergeTileStride - 1) / MergeTileStride + 1;
}

double NoiseModel::variance(int phase, double signal) const
{
    return std::max(1e-12, scale[phase] * std::max(0.0, signal) + offset[phase]);
}

double nightLiftCap(double keySnr)
{
    if (!(keySnr >= 0)) return 8.0;
    return std::max(1.25, 8.0 * std::sqrt(std::min(1.0, keySnr / 4.0)));
}

double NoiseModel::meanVariance(double signal) const
{
    double sum = 0;
    for (int p = 0; p < 4; ++p) sum += variance(p, signal);
    return sum / 4;
}

float NoiseSpectrum::at(int phase, float level, int band) const
{
    const float x = std::max(0.0f, std::min(float(Levels - 1), level * Levels - 0.5f));
    const int l = std::min(Levels - 2, int(x));
    const float t = x - l;
    return power[phase][l][band] + t * (power[phase][l + 1][band] - power[phase][l][band]);
}

double NoiseSpectrum::variance(double level) const
{
    const TileTables &tables = tileTables();
    double sum = 0;
    int coefficients = 0;
    for (int b = 0; b < Bands; ++b) {
        coefficients += tables.bandSize[b];
        for (int p = 0; p < 4; ++p) sum += 0.25 * tables.bandSize[b] * at(p, float(level), b);
    }
    return sum / std::max(1, coefficients);
}

void fft16x16(float *re, float *im, bool inverse)
{
    const Fft16 &f = fft();
    for (int y = 0; y < 16; ++y) f.run(re + y * 16, im + y * 16, 1, inverse);
    for (int x = 0; x < 16; ++x) f.run(re + x, im + x, 16, inverse);
}

int repairHotPixels(const std::vector<BayerFrame *> &frames)
{
    const int count = int(frames.size());
    if (count < HotPixelMinFrames) return 0;
    const int width = frames[0]->width, height = frames[0]->height;
    if (width < 8 || height < 8) return 0;
    const double range = frames[0]->white - *std::max_element(frames[0]->black.begin(), frames[0]->black.end());
    // Smaller ones stay under the grain; on a bright background they do too.
    const float floor = float(0.01 * range), share = 0.15f;
    // Same-colour neighbours: their median is what the pixel should read.
    static const int ring[8][2] = {{-2, -2}, {0, -2}, {2, -2}, {-2, 0}, {2, 0}, {-2, 2}, {0, 2}, {2, 2}};
    const auto ringMedian = [](std::array<float, 8> v) {
        std::nth_element(v.begin(), v.begin() + 4, v.end());
        return 0.5f * (*std::max_element(v.begin(), v.begin() + 4) + v[4]);
    };
    // Candidates, from the mean of four frames across the burst.
    constexpr int Probes = 4, Band = 32, Margin = 3;
    const BayerFrame *probe[Probes];
    for (int i = 0; i < Probes; ++i) probe[i] = frames[std::size_t(i) * (count - 1) / (Probes - 1)];
    const int bands = (height - 2 * Margin + Band - 1) / Band;
    std::vector<std::vector<std::size_t>> found(bands);
    parallelFor(0, bands, [&](int band) {
        const int first = Margin + band * Band, last = std::min(height - Margin, first + Band);
        const int top = first - Margin, rows = last + Margin - top;
        std::vector<float> mean(std::size_t(rows) * width);
        for (const BayerFrame *f : probe) {
            const uint16_t *in = &f->pixels[std::size_t(top) * width];
            for (std::size_t i = 0; i < mean.size(); ++i) mean[i] += (1.0f / Probes) * float(in[i]);
        }
        for (int y = first; y < last; ++y) {
            const float *row = &mean[std::size_t(y - top) * width];
            const auto at = [&](int x, int dx, int dy) { return row[x + dx + dy * width]; };
            for (int x = Margin; x < width - Margin; ++x) {
                const float v = row[x];
                // Most pixels end here.
                if (v - std::min(row[x - 2], row[x + 2]) <= 0.7f * floor) continue;
                std::array<float, 8> around;
                for (int k = 0; k < 8; ++k) around[k] = at(x, ring[k][0], ring[k][1]);
                const float level = ringMedian(around), excess = v - level;
                if (excess <= 0.7f * floor) continue;
                // One neighbour may be hot as well (they come in pairs).
                std::nth_element(around.begin(), around.begin() + 6, around.end());
                if (around[6] - level > 0.35f * excess) continue;
                // The four pixels next to it, each against its own colour
                // further out: light spreads to them, a defect does not.
                const float beside = 0.25f * (at(x, -1, 0) + at(x, 1, 0) + at(x, 0, -1) + at(x, 0, 1))
                        - (at(x, -1, -2) + at(x, -1, 2) + at(x, -3, 0) + at(x, 1, -2) + at(x, 1, 2) + at(x, 3, 0)
                           + at(x, -2, -1) + at(x, 2, -1) + at(x, 0, -3) + at(x, -2, 1) + at(x, 2, 1) + at(x, 0, 3))
                          / 12.0f;
                if (beside > 0.1f * excess + 0.1f * floor) continue;
                found[band].push_back(std::size_t(y) * width + x);
            }
        }
    });
    // Kept where the frames agree: well above the floor on average and
    // steady from frame to frame. Strong ones may blink (real ones were on
    // in 9 and 11 of 15 frames).
    const auto levelIn = [&](const BayerFrame &f, std::size_t i) {
        std::array<float, 8> around;
        for (int k = 0; k < 8; ++k)
            around[k] = float(f.pixels[std::size_t(std::ptrdiff_t(i) + ring[k][0] + std::ptrdiff_t(ring[k][1]) * width)]);
        return ringMedian(around);
    };
    parallelFor(0, bands, [&](int band) {
        std::vector<std::size_t> kept;
        for (std::size_t i : found[band]) {
            const int phase = int(((i / width) & 1) * 2 + ((i % width) & 1));
            double sum = 0, squares = 0, signal = 0;
            for (const BayerFrame *f : frames) {
                const double level = levelIn(*f, i), excess = double(f->pixels[i]) - level;
                sum += excess;
                squares += excess * excess;
                signal += level - f->black[phase];
            }
            const double mean = sum / count, variance = std::max(0.0, squares / count - mean * mean) / (count - 1);
            const double steady = mean > 4.0 * floor ? 4.0 : 6.0;
            if (mean > std::max(double(floor), share * signal / count) && mean > steady * std::sqrt(variance))
                kept.push_back(i);
        }
        found[band].swap(kept);
    });
    std::vector<std::size_t> hot;
    for (const std::vector<std::size_t> &band : found) hot.insert(hot.end(), band.begin(), band.end());
    if (hot.empty()) return 0;
    parallelFor(0, count, [&](int n) {
        std::vector<uint16_t> level(hot.size());
        for (std::size_t k = 0; k < hot.size(); ++k) level[k] = uint16_t(std::lround(levelIn(*frames[n], hot[k])));
        for (std::size_t k = 0; k < hot.size(); ++k) frames[n]->pixels[hot[k]] = level[k];
    });
    return int(hot.size());
}

void fft16x16Forward(float *re, float *im)
{
    forward2d(re, im);
}

Planes toPlanes(const BayerFrame &frame, double exposureGain)
{
    Planes planes;
    planes.width = frame.width / 2;
    planes.height = frame.height / 2;
    planes.clip = float(exposureGain);
    float scale[4];
    for (int k = 0; k < 4; ++k) {
        planes.phase[k].resize(std::size_t(planes.width) * planes.height);
        scale[k] = float(exposureGain / std::max(1.0, frame.white - frame.black[k]));
    }
    parallelFor(0, planes.height, [&](int y) {
        for (int k = 0; k < 4; ++k) {
            const uint16_t *row = &frame.pixels[std::size_t(2 * y + (k >> 1)) * frame.width + (k & 1)];
            float *out = &planes.phase[k][std::size_t(y) * planes.width];
            const float black = float(frame.black[k]);
            for (int x = 0; x < planes.width; ++x) out[x] = (float(row[2 * x]) - black) * scale[k];
        }
    });
    return planes;
}

std::vector<float> grayImage(const Planes &planes)
{
    std::vector<float> gray(std::size_t(planes.width) * planes.height);
    parallelFor(0, planes.height, [&](int y) {
        const std::size_t base = std::size_t(y) * planes.width;
        for (int x = 0; x < planes.width; ++x) {
            const std::size_t i = base + x;
            gray[i] = 0.25f * (planes.phase[0][i] + planes.phase[1][i] + planes.phase[2][i] + planes.phase[3][i]);
        }
    });
    return gray;
}

double sharpness(const std::vector<float> &gray, int width, int height)
{
    // Gradient energy of the most detailed tenth of the frame: shake blurs
    // edges and texture, while flat areas (walls, sky) only carry noise,
    // which at high ISO swamped a whole-frame average (real 8-frame burst:
    // 0.4% spread over the frame, 4% on the detailed rack).
    const Image small = boxDown(ImageView(width, height, gray.data()), 2);
    const int tile = 32;
    const int tilesX = std::max(1, (small.width - 1) / tile), tilesY = std::max(1, (small.height - 1) / tile);
    std::vector<double> energy(std::size_t(tilesX) * tilesY, 0.0);
    parallelFor(0, tilesY, [&](int ty) {
        const int last = ty == tilesY - 1 ? small.height : 1 + (ty + 1) * tile;
        for (int y = 1 + ty * tile; y < last; ++y) {
            for (int x = 1; x < small.width; ++x) {
                const float c = small.data[std::size_t(y) * small.width + x];
                energy[std::size_t(ty) * tilesX + std::min(tilesX - 1, (x - 1) / tile)]
                        += std::abs(c - small.data[std::size_t(y) * small.width + x - 1])
                        + std::abs(c - small.data[std::size_t(y - 1) * small.width + x]);
            }
        }
    });
    const std::size_t top = std::max<std::size_t>(1, energy.size() / 10);
    std::nth_element(energy.begin(), energy.begin() + (energy.size() - top), energy.end());
    double sum = 0;
    for (std::size_t i = energy.size() - top; i < energy.size(); ++i) sum += energy[i];
    return sum / (double(top) * tile * tile);
}

// --- Alignment -----------------------------------------------------------------

namespace {

struct LevelSpec {
    int tile, radius;
    bool l1;
    bool subpixel;
};

struct Field {
    int tilesX = 0, tilesY = 0, stride = 0, tile = 0;
    std::vector<TileOffset> offsets;
    const TileOffset &at(int tx, int ty) const
    {
        return offsets[std::size_t(clampIndex(ty, tilesY)) * tilesX + clampIndex(tx, tilesX)];
    }
};

double tileCost(const ImageView &ref, const ImageView &alt, int ox, int oy, int tile, int dx, int dy,
                bool l1, double limit)
{
    const bool inside = ox >= 0 && oy >= 0 && ox + tile <= ref.width && oy + tile <= ref.height
            && ox + dx >= 0 && oy + dy >= 0 && ox + dx + tile <= alt.width && oy + dy + tile <= alt.height;
    double cost = 0;
    for (int y = 0; y < tile; ++y) {
        if (inside) {
            const float *r = &ref.data[std::size_t(oy + y) * ref.width + ox];
            const float *a = &alt.data[std::size_t(oy + y + dy) * alt.width + ox + dx];
            float row = 0.0f;
            if (l1) {
                for (int x = 0; x < tile; ++x) row += std::abs(r[x] - a[x]);
            } else {
                for (int x = 0; x < tile; ++x) {
                    const float d = r[x] - a[x];
                    row += d * d;
                }
            }
            cost += row;
        } else {
            for (int x = 0; x < tile; ++x) {
                const float d = ref.at(ox + x, oy + y) - alt.at(ox + x + dx, oy + y + dy);
                cost += l1 ? std::abs(d) : d * d;
            }
        }
        if (cost >= limit) return cost; // cannot beat the current best
    }
    return cost;
}

// tileCost() of the four offsets dx .. dx + 3 at once, for tiles inside both
// images: the same sums in the same order.
void tileCost4(const ImageView &ref, const ImageView &alt, int ox, int oy, int tile, int dx, int dy,
               bool l1, double limit, double *cost)
{
    std::fill(cost, cost + 4, 0.0);
    for (int y = 0; y < tile; ++y) {
        const float *r = ref.data + std::size_t(oy + y) * ref.width + ox;
        const float *a = alt.data + std::size_t(oy + y + dy) * alt.width + ox + dx;
        Lanes row = {0, 0, 0, 0};
        for (int x = 0; x < tile; ++x) {
            Lanes there;
            std::memcpy(&there, a + x, sizeof(there));
            const Lanes d = r[x] - there;
            row += l1 ? (d < 0 ? -d : d) : d * d;
        }
        for (int k = 0; k < 4; ++k) cost[k] += double(row[k]);
        if (cost[0] >= limit && cost[1] >= limit && cost[2] >= limit && cost[3] >= limit) return;
    }
}

// Lucas-Kanade refinement of a whole-pixel tile offset: solves for the
// fractional shift from the reference gradients, resampling the alternate
// bilinearly, a few iterations.
void refineSubpixel(const ImageView &ref, const ImageView &alt, int ox, int oy, int tile, TileOffset *offset)
{
    // Reference values and gradients once (tile <= 16).
    float value[256], gradX[256], gradY[256];
    double xx = 0, xy = 0, yy = 0;
    const bool refInside = ox >= 1 && oy >= 1 && ox + tile < ref.width && oy + tile < ref.height;
    for (int y = 0; y < tile; ++y) {
        if (refInside) {
            const float *row = ref.data + std::size_t(oy + y) * ref.width + ox;
            const float *above = row - ref.width, *below = row + ref.width;
            float *v = value + y * tile, *gx = gradX + y * tile, *gy = gradY + y * tile;
            for (int x = 0; x < tile; ++x) {
                v[x] = row[x];
                gx[x] = 0.5f * (row[x + 1] - row[x - 1]);
                gy[x] = 0.5f * (below[x] - above[x]);
            }
        }
        for (int x = 0; x < tile; ++x) {
            const int i = y * tile + x;
            if (!refInside) {
                value[i] = ref.at(ox + x, oy + y);
                gradX[i] = 0.5f * (ref.at(ox + x + 1, oy + y) - ref.at(ox + x - 1, oy + y));
                gradY[i] = 0.5f * (ref.at(ox + x, oy + y + 1) - ref.at(ox + x, oy + y - 1));
            }
            xx += double(gradX[i]) * gradX[i];
            xy += double(gradX[i]) * gradY[i];
            yy += double(gradY[i]) * gradY[i];
        }
    }
    const double det = xx * yy - xy * xy;
    if (!(det > 1e-12) || det < 1e-4 * (xx + yy) * (xx + yy)) return; // flat or a single edge
    float fx = 0, fy = 0;
    for (int iteration = 0; iteration < 3; ++iteration) {
        double bx = 0, by = 0;
        const int ix = int(std::floor(fx)), iy = int(std::floor(fy));
        const float ax = fx - ix, ay = fy - iy;
        const int sx0 = ox + offset->dx + ix, sy0 = oy + offset->dy + iy;
        const bool inside = sx0 >= 0 && sy0 >= 0 && sx0 + tile + 1 < alt.width && sy0 + tile + 1 < alt.height;
        for (int y = 0; y < tile; ++y) {
            const float *top = inside ? &alt.data[std::size_t(sy0 + y) * alt.width + sx0] : nullptr;
            const float *bottom = inside ? top + alt.width : nullptr;
            if (inside) {
                const float *at = value + y * tile;
                float errors[16];
                for (int x = 0; x < tile; ++x)
                    errors[x] = (top[x] + (top[x + 1] - top[x]) * ax) * (1 - ay)
                            + (bottom[x] + (bottom[x + 1] - bottom[x]) * ax) * ay - at[x];
                for (int x = 0; x < tile; ++x) {
                    bx += double(gradX[y * tile + x]) * errors[x];
                    by += double(gradY[y * tile + x]) * errors[x];
                }
                continue;
            }
            for (int x = 0; x < tile; ++x) {
                const float a = alt.at(sx0 + x, sy0 + y), b = alt.at(sx0 + x + 1, sy0 + y);
                const float c = alt.at(sx0 + x, sy0 + y + 1), d = alt.at(sx0 + x + 1, sy0 + y + 1);
                const int i = y * tile + x;
                const float error = (a + (b - a) * ax) * (1 - ay) + (c + (d - c) * ax) * ay - value[i];
                bx += double(gradX[i]) * error;
                by += double(gradY[i]) * error;
            }
        }
        // alt(x + f) ~ ref(x): f -= H^-1 * sum(g * error).
        fx -= float((yy * bx - xy * by) / det);
        fy -= float((xx * by - xy * bx) / det);
        fx = std::max(-1.0f, std::min(1.0f, fx));
        fy = std::max(-1.0f, std::min(1.0f, fy));
    }
    offset->fx = fx;
    offset->fy = fy;
    // Smaller eigenvalue of the structure tensor, per pixel.
    const double trace = xx + yy, gap = std::sqrt(std::max(0.0, (xx - yy) * (xx - yy) + 4 * xy * xy));
    offset->confidence = float(0.5 * (trace - gap) / (tile * tile));
}

// Robust weighted least-squares affine fit of the refined tile offsets.
void fitMotionModel(Alignment *alignment)
{
    struct Sample { double x, y, dx, dy, w; };
    std::vector<Sample> samples;
    for (int ty = 0; ty < alignment->tilesY; ++ty)
        for (int tx = 0; tx < alignment->tilesX; ++tx) {
            const TileOffset &o = alignment->at(tx, ty);
            if (o.confidence <= 0) continue;
            samples.push_back({double(tx * MergeTileStride), double(ty * MergeTileStride),
                               o.dx + o.fx, double(o.dy + o.fy), double(o.confidence)});
        }
    if (samples.size() < 12) return;
    double a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    // A few reweighting rounds: tiles far from the fit (moving objects,
    // repetitive texture) drop out.
    for (int round = 0; round < 4; ++round) {
        double m[3][3] = {{0}}, va[3] = {0}, vb[3] = {0};
        for (const Sample &s : samples) {
            double w = s.w;
            if (round > 0) {
                const double ex = a[0] + a[1] * s.x + a[2] * s.y - s.dx, ey = b[0] + b[1] * s.x + b[2] * s.y - s.dy;
                const double e2 = ex * ex + ey * ey, limit = round == 1 ? 1.0 : 0.25; // plane pixels squared
                if (e2 > limit) continue;
                w /= 1 + e2 / 0.01;
            }
            const double f[3] = {1, s.x, s.y};
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) m[i][j] += w * f[i] * f[j];
                va[i] += w * f[i] * s.dx;
                vb[i] += w * f[i] * s.dy;
            }
        }
        // Solve the 3x3 normal equations (Cramer's rule).
        const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (!(std::abs(det) > 1e-12)) return;
        auto solve = [&](const double *v, double *out) {
            for (int c = 0; c < 3; ++c) {
                double n[3][3];
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) n[i][j] = j == c ? v[i] : m[i][j];
                out[c] = (n[0][0] * (n[1][1] * n[2][2] - n[1][2] * n[2][1])
                          - n[0][1] * (n[1][0] * n[2][2] - n[1][2] * n[2][0])
                          + n[0][2] * (n[1][0] * n[2][1] - n[1][1] * n[2][0])) / det;
            }
        };
        solve(va, a);
        solve(vb, b);
    }
    for (int i = 0; i < 3; ++i) {
        alignment->a[i] = a[i];
        alignment->b[i] = b[i];
    }
    alignment->hasModel = true;
}

Field alignLevel(const ImageView &ref, const ImageView &alt, const LevelSpec &spec, const Field *coarse,
                 int factor)
{
    Field field;
    field.tile = spec.tile;
    field.stride = spec.tile / 2;
    field.tilesX = (ref.width + field.stride - 1) / field.stride + 1;
    field.tilesY = (ref.height + field.stride - 1) / field.stride + 1;
    field.offsets.resize(std::size_t(field.tilesX) * field.tilesY);
    parallelFor(0, field.tilesY, [&](int ty) {
        for (int tx = 0; tx < field.tilesX; ++tx) {
            const int ox = tx * field.stride - field.stride, oy = ty * field.stride - field.stride;
            TileOffset guess;
            if (coarse) {
                // Coarse tile whose centre is nearest to this tile's centre.
                const double cx = (ox + field.tile * 0.5) / factor, cy = (oy + field.tile * 0.5) / factor;
                const int ctx = int(std::lround((cx - coarse->tile * 0.5 + coarse->stride) / coarse->stride));
                const int cty = int(std::lround((cy - coarse->tile * 0.5 + coarse->stride) / coarse->stride));
                const TileOffset &c = coarse->at(ctx, cty);
                guess.dx = c.dx * factor;
                guess.dy = c.dy * factor;
                guess.fx = guess.fy = 0;
            }
            TileOffset best = guess;
            double bestCost = tileCost(ref, alt, ox, oy, field.tile, guess.dx, guess.dy, spec.l1, 1e300);
            const auto take = [&](double cost, int dx, int dy) {
                if (cost < bestCost) {
                    bestCost = cost;
                    best.dx = guess.dx + dx;
                    best.dy = guess.dy + dy;
                }
            };
            // Four at a time where every offset (and the lanes past the
            // last one) stays inside.
            const int reach = spec.radius + 3;
            const bool inside = ox >= 0 && oy >= 0 && ox + field.tile <= ref.width && oy + field.tile <= ref.height
                    && ox + guess.dx - spec.radius >= 0 && oy + guess.dy - spec.radius >= 0
                    && ox + guess.dx + reach + field.tile <= alt.width
                    && oy + guess.dy + spec.radius + field.tile <= alt.height;
            for (int dy = -spec.radius; dy <= spec.radius; ++dy) {
                for (int dx = -spec.radius; inside && dx <= spec.radius; dx += 4) {
                    double cost[4];
                    tileCost4(ref, alt, ox, oy, field.tile, guess.dx + dx, guess.dy + dy, spec.l1, bestCost, cost);
                    for (int k = 0; k < 4 && dx + k <= spec.radius; ++k) take(cost[k], dx + k, dy);
                }
                for (int dx = -spec.radius; !inside && dx <= spec.radius; ++dx) {
                    if (!dx && !dy) continue;
                    take(tileCost(ref, alt, ox, oy, field.tile, guess.dx + dx, guess.dy + dy, spec.l1, bestCost),
                         dx, dy);
                }
            }
            if (spec.subpixel) refineSubpixel(ref, alt, ox, oy, field.tile, &best);
            field.offsets[std::size_t(ty) * field.tilesX + tx] = best;
        }
    });
    return field;
}

} // namespace

// The image and its copies at factors 2, 4, 4 as in HDR+: about +-128 plane
// pixels of search.
struct AlignmentReference::Levels {
    static constexpr int Count = 4;
    Image smaller[Count];
    ImageView view[Count];
    int count = 1;
    static int factor(int level) { return level == 0 ? 2 : 4; }
    Levels(const std::vector<float> &image, int width, int height)
    {
        view[0] = ImageView(width, height, image.data());
        for (int l = 1; l < Count; ++l) {
            if (view[l - 1].width / factor(l - 1) < 16 || view[l - 1].height / factor(l - 1) < 16) break;
            smaller[l] = boxDown(view[l - 1], factor(l - 1));
            view[l] = smaller[l];
            count = l + 1;
        }
    }
};

AlignmentReference::AlignmentReference(const std::vector<float> &image, int width, int height)
    : m_levels(std::make_shared<Levels>(image, width, height))
{
}

Alignment align(const std::vector<float> &reference, const std::vector<float> &alternate, int width,
                int height)
{
    return AlignmentReference(reference, width, height).align(alternate);
}

Alignment AlignmentReference::align(const std::vector<float> &alternate) const
{
    static const LevelSpec specs[4] = {{16, 1, true, true}, {8, 4, false, false}, {8, 4, false, false}, {8, 4, false, false}};
    const Levels &ref = *m_levels;
    const Levels alt(alternate, ref.view[0].width, ref.view[0].height);
    const int levels = ref.count;
    Field field;
    for (int l = levels - 1; l >= 0; --l) {
        const bool hasCoarse = l < levels - 1;
        field = alignLevel(ref.view[l], alt.view[l], specs[l], hasCoarse ? &field : nullptr,
                           hasCoarse ? Levels::factor(l) : 1);
    }
    Alignment alignment;
    alignment.tilesX = field.tilesX;
    alignment.tilesY = field.tilesY;
    alignment.offsets = field.offsets;
    fitMotionModel(&alignment);
    return alignment;
}

std::vector<float> greenTileVariance(const std::vector<float> &greenLevels, const NoiseModel &noise, int cfa)
{
    std::vector<float> variance(greenLevels.size());
    for (std::size_t i = 0; i < greenLevels.size(); ++i) {
        // The mean of the two green samples of a quad: a quarter of the sum
        // of their variances.
        double sum = 0;
        for (int p = 0; p < 4; ++p)
            if (phaseChannel(cfa, p) == 1) sum += noise.variance(p, greenLevels[i]);
        variance[i] = float(sum / 4);
    }
    return variance;
}

void steadyAlignment(Alignment *alignment, const std::vector<float> &greenVariance, AlignmentSupport *support)
{
    const int tilesX = alignment->tilesX, tilesY = alignment->tilesY;
    const std::size_t count = std::size_t(tilesX) * tilesY;
    AlignmentSupport found;
    if (support) *support = found;
    if (!count || alignment->offsets.size() != count || greenVariance.size() != count) return;

    // Structure per tile, 0 .. 1.
    std::vector<float> structure(count, 0.0f);
    struct Sample { double x, y, dx, dy, w; };
    std::vector<Sample> samples;
    for (int ty = 0; ty < tilesY; ++ty) {
        for (int tx = 0; tx < tilesX; ++tx) {
            const std::size_t i = std::size_t(ty) * tilesX + tx;
            const TileOffset &o = alignment->offsets[i];
            const double noise = std::max(1e-12, double(greenVariance[i]) / 4);
            const double w = o.confidence > 0 ? std::max(0.0, std::min(1.0, (o.confidence - 2 * noise) / (8 * noise))) : 0.0;
            structure[i] = float(w);
            found.structured += w > 0.5;
            if (w > 0)
                samples.push_back({double(tx * MergeTileStride), double(ty * MergeTileStride), o.dx + o.fx,
                                   double(o.dy + o.fy), w});
        }
    }
    if (support) *support = found;
    if (found.structured < 12) return;

    auto weightedMedian = [](std::vector<std::pair<float, float>> &values) {
        std::sort(values.begin(), values.end());
        double total = 0, sum = 0;
        for (const auto &v : values) total += v.second;
        for (const auto &v : values) {
            sum += v.second;
            if (sum >= total / 2) return double(v.first);
        }
        return double(values.back().first);
    };
    // The frame's motion: affine, from the median shift.
    double a[3] = {0, 0, 0}, b[3] = {0, 0, 0};
    {
        std::vector<std::pair<float, float>> xs, ys;
        for (const Sample &sample : samples) {
            xs.push_back({float(sample.dx), float(sample.w)});
            ys.push_back({float(sample.dy), float(sample.w)});
        }
        a[0] = weightedMedian(xs);
        b[0] = weightedMedian(ys);
    }
    bool affine = false;
    for (int round = 0; round < 4; ++round) {
        double m[3][3] = {{0}}, va[3] = {0}, vb[3] = {0};
        const double limit = round == 0 ? 4.0 : round == 1 ? 1.0 : 0.25; // plane pixels squared
        int used = 0;
        for (const Sample &sample : samples) {
            const double ex = a[0] + a[1] * sample.x + a[2] * sample.y - sample.dx;
            const double ey = b[0] + b[1] * sample.x + b[2] * sample.y - sample.dy;
            const double e2 = ex * ex + ey * ey;
            if (e2 > limit) continue;
            const double w = sample.w / (1 + e2 / 0.01);
            const double f[3] = {1, sample.x, sample.y};
            for (int i = 0; i < 3; ++i) {
                for (int j = 0; j < 3; ++j) m[i][j] += w * f[i] * f[j];
                va[i] += w * f[i] * sample.dx;
                vb[i] += w * f[i] * sample.dy;
            }
            ++used;
        }
        found.fitted = used;
        const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        // Too few tiles, or all in one place: the shift alone.
        if (used < 24 || !(std::abs(det) > 1e-6 * m[0][0] * m[1][1] * m[2][2])) {
            if (used > 0 && m[0][0] > 0) {
                a[0] = (va[0] - a[1] * m[0][1] - a[2] * m[0][2]) / m[0][0];
                b[0] = (vb[0] - b[1] * m[0][1] - b[2] * m[0][2]) / m[0][0];
            }
            continue;
        }
        auto solve = [&](const double *v, double *out) {
            for (int c = 0; c < 3; ++c) {
                double n[3][3];
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) n[i][j] = j == c ? v[i] : m[i][j];
                out[c] = (n[0][0] * (n[1][1] * n[2][2] - n[1][2] * n[2][1])
                          - n[0][1] * (n[1][0] * n[2][2] - n[1][2] * n[2][0])
                          + n[0][2] * (n[1][0] * n[2][1] - n[1][1] * n[2][0])) / det;
            }
        };
        solve(va, a);
        solve(vb, b);
        affine = true;
    }
    auto model = [&](int tx, int ty, double *mx, double *my) {
        const double u = tx * MergeTileStride, v = ty * MergeTileStride;
        *mx = a[0] + a[1] * u + a[2] * v;
        *my = b[0] + b[1] * u + b[2] * v;
    };

    // Around every tile: every other tile within four (they overlap by half).
    const int radius = 4, step = 2;
    const double limit = 1.5;
    const std::vector<TileOffset> own = alignment->offsets;
    std::vector<int> rowReplaced(tilesY, 0);
    parallelFor(0, tilesY, [&](int ty) {
        std::vector<std::pair<float, float>> xs, ys;
        for (int tx = 0; tx < tilesX; ++tx) {
            const std::size_t i = std::size_t(ty) * tilesX + tx;
            xs.clear();
            ys.clear();
            for (int ny = ty - radius; ny <= ty + radius; ny += step) {
                if (ny < 0 || ny >= tilesY) continue;
                for (int nx = tx - radius; nx <= tx + radius; nx += step) {
                    if (nx < 0 || nx >= tilesX) continue;
                    const std::size_t j = std::size_t(ny) * tilesX + nx;
                    if (!(structure[j] > 0)) continue;
                    xs.push_back({float(own[j].dx + own[j].fx), structure[j]});
                    ys.push_back({float(own[j].dy + own[j].fy), structure[j]});
                }
            }
            double mx, my;
            model(tx, ty, &mx, &my);
            double x = mx, y = my;
            if (!xs.empty()) {
                // xs and ys are sorted apart below: the refinement goes by
                // each axis' own values.
                const double medianX = weightedMedian(xs), medianY = weightedMedian(ys);
                double sumX = 0, weightX = 0, sumY = 0, weightY = 0;
                for (const auto &v : xs)
                    if (std::abs(v.first - medianX) <= limit) {
                        sumX += double(v.second) * v.first;
                        weightX += v.second;
                    }
                for (const auto &v : ys)
                    if (std::abs(v.first - medianY) <= limit) {
                        sumY += double(v.second) * v.first;
                        weightY += v.second;
                    }
                // One tile's worth of weight on the fit where it agrees.
                const bool agrees = std::abs(medianX - mx) <= limit && std::abs(medianY - my) <= limit;
                const double prior = agrees ? 1.0 : 0.0;
                if (weightX + prior >= 1.0 && weightY + prior >= 1.0) {
                    x = (sumX + prior * mx) / (weightX + prior);
                    y = (sumY + prior * my) / (weightY + prior);
                }
            }
            // A tile with clear structure knows its own place best, be it
            // with the others or not (something moving).
            TileOffset &out = alignment->offsets[i];
            if (structure[i] > 0.5f) continue;
            const int dx = int(std::lround(x)), dy = int(std::lround(y));
            rowReplaced[ty] += dx != out.dx || dy != out.dy;
            out.dx = dx;
            out.dy = dy;
            out.fx = float(x - dx);
            out.fy = float(y - dy);
        }
    });
    for (int n : rowReplaced) found.replaced += n;
    for (int i = 0; i < 3; ++i) {
        alignment->a[i] = a[i];
        alignment->b[i] = b[i];
    }
    alignment->hasModel = affine;
    // The largest shift at the corners and the centre.
    const int cornersX[5] = {0, tilesX - 1, 0, tilesX - 1, tilesX / 2}, cornersY[5] = {0, 0, tilesY - 1, tilesY - 1, tilesY / 2};
    found.shift = 0;
    for (int c = 0; c < 5; ++c) {
        double mx, my;
        model(cornersX[c], cornersY[c], &mx, &my);
        found.shift = std::max(found.shift, std::hypot(mx, my));
    }
    if (support) *support = found;
}

std::vector<float> steadyStrength(const std::vector<AlignmentSupport> &support)
{
    std::vector<float> strength(support.size(), 1.0f);
    for (std::size_t i = 0; i < support.size(); ++i) {
        // A fit on a handful of tiles says little about the whole picture.
        if (support[i].shift < 0 || support[i].fitted < 100) continue;
        const float t = std::max(0.0f, std::min(1.0f, float((0.3 - support[i].shift) / 0.2)));
        strength[i] = 1.0f + (SteadyBoost - 1.0f) * t * t * (3.0f - 2.0f * t);
    }
    return strength;
}

// --- Noise -----------------------------------------------------------------------

bool noiseFromProfile(const std::vector<double> &profile, NoiseModel *model)
{
    if (profile.size() != 2 && profile.size() < 8) return false;
    for (int p = 0; p < 4; ++p) {
        const int index = profile.size() == 2 ? 0 : 2 * p;
        const double s = profile[index], o = profile[index + 1];
        if (!std::isfinite(s) || !std::isfinite(o) || s <= 0 || s > 1 || o > 1 || o < -s) return false;
        model->scale[p] = s;
        model->offset[p] = std::max(1e-10, o);
    }
    return true;
}

bool NoiseCalibration::valid() const
{
    if (width <= 0 || height <= 0 || !(scalePerIso > 0) || !(scalePerIso < 1e-4) || !(maxIso > 0) || modes.empty())
        return false;
    for (double value : offset)
        if (!std::isfinite(value) || value < 0) return false;
    for (const Mode &mode : modes)
        if (!(mode.gain > 0) || !(mode.maxIso > mode.minIso) || !(mode.maxMs > mode.minMs)) return false;
    return true;
}

bool NoiseCalibration::model(double iso, double exposureMs, NoiseModel *noise) const
{
    if (!valid() || !(iso > 0) || !(exposureMs > 0)) return false;
    for (const Mode &mode : modes) {
        if (iso < mode.minIso || iso >= mode.maxIso || exposureMs < mode.minMs || exposureMs >= mode.maxMs) continue;
        const double e = std::min(mode.gain * iso, maxIso);
        noise->scale.fill(scalePerIso * e);
        noise->offset.fill(std::max(1e-10, offset[0] + offset[1] * e + offset[2] * e * e));
        return true;
    }
    return false;
}

bool noiseCalibrationFits(const NoiseModel &calibrated, const NoiseModel &measured, double level)
{
    if (!(level > 0)) return true; // nothing was measured
    const double ratio = measured.meanVariance(level) / calibrated.meanVariance(level);
    return ratio > 0.7 && ratio < 12;
}

NoiseModel estimateNoise(const Planes &planes, double *level)
{
    double levelSum = 0;
    std::size_t levelCount = 0;
    // Residual against the 4-neighbour mean has variance 1.25 * sigma^2 for
    // white noise. Texture only adds variance, so a low percentile of 16x16
    // block variances per brightness bin tracks the noise floor.
    const int block = 16, bins = 24;
    const double minSignal = 1e-3, maxSignal = 0.9;
    NoiseModel model;
    for (int p = 0; p < 4; ++p) {
        const std::vector<float> &plane = planes.phase[p];
        const int bx = (planes.width - 2) / block, by = (planes.height - 2) / block;
        std::vector<std::vector<double>> binned(bins);
        std::vector<double> binSignal(bins, 0.0);
        std::vector<std::vector<std::pair<double, double>>> perRow(std::max(0, by));
        parallelFor(0, by, [&](int j) {
            for (int i = 0; i < bx; ++i) {
                double mean = 0, residual = 0;
                bool clipped = false;
                for (int y = 1 + j * block; y < 1 + (j + 1) * block; ++y) {
                    const float *row = &plane[std::size_t(y) * planes.width];
                    const float *up = row - planes.width, *down = row + planes.width;
                    for (int x = 1 + i * block; x < 1 + (i + 1) * block; ++x) {
                        const float v = row[x];
                        clipped = clipped || v >= planes.clip * 0.95f;
                        const float r = v - 0.25f * (row[x - 1] + row[x + 1] + up[x] + down[x]);
                        mean += v;
                        residual += double(r) * r;
                    }
                }
                if (clipped) continue;
                mean /= block * block;
                residual /= block * block * 1.25;
                if (mean > minSignal * planes.clip && mean < maxSignal * planes.clip)
                    perRow[j].push_back(std::make_pair(mean, residual));
            }
        });
        for (const auto &row : perRow) {
            for (const auto &sample : row) {
                const double t = std::log(sample.first / (minSignal * planes.clip))
                        / std::log(maxSignal / minSignal);
                const int bin = std::max(0, std::min(bins - 1, int(t * bins)));
                binned[bin].push_back(sample.second);
                binSignal[bin] += sample.first;
                levelSum += std::log(sample.first);
            }
            levelCount += row.size();
        }
        // Weighted least squares of variance = s * mean + o over the bins,
        // weights 1/variance^2 so dark and bright bins count alike.
        double sw = 0, sx = 0, sy = 0, sxx = 0, sxy = 0;
        int used = 0;
        for (int b = 0; b < bins; ++b) {
            std::vector<double> &values = binned[b];
            if (values.size() < 8) continue;
            const double meanSignal = binSignal[b] / values.size();
            const std::size_t k = values.size() / 5;
            std::nth_element(values.begin(), values.begin() + k, values.end());
            // A 256-sample variance has ~9% spread; its 20th percentile sits
            // about 8% below the true value.
            const double v = values[k] / 0.92;
            if (!(v > 0)) continue;
            const double w = 1.0 / (v * v);
            sw += w;
            sx += w * meanSignal;
            sy += w * v;
            sxx += w * meanSignal * meanSignal;
            sxy += w * meanSignal * v;
            ++used;
        }
        double s = 0, o = 0;
        const double det = sw * sxx - sx * sx;
        if (used >= 2 && det > 0) {
            s = (sw * sxy - sx * sy) / det;
            o = (sy - s * sx) / sw;
        }
        if (!(s > 0) || !std::isfinite(s)) {
            // Too little flat area: assume pure shot noise at the bin average.
            s = used ? std::max(1e-7, sy / std::max(sx, 1e-12)) : 1e-4;
            o = 1e-8;
        }
        model.scale[p] = s;
        model.offset[p] = std::max(1e-10, o);
    }
    if (level) *level = levelCount ? std::exp(levelSum / levelCount) : -1.0;
    return model;
}

// --- Merge -------------------------------------------------------------------------

namespace {

// Loads the 16x16 tiles of all four phase planes of a mosaic in one pass,
// normalised like toPlanes().
void loadMosaicTiles(const BayerFrame &frame, const float *black, const float *scale, int originX,
                     int originY, float (*tiles)[256])
{
    const int width = frame.width / 2, height = frame.height / 2;
    const bool insideX = originX >= 0 && originX + MergeTileSize <= width;
    for (int y = 0; y < MergeTileSize; ++y) {
        const int py = reflect(originY + y, height);
        for (int half = 0; half < 2; ++half) {
            const uint16_t *row = &frame.pixels[std::size_t(2 * py + half) * frame.width];
            float *even = tiles[2 * half] + y * MergeTileSize, *odd = tiles[2 * half + 1] + y * MergeTileSize;
            const float blackEven = black[2 * half], blackOdd = black[2 * half + 1];
            const float scaleEven = scale[2 * half], scaleOdd = scale[2 * half + 1];
            if (insideX) {
                const uint16_t *from = row + 2 * originX;
                for (int x = 0; x < MergeTileSize; ++x) {
                    even[x] = (float(from[2 * x]) - blackEven) * scaleEven;
                    odd[x] = (float(from[2 * x + 1]) - blackOdd) * scaleOdd;
                }
                continue;
            }
            for (int x = 0; x < MergeTileSize; ++x) {
                const int px = reflect(originX + x, width);
                even[x] = (float(row[2 * px]) - blackEven) * scaleEven;
                odd[x] = (float(row[2 * px + 1]) - blackOdd) * scaleOdd;
            }
        }
    }
}

// Mirror index (-k) of each 16x16 DFT coefficient.
struct MirrorTable {
    int index[256];
    MirrorTable()
    {
        for (int ky = 0; ky < 16; ++ky)
            for (int kx = 0; kx < 16; ++kx) index[ky * 16 + kx] = ((16 - ky) & 15) * 16 + ((16 - kx) & 15);
    }
};

const MirrorTable &mirror()
{
    static const MirrorTable instance;
    return instance;
}

// Spectra of two real tiles from one complex transform of a + ib.
void forwardPair(const float *a, const float *b, float *ar, float *ai, float *br, float *bi)
{
    float zr[256], zi[256];
    std::copy(a, a + 256, zr);
    std::copy(b, b + 256, zi);
    forward2d(zr, zi);
    const int *m = mirror().index;
    for (int k = 0; k < 256; ++k) {
        const int j = m[k];
        ar[k] = 0.5f * (zr[k] + zr[j]);
        ai[k] = 0.5f * (zi[k] - zi[j]);
        br[k] = 0.5f * (zi[k] + zi[j]);
        bi[k] = -0.5f * (zr[k] - zr[j]);
    }
}

// Inverse of two Hermitian spectra from one complex transform; outputs are
// scaled by 256 (the unnormalised DFT).
void inversePair(const float *ar, const float *ai, const float *br, const float *bi, float *a, float *b)
{
    float xr[256], xi[256];
    for (int k = 0; k < 256; ++k) {
        // conj(A + iB): the forward transform then inverts.
        xr[k] = ar[k] - bi[k];
        xi[k] = -(ai[k] + br[k]);
    }
    forward2d(xr, xi);
    for (int k = 0; k < 256; ++k) {
        a[k] = xr[k];
        b[k] = -xi[k];
    }
}

// Shared merge over any frame storage: load(z, x, y, tiles) fills the four
// phase tiles of frame z (0 is the reference). Two real planes share each
// complex FFT.
template <typename Load>
Planes mergeFrames(int width, int height, float clip, int frameCount, Load load,
                   const std::vector<Alignment> &alignments, const NoiseModel &noise,
                   const MergeOptions &options, MergeStats *stats)
{
    const int tilesX = mergeTileCount(width), tilesY = mergeTileCount(height);
    Planes out;
    out.width = width;
    out.height = height;
    out.clip = clip;
    for (int p = 0; p < 4; ++p) out.phase[p].assign(std::size_t(width) * height, 0.0f);

    const TileTables &tables = tileTables();
    const float temporal = float(std::max(0.0, options.temporalStrength));
    const float spatial = float(std::max(0.0, options.spatialStrength));
    const float floor = float(std::max(0.0, std::min(1.0, options.spatialFloor)));
    const float pilot = float(std::max(0.0, options.spatialPilot));
    const float *tileNoise = options.tileNoise && options.tileNoise->size() == std::size_t(tilesX) * tilesY
            ? options.tileNoise->data() : nullptr;
    const NoiseSpectrum *spectrum = options.spectrum && options.spectrum->valid && options.tileLevel
            && options.tileLevel->size() == std::size_t(tilesX) * tilesY ? options.spectrum : nullptr;
    std::vector<double> rowRejection(tilesY, 0.0);
    std::vector<double> rowFrames(tilesY, 0.0);
    std::vector<float> tileFrames(std::size_t(tilesX) * tilesY, float(frameCount));
    // Weights of shaken frames per frequency (MergeOptions::frameBlur):
    // beside the plain merge, (reference + sum w (alternate + a (reference
    // - alternate))) / (1 + sum w) per coefficient; the result lies between
    // the two (below).
    bool weighted = false;
    if (options.frameBlur && frameCount > 1 && options.frameBlur->size() == std::size_t(frameCount - 1)) {
        for (float blur : *options.frameBlur) weighted = weighted || blur > MergeBlurFloor;
    }
    // Frames that did not move (MergeOptions::steadyStrength): three bands
    // of the tile's spectrum, DC with the lowest, and how far the pooled
    // difference may exceed the noise's (3.5 times its own spread over the
    // band's coefficients and four planes, at least a fifth).
    const std::vector<float> *steady = options.steadyStrength && frameCount > 1
            && options.steadyStrength->size() == std::size_t(frameCount - 1) ? options.steadyStrength : nullptr;
    uint8_t steadyBand[256];
    float steadyTolerance[3], steadyCount[3] = {0, 0, 0};
    for (int i = 0; i < 256; ++i) {
        steadyBand[i] = uint8_t(tables.band[i] <= 1 ? 0 : tables.band[i] <= 4 ? 1 : 2);
        steadyCount[steadyBand[i]] += 4;
    }
    for (int b = 0; b < 3; ++b) steadyTolerance[b] = std::max(0.2f, 3.5f / std::sqrt(steadyCount[b]));
    std::vector<float> weights, weightNorm, weightSquares;
    double weightedFrames = frameCount;
    if (weighted) {
        weights.resize(std::size_t(frameCount - 1) * 256);
        weightNorm.assign(256, 1.0f);
        weightSquares.assign(256, 1.0f);
        for (int z = 1; z < frameCount; ++z) {
            const float blur = std::max(0.0f, (*options.frameBlur)[z - 1]);
            for (int i = 0; i < 256; ++i) {
                // tables.radius is 1 at the corner of the spectrum: 0.707
                // cycles per pixel.
                const float w = blur > MergeBlurFloor ? mergeBlurWeight(blur, tables.radius[i] * 0.70710678f) : 1.0f;
                weights[std::size_t(z - 1) * 256 + i] = w;
                weightNorm[i] += w;
                weightSquares[i] += w * w;
            }
        }
    }

    // Tile rows two apart never overlap, so each pass can run in parallel.
    for (int pass = 0; pass < 2; ++pass) {
        parallelFor(0, (tilesY + 1 - pass) / 2, [&](int index) {
            const int ty = 2 * index + pass;
            float tile[4][256], rr[4][256], ri[4][256], ar[4][256], ai[4][256], mr[4][256], mi[4][256];
            double rejection = 0;
            // The same sums with the shaken frames' weights.
            float wr[4][256], wi[4][256], wpulled[4][256], wkept2[4][256];
            double frames = 0;
            for (int tx = 0; tx < tilesX; ++tx) {
                const int ox = tx * MergeTileStride - MergeTileStride;
                const int oy = ty * MergeTileStride - MergeTileStride;
                load(0, ox, oy, tile);
                // Variance of an unnormalised 256-point DFT coefficient, and
                // what an alternate may differ by.
                float sigma2[4][256], threshold[4][256];
                for (int p = 0; p < 4; ++p) {
                    if (spectrum) {
                        const float level = (*options.tileLevel)[ty * tilesX + tx];
                        float bandNoise[NoiseSpectrum::Bands];
                        for (int b = 0; b < NoiseSpectrum::Bands; ++b) {
                            bandNoise[b] = std::max(1e-12f, spectrum->at(p, level, b)) * 256.0f;
                            if (tileNoise) bandNoise[b] *= tileNoise[ty * tilesX + tx];
                        }
                        for (int i = 0; i < 256; ++i) sigma2[p][i] = bandNoise[tables.band[i]];
                    } else {
                        double mean = 0;
                        for (int i = 0; i < 256; ++i) mean += tile[p][i];
                        float whole = float(noise.variance(p, mean / 256) * 256.0);
                        if (tileNoise) whole *= tileNoise[ty * tilesX + tx];
                        std::fill(sigma2[p], sigma2[p] + 256, whole);
                    }
                    for (int i = 0; i < 256; ++i) threshold[p][i] = temporal * sigma2[p][i];
                }
                forwardPair(tile[0], tile[1], rr[0], ri[0], rr[1], ri[1]);
                forwardPair(tile[2], tile[3], rr[2], ri[2], rr[3], ri[3]);
                for (int p = 0; p < 4; ++p) {
                    std::copy(rr[p], rr[p] + 256, mr[p]);
                    std::copy(ri[p], ri[p] + 256, mi[p]);
                }
                // Per coefficient the merge is ((1 + sum a) reference
                // + sum (1 - a) alternate) / N, so its noise variance is that
                // of one frame times ((1 + sum a)^2 + sum (1 - a)^2) / N^2;
                // the tile's is the mean over its coefficients.
                float pulled[4][256], kept2[4][256];
                const bool trackFrames = frameCount > 1;
                if (trackFrames) {
                    std::fill(&pulled[0][0], &pulled[0][0] + 4 * 256, 1.0f);
                    std::fill(&kept2[0][0], &kept2[0][0] + 4 * 256, 0.0f);
                }
                if (weighted) {
                    for (int p = 0; p < 4; ++p) {
                        std::copy(rr[p], rr[p] + 256, wr[p]);
                        std::copy(ri[p], ri[p] + 256, wi[p]);
                    }
                    std::fill(&wpulled[0][0], &wpulled[0][0] + 4 * 256, 1.0f);
                    std::fill(&wkept2[0][0], &wkept2[0][0] + 4 * 256, 0.0f);
                }
                for (int z = 1; z < frameCount; ++z) {
                    const TileOffset offset = z - 1 < int(alignments.size())
                            && alignments[z - 1].tilesX == tilesX && alignments[z - 1].tilesY == tilesY
                            ? alignments[z - 1].at(tx, ty) : TileOffset();
                    load(z, ox + offset.dx, oy + offset.dy, tile);
                    forwardPair(tile[0], tile[1], ar[0], ai[0], ar[1], ai[1]);
                    forwardPair(tile[2], tile[3], ar[2], ai[2], ar[3], ai[3]);
                    const float *frameWeights = weighted ? &weights[std::size_t(z - 1) * 256] : nullptr;
                    // More strength per band where a steady frame shows
                    // what the reference does.
                    float bandStrength[3] = {1, 1, 1};
                    const float boost = steady ? (*steady)[z - 1] : 1.0f;
                    if (boost > 1.0f) {
                        float pooled[3] = {0, 0, 0};
                        for (int p = 0; p < 4; ++p) {
                            float band[3] = {0, 0, 0}, excess[256];
                            for (int i = 0; i < 256; ++i) {
                                const float dr = rr[p][i] - ar[p][i], di = ri[p][i] - ai[p][i];
                                excess[i] = (dr * dr + di * di) / sigma2[p][i];
                            }
                            for (int i = 0; i < 256; ++i) band[steadyBand[i]] += excess[i];
                            for (int b = 0; b < 3; ++b) pooled[b] += band[b];
                        }
                        float agree = 1.0f;
                        for (int b = 0; b < 3; ++b) {
                            // The difference of two frames has twice the noise.
                            const float excess = std::max(0.0f, pooled[b] / (2.0f * steadyCount[b]) - 1.0f) / steadyTolerance[b];
                            const float e2 = excess * excess;
                            // A frame that differs coarsely differs in its
                            // fine detail too, even where noise hides that.
                            agree = std::min(agree, 1.0f / (1.0f + e2 * e2));
                            bandStrength[b] = 1.0f + (boost - 1.0f) * agree;
                        }
                    }
                    float strength[256];
                    for (int i = 0; i < 256; ++i) strength[i] = bandStrength[steadyBand[i]];
                    // This loop is most of the merge's time: sums in double
                    // and table lookups are kept out of it, so that the
                    // compiler takes four coefficients at once.
                    for (int p = 0; p < 4; ++p) {
                        float weight[256];
                        for (int i = 0; i < 256; ++i) {
                            const float dr = rr[p][i] - ar[p][i], di = ri[p][i] - ai[p][i];
                            const float d2 = dr * dr + di * di;
                            const float a = d2 / (d2 + threshold[p][i] * strength[i] + 1e-30f);
                            const float re = ar[p][i] + a * dr, im = ai[p][i] + a * di;
                            mr[p][i] += re;
                            mi[p][i] += im;
                            weight[i] = a;
                            pulled[p][i] += a;
                            kept2[p][i] += (1.0f - a) * (1.0f - a);
                        }
                        if (frameWeights) {
                            for (int i = 0; i < 256; ++i) {
                                const float a = weight[i], w = frameWeights[i];
                                const float re = ar[p][i] + a * (rr[p][i] - ar[p][i]);
                                const float im = ai[p][i] + a * (ri[p][i] - ai[p][i]);
                                wr[p][i] += w * re;
                                wi[p][i] += w * im;
                                wpulled[p][i] += w * a;
                                wkept2[p][i] += w * (1.0f - a) * w * (1.0f - a);
                            }
                        }
                        double weightSum = 0;
                        for (int i = 0; i < 256; ++i) weightSum += weight[i];
                        rejection += weightSum / 256;
                    }
                }
                if (trackFrames && !weighted) {
                    double variance = 0;
                    for (int p = 0; p < 4; ++p)
                        for (int i = 0; i < 256; ++i) variance += pulled[p][i] * pulled[p][i] + kept2[p][i];
                    tileFrames[std::size_t(ty) * tilesX + tx] = float(4.0 * 256.0 * frameCount * frameCount / variance);
                }
                const float inverseCount = 1.0f / frameCount;
                double tileVariance = 0, tileWeightVariance = 0;
                for (int p = 0; p < 4; ++p) {
                    for (int i = 0; i < 256; ++i) {
                        float merged2 = sigma2[p][i] / frameCount;
                        float re = mr[p][i] * inverseCount, im = mi[p][i] * inverseCount;
                        if (weighted) {
                            // Between the plain average and the weighted
                            // one by how much signal the coefficient holds
                            // (its power over one frame's noise, in the
                            // plain average): where there is none, the
                            // shaken frames only reduce noise and count
                            // fully; where there is detail to soften, by
                            // their weights.
                            const float scale = 1.0f / weightNorm[i];
                            // (Noise alone leaves 1 / N of a frame's
                            // power in the average, and often twice that.)
                            const float signal = std::max(0.0f, (re * re + im * im) / (sigma2[p][i] + 1e-30f)
                                                          - 2.0f * inverseCount);
                            const float q = signal / (signal + MergeBlurDetail);
                            re += q * (wr[p][i] * scale - re);
                            im += q * (wi[p][i] * scale - im);
                            const float weightVariance = (1.0f - q) * inverseCount + q * weightSquares[i] * scale * scale;
                            merged2 = sigma2[p][i] * weightVariance;
                            tileWeightVariance += weightVariance;
                            tileVariance += (1.0f - q) * (pulled[p][i] * pulled[p][i] + kept2[p][i]) * inverseCount * inverseCount
                                    + q * (wpulled[p][i] * wpulled[p][i] + wkept2[p][i]) * scale * scale;
                        }
                        if (spatial > 0 && i) {
                            const float m2 = re * re + im * im;
                            const float shaping = floor + (1.0f - floor) * tables.radius[i];
                            const float noise = spatial * shaping * merged2;
                            float power = m2;
                            if (pilot > 0) {
                                const float first = m2 / (m2 + pilot * shaping * merged2 + 1e-30f);
                                power = m2 * first * first;
                            }
                            const float shrink = power / (power + noise + 1e-30f);
                            re *= shrink;
                            im *= shrink;
                        }
                        mr[p][i] = re;
                        mi[p][i] = im;
                    }
                }
                if (weighted) {
                    tileFrames[std::size_t(ty) * tilesX + tx] = float(4.0 * 256.0 / tileVariance);
                    frames += 4.0 * 256.0 / tileWeightVariance;
                }
                inversePair(mr[0], mi[0], mr[1], mi[1], tile[0], tile[1]);
                inversePair(mr[2], mi[2], mr[3], mi[3], tile[2], tile[3]);
                for (int p = 0; p < 4; ++p) {
                    std::vector<float> &plane = out.phase[p];
                    for (int y = 0; y < MergeTileSize; ++y) {
                        const int py = oy + y;
                        if (py < 0 || py >= height) continue;
                        const float wy = tables.window[y] / 256.0f;
                        float *row = &plane[std::size_t(py) * width];
                        if (ox >= 0 && ox + MergeTileSize <= width) {
                            float *to = row + ox;
                            const float *from = tile[p] + y * MergeTileSize;
                            for (int x = 0; x < MergeTileSize; ++x) to[x] += from[x] * wy * tables.window[x];
                            continue;
                        }
                        for (int x = 0; x < MergeTileSize; ++x) {
                            const int px = ox + x;
                            if (px < 0 || px >= width) continue;
                            row[px] += tile[p][y * 16 + x] * wy * tables.window[x];
                        }
                    }
                }
            }
            rowRejection[ty] = rejection;
            rowFrames[ty] = frames;
        });
    }
    if (stats) {
        double total = 0;
        for (double r : rowRejection) total += r;
        const double count = double(tilesX) * tilesY * 4 * std::max(1, frameCount - 1);
        stats->rejection = frameCount > 1 ? total / count : 0;
        stats->tilesX = tilesX;
        stats->tilesY = tilesY;
        stats->tileFrames = std::move(tileFrames);
        if (weighted) {
            weightedFrames = 0;
            for (double frames : rowFrames) weightedFrames += frames;
            weightedFrames /= double(tilesX) * tilesY;
        }
        stats->weightedFrames = weightedFrames;
    }
    return out;
}

// NoiseSpectrum of a burst, over any frame storage (load as for mergeFrames).
//
// Every other tile each way, the reference against up to three alternates:
// per band the mean power of the difference, which is twice the noise where
// the scene is the same in both. Where it is not (detail the whole-pixel
// alignment leaves half a pixel off, something moving) the sum of the two
// frames has far more power than their difference; noise alone gives both
// the same. Such bands of a tile are left out: first by the tile's own
// difference, then, with that first estimate, by the noise itself (which
// does not favour the tiles whose difference happens to be large).
template <typename Load>
NoiseSpectrum measureSpectrum(int width, int height, int frameCount, Load load,
                              const std::vector<Alignment> &alignments, const std::vector<float> &levels)
{
    const int Levels = NoiseSpectrum::Levels, Bands = NoiseSpectrum::Bands;
    NoiseSpectrum spectrum;
    const int tilesX = mergeTileCount(width), tilesY = mergeTileCount(height);
    const int alternates = std::min(3, std::min(frameCount - 1, int(alignments.size())));
    if (alternates < 1 || levels.size() != std::size_t(tilesX) * tilesY) return spectrum;
    for (int z = 0; z < alternates; ++z)
        if (alignments[z].tilesX != tilesX || alignments[z].tilesY != tilesY) return spectrum;

    const TileTables &tables = tileTables();
    struct Sample {
        // Of the difference and of the sum, as noise variance per pixel.
        float power[4][NoiseSpectrum::Bands], sum[4][NoiseSpectrum::Bands];
        float total[4]; // all bands
        int level;
    };
    // The first and last tiles reach past the frame.
    const int rows = std::max(0, (tilesY - 2) / 2);
    std::vector<std::vector<Sample>> perRow(rows);
    parallelFor(0, rows, [&](int index) {
        const int ty = 1 + 2 * index;
        float tile[4][256], rr[4][256], ri[4][256], ar[4][256], ai[4][256];
        for (int tx = 1; tx + 1 < tilesX; tx += 2) {
            const int ox = tx * MergeTileStride - MergeTileStride;
            const int oy = ty * MergeTileStride - MergeTileStride;
            load(0, ox, oy, tile);
            forwardPair(tile[0], tile[1], rr[0], ri[0], rr[1], ri[1]);
            forwardPair(tile[2], tile[3], rr[2], ri[2], rr[3], ri[3]);
            double difference[4][NoiseSpectrum::Bands] = {}, sum[4][NoiseSpectrum::Bands] = {};
            for (int z = 1; z <= alternates; ++z) {
                const TileOffset offset = alignments[z - 1].at(tx, ty);
                load(z, ox + offset.dx, oy + offset.dy, tile);
                forwardPair(tile[0], tile[1], ar[0], ai[0], ar[1], ai[1]);
                forwardPair(tile[2], tile[3], ar[2], ai[2], ar[3], ai[3]);
                for (int p = 0; p < 4; ++p) {
                    for (int i = 1; i < 256; ++i) {
                        const float dr = rr[p][i] - ar[p][i], di = ri[p][i] - ai[p][i];
                        const float sr = rr[p][i] + ar[p][i], si = ri[p][i] + ai[p][i];
                        difference[p][tables.band[i]] += dr * dr + di * di;
                        sum[p][tables.band[i]] += sr * sr + si * si;
                    }
                }
            }
            Sample sample;
            sample.level = std::max(0, std::min(Levels - 1, int(levels[std::size_t(ty) * tilesX + tx] * Levels)));
            for (int p = 0; p < 4; ++p) {
                sample.total[p] = 0;
                for (int b = 0; b < Bands; ++b) {
                    sample.total[p] += float(difference[p][b]);
                    const double scale = 1.0 / (2.0 * 256.0 * alternates * tables.bandSize[b]);
                    sample.power[p][b] = float(difference[p][b] * scale);
                    sample.sum[p][b] = float(sum[p][b] * scale);
                }
            }
            perRow[index].push_back(sample);
        }
    });

    // Per level and band: the mean of the tiles left in, without the top
    // twentieth. Clipped tiles do not count:
    // they have no noise, and are told apart by that (next to none of what
    // the level's other tiles differ by).
    const std::size_t enough = 24;
    const float stillFactor = 1.5f;
    std::vector<float> values;
    auto estimate = [&](const NoiseSpectrum *first, NoiseSpectrum *result) {
        bool known[4][NoiseSpectrum::Levels][NoiseSpectrum::Bands] = {};
        int knownCount = 0;
        NoiseSpectrum &spectrum = *result;
        for (int p = 0; p < 4; ++p) {
            for (int l = 0; l < Levels; ++l) {
                values.clear();
                for (const std::vector<Sample> &row : perRow)
                    for (const Sample &sample : row)
                        if (sample.level == l) values.push_back(sample.total[p]);
                if (values.size() < enough) continue;
                std::nth_element(values.begin(), values.begin() + values.size() * 3 / 4, values.end());
                const float clipped = 0.05f * values[values.size() * 3 / 4];
                for (int b = 0; b < Bands; ++b) {
                    values.clear();
                    for (const std::vector<Sample> &row : perRow)
                        for (const Sample &sample : row)
                            if (sample.level == l && sample.total[p] >= clipped
                                    && sample.sum[p][b] <= stillFactor * (first ? first->power[p][l][b] : sample.power[p][b]))
                                values.push_back(sample.power[p][b]);
                    if (values.size() < enough) continue;
                    std::sort(values.begin(), values.end());
                    const std::size_t kept = values.size() - values.size() / 20;
                    double total = 0;
                    for (std::size_t i = 0; i < kept; ++i) total += values[i];
                    spectrum.power[p][l][b] = float(total / kept);
                    known[p][l][b] = true;
                    ++knownCount;
                }
            }
        }
        // Too little held still to tell.
        if (knownCount < 4 * Bands) return false;

        // The gaps (a brightness the scene has little of, a band its detail
        // fills): from the nearest level that has the band, scaled by the bands
        // both have; a band no level has, from the next one that is there.
        for (int p = 0; p < 4; ++p) {
            bool filled[NoiseSpectrum::Levels][NoiseSpectrum::Bands] = {};
            for (int l = 0; l < Levels; ++l) {
                for (int b = 0; b < Bands; ++b) {
                    if (known[p][l][b]) continue;
                    for (int distance = 1; distance < Levels && !filled[l][b]; ++distance) {
                        for (int side = -1; side <= 1 && !filled[l][b]; side += 2) {
                            const int other = l + side * distance;
                            if (other < 0 || other >= Levels || !known[p][other][b]) continue;
                            double mine = 0, theirs = 0;
                            for (int k = 0; k < Bands; ++k) {
                                if (!known[p][l][k] || !known[p][other][k]) continue;
                                mine += spectrum.power[p][l][k];
                                theirs += spectrum.power[p][other][k];
                            }
                            const double scale = theirs > 0 && mine > 0 ? mine / theirs : 1.0;
                            spectrum.power[p][l][b] = float(spectrum.power[p][other][b] * scale);
                            filled[l][b] = true;
                        }
                    }
                }
            }
            for (int l = 0; l < Levels; ++l) {
                for (int b = 0; b < Bands; ++b) {
                    if (known[p][l][b] || filled[l][b]) continue;
                    for (int distance = 1; distance < Bands; ++distance) {
                        const int above = b + distance, below = b - distance;
                        const int other = above < Bands && (known[p][l][above] || filled[l][above]) ? above
                                : below >= 0 && (known[p][l][below] || filled[l][below]) ? below : -1;
                        if (other < 0) continue;
                        spectrum.power[p][l][b] = spectrum.power[p][l][other];
                        break;
                    }
                }
            }
        }
        return true;
    };
    NoiseSpectrum first;
    if (!estimate(nullptr, &first) || !estimate(&first, &spectrum)) return NoiseSpectrum();
    spectrum.valid = true;
    return spectrum;
}

} // namespace

std::vector<float> tileLevels(const std::vector<float> &image, int width, int height)
{
    const int tilesX = mergeTileCount(width), tilesY = mergeTileCount(height);
    std::vector<float> levels(std::size_t(tilesX) * tilesY, 0.0f);
    if (image.size() < std::size_t(width) * height) return levels;
    parallelFor(0, tilesY, [&](int ty) {
        for (int tx = 0; tx < tilesX; ++tx) {
            double sum = 0;
            for (int y = 0; y < MergeTileSize; ++y) {
                const float *row = &image[std::size_t(reflect(ty * MergeTileStride - MergeTileStride + y, height)) * width];
                for (int x = 0; x < MergeTileSize; ++x)
                    sum += row[reflect(tx * MergeTileStride - MergeTileStride + x, width)];
            }
            levels[std::size_t(ty) * tilesX + tx] = float(sum / (MergeTileSize * MergeTileSize));
        }
    });
    return levels;
}

NoiseSpectrum measureNoiseSpectrum(const std::vector<const Planes *> &frames,
                                   const std::vector<Alignment> &alignments, const std::vector<float> &levels)
{
    if (frames.empty() || !frames[0]) return NoiseSpectrum();
    const int width = frames[0]->width, height = frames[0]->height;
    for (const Planes *frame : frames)
        if (!frame || frame->width != width || frame->height != height) return NoiseSpectrum();
    auto load = [&](int z, int originX, int originY, float (*tiles)[256]) {
        for (int p = 0; p < 4; ++p) loadTile(frames[z]->phase[p], width, height, originX, originY, tiles[p]);
    };
    return measureSpectrum(width, height, int(frames.size()), load, alignments, levels);
}

std::vector<float> shakeBlurExcess(const std::vector<double> &blurPx)
{
    std::vector<float> excess;
    for (double blur : blurPx) {
        if (!(blur >= 0)) return std::vector<float>();
    }
    for (std::size_t i = 1; i < blurPx.size(); ++i)
        excess.push_back(float(0.5 * std::sqrt(std::max(0.0, blurPx[i] * blurPx[i] - blurPx[0] * blurPx[0]))));
    return excess;
}

std::vector<float> relativeTileNoise(const MergeStats &stats)
{
    const std::size_t n = stats.tileFrames.size();
    std::vector<float> variance(n);
    for (std::size_t i = 0; i < n; ++i) variance[i] = 1.0f / std::max(1.0f, stats.tileFrames[i]);
    if (n == 0) return variance;
    std::vector<float> sorted = variance;
    std::nth_element(sorted.begin(), sorted.begin() + n / 2, sorted.end());
    const float typical = sorted[n / 2];
    for (float &v : variance) v = std::max(1.0f, v / typical);
    return variance;
}

std::vector<float> tileMapToPixels(const std::vector<float> &tiles, int width, int height)
{
    const int tilesX = mergeTileCount(width), tilesY = mergeTileCount(height);
    std::vector<float> out(std::size_t(width) * height, 1.0f);
    if (tiles.size() != std::size_t(tilesX) * tilesY) return out;
    const float *window = tileTables().window;
    // Each pixel lies in two tiles per axis (stride 8, size 16), whose
    // windows sum to 1.
    parallelFor(0, height, [&](int y) {
        const int ty = (y + MergeTileStride) / MergeTileStride;
        const float wy1 = window[y + MergeTileStride - ty * MergeTileStride], wy0 = 1.0f - wy1;
        const float *row0 = &tiles[std::size_t(ty - 1) * tilesX], *row1 = &tiles[std::size_t(ty) * tilesX];
        float *dst = &out[std::size_t(y) * width];
        for (int x = 0; x < width; ++x) {
            const int tx = (x + MergeTileStride) / MergeTileStride;
            const float wx1 = window[x + MergeTileStride - tx * MergeTileStride], wx0 = 1.0f - wx1;
            dst[x] = wy0 * (wx0 * row0[tx - 1] + wx1 * row0[tx]) + wy1 * (wx0 * row1[tx - 1] + wx1 * row1[tx]);
        }
    });
    return out;
}

Planes merge(const std::vector<const Planes *> &frames, const std::vector<Alignment> &alignments,
             const NoiseModel &noise, const MergeOptions &options, MergeStats *stats)
{
    const Planes &reference = *frames.front();
    return mergeFrames(reference.width, reference.height, reference.clip, int(frames.size()),
                       [&](int z, int x, int y, float (*tiles)[256]) {
                           for (int p = 0; p < 4; ++p)
                               loadTile(frames[z]->phase[p], reference.width, reference.height, x, y, tiles[p]);
                       },
                       alignments, noise, options, stats);
}

Planes merge(const std::vector<const BayerFrame *> &frames, const std::vector<double> &exposureGains,
             const std::vector<Alignment> &alignments, const NoiseModel &noise,
             const MergeOptions &options, MergeStats *stats)
{
    const BayerFrame &reference = *frames.front();
    std::vector<std::array<float, 4>> black(frames.size()), scale(frames.size());
    for (std::size_t z = 0; z < frames.size(); ++z) {
        const double gain = z < exposureGains.size() ? exposureGains[z] : 1.0;
        for (int p = 0; p < 4; ++p) {
            black[z][p] = float(frames[z]->black[p]);
            scale[z][p] = float(gain / std::max(1.0, frames[z]->white - frames[z]->black[p]));
        }
    }
    const float clip = float(exposureGains.empty() ? 1.0 : exposureGains.front());
    return mergeFrames(reference.width / 2, reference.height / 2, clip, int(frames.size()),
                       [&](int z, int x, int y, float (*tiles)[256]) {
                           loadMosaicTiles(*frames[z], black[z].data(), scale[z].data(), x, y, tiles);
                       },
                       alignments, noise, options, stats);
}

namespace {
std::vector<float> gaussianBlur(const std::vector<float> &source, int width, int height, double sigma);
} // namespace

void shadowCleanup(Planes *planes, const NoiseModel &residual, double strength, double fullBelow,
                   double noneAbove, const std::vector<float> *tileNoise)
{
    if (!(strength > 0) || !(noneAbove > fullBelow)) return;
    MergeOptions shrink;
    shrink.spatialStrength = strength;
    shrink.spatialFloor = 0.5;
    shrink.spatialPilot = 2.5 * strength;
    shrink.tileNoise = tileNoise;
    // A bright light (a lamp, a display) dominates the spectrum of every tile
    // it touches, so the shrinkage would leave the dark surroundings in those
    // tiles as they were: a square of grain around small lights. It runs on
    // a copy where pixels from noneAbove up (which it leaves alone anyway)
    // are filled in from their dark surroundings, and each dark pixel takes
    // the change it made there.
    const int width = planes->width, height = planes->height;
    const std::size_t count = std::size_t(width) * height;
    const float ceiling = float(noneAbove);
    std::vector<float> dark(count);
    bool anyBright = false;
    for (std::size_t i = 0; i < count; ++i) {
        const bool below = planes->phase[0][i] < ceiling && planes->phase[1][i] < ceiling
                && planes->phase[2][i] < ceiling && planes->phase[3][i] < ceiling;
        dark[i] = below ? 1.0f : 0.0f;
        anyBright = anyBright || !below;
    }
    Planes filled = *planes;
    if (anyBright) {
        // Normalised convolution: the blurred dark pixels over the blurred
        // mask; the cap where no dark pixel is near.
        const std::vector<float> weight = gaussianBlur(dark, width, height, 3.0);
        for (int p = 0; p < 4; ++p) {
            std::vector<float> &plane = filled.phase[p];
            std::vector<float> sum(count);
            for (std::size_t i = 0; i < count; ++i) sum[i] = plane[i] * dark[i];
            sum = gaussianBlur(sum, width, height, 3.0);
            for (std::size_t i = 0; i < count; ++i)
                if (dark[i] == 0.0f)
                    plane[i] = std::min(ceiling, (sum[i] + 1e-3f * ceiling) / (weight[i] + 1e-3f));
        }
    }
    const Planes cleaned = merge(std::vector<const Planes *>{&filled}, std::vector<Alignment>(), residual, shrink,
                                 nullptr);
    std::vector<float> level(count);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            level[i] = 0.25f * (cleaned.phase[0][i] + cleaned.phase[1][i] + cleaned.phase[2][i] + cleaned.phase[3][i]);
        }
    });
    level = gaussianBlur(level, width, height, 2.0);
    const float low = float(fullBelow), range = float(noneAbove - fullBelow);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            if (dark[i] == 0.0f) continue;
            float t = std::max(0.0f, std::min(1.0f, (level[i] - low) / range));
            const float w = 1.0f - t * t * (3.0f - 2.0f * t);
            for (int p = 0; p < 4; ++p) {
                float &v = planes->phase[p][i];
                v += w * (cleaned.phase[p][i] - v);
            }
        }
    });
}

void restoreFineGrain(Planes *denoised, const Planes &before, const std::array<double, 4> &phaseGains,
                      double amount, double fullBelow, double noneAbove)
{
    const int width = denoised->width, height = denoised->height;
    if (!(amount > 0) || before.width != width || before.height != height) return;
    const std::size_t count = std::size_t(width) * height;
    float gains[4];
    for (int p = 0; p < 4; ++p) gains[p] = phaseGains[p] > 0 ? float(phaseGains[p]) : 1.0f;
    // What was removed, white balanced, as the quads' brightness.
    std::vector<float> removed(count);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            float sum = 0;
            for (int p = 0; p < 4; ++p) sum += (before.phase[p][i] - denoised->phase[p][i]) * gains[p];
            removed[i] = 0.25f * sum;
        }
    });
    const std::vector<float> coarse = gaussianBlur(removed, width, height, GrainScale);
    std::vector<float> level;
    const bool fade = noneAbove > fullBelow;
    if (fade) {
        level.resize(count);
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                level[i] = 0.25f * (denoised->phase[0][i] + denoised->phase[1][i] + denoised->phase[2][i]
                                    + denoised->phase[3][i]);
            }
        });
        level = gaussianBlur(level, width, height, 2.0);
    }
    const float low = float(fullBelow), range = float(noneAbove - fullBelow), share = float(amount);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            float grain = share * (removed[i] - coarse[i]);
            if (fade) {
                const float t = std::max(0.0f, std::min(1.0f, (level[i] - low) / range));
                grain *= t * t * (3.0f - 2.0f * t);
            }
            for (int p = 0; p < 4; ++p) denoised->phase[p][i] += grain / gains[p];
        }
    });
}

std::vector<float> greenImage(const BayerFrame &frame, double exposureGain)
{
    const int width = frame.width / 2, height = frame.height / 2;
    std::vector<float> green(std::size_t(width) * height);
    int phases[2], count = 0;
    for (int p = 0; p < 4 && count < 2; ++p)
        if (phaseChannel(frame.cfa, p) == 1) phases[count++] = p;
    float scale[2], black[2];
    for (int k = 0; k < 2; ++k) {
        black[k] = float(frame.black[phases[k]]);
        scale[k] = float(0.5 * exposureGain / std::max(1.0, frame.white - frame.black[phases[k]]));
    }
    parallelFor(0, height, [&](int y) {
        const uint16_t *a = &frame.pixels[std::size_t(2 * y + (phases[0] >> 1)) * frame.width + (phases[0] & 1)];
        const uint16_t *b = &frame.pixels[std::size_t(2 * y + (phases[1] >> 1)) * frame.width + (phases[1] & 1)];
        for (int x = 0; x < width; ++x)
            green[std::size_t(y) * width + x] = (float(a[2 * x]) - black[0]) * scale[0] + (float(b[2 * x]) - black[1]) * scale[1];
    });
    return green;
}

std::vector<float> grayImage(const BayerFrame &frame, double exposureGain)
{
    const int width = frame.width / 2, height = frame.height / 2;
    std::vector<float> gray(std::size_t(width) * height);
    float scale[4];
    for (int p = 0; p < 4; ++p) scale[p] = float(0.25 * exposureGain / std::max(1.0, frame.white - frame.black[p]));
    parallelFor(0, height, [&](int y) {
        const uint16_t *top = &frame.pixels[std::size_t(2 * y) * frame.width];
        const uint16_t *bottom = top + frame.width;
        for (int x = 0; x < width; ++x) {
            gray[std::size_t(y) * width + x] = (float(top[2 * x]) - float(frame.black[0])) * scale[0]
                    + (float(top[2 * x + 1]) - float(frame.black[1])) * scale[1]
                    + (float(bottom[2 * x]) - float(frame.black[2])) * scale[2]
                    + (float(bottom[2 * x + 1]) - float(frame.black[3])) * scale[3];
        }
    });
    return gray;
}

void applyRawReading(BurstScene *scene, double peak, double bright, double clipped, double ratio, bool night)
{
    if (!(ratio > 0) || ratio >= 1.42) return;
    if (ratio <= 0.7 && !(night && bright >= RawClipLevel && ratio >= StaleClippedRatio)) return;
    scene->rawPeak = scaledRawLevel(peak, ratio);
    if (bright >= 0) scene->rawBright = scaledRawLevel(bright, ratio);
    scene->rawClipped = clipped;
    scene->rawAboveMeteredEv = -std::log2(ratio);
}

// Dark faces in RAW bursts (planBurst): viewfinder brightness of the face
// from which it raises the exposure, and at which it does so in full; and how
// much of the headroom for highlights it may use up.
constexpr double FaceDarkFrom = 0.30;
constexpr double FaceDarkFull = 0.20;
constexpr double FaceHeadroomEv = 2.0;

BurstPlan planBurst(int64_t meteredExposureNs, int meteredIso, double clippedFraction,
                    int64_t minExposureNs, int64_t maxExposureNs, int minIso, int maxIso,
                    int maxFrames, bool equalExposure, bool night, const BurstScene &scene)
{
    BurstPlan plan;
    if (meteredExposureNs <= 0 || meteredIso <= 0 || maxFrames < 2 || minIso <= 0 || maxIso < minIso
            || minExposureNs <= 0 || maxExposureNs < minExposureNs)
        return plan;
    // More headroom the more of the metered frame is already clipped.
    // YUV frames (tone curve applied, 8 bit) take less: only when the
    // preview clips, and the tone mapping lifts the rest back.
    double under = equalExposure
            ? (clippedFraction < 0.002 ? 0.0 : clippedFraction < 0.02 ? 0.7
               : clippedFraction < 0.08 ? 1.2 : 1.7)
            : clippedFraction < 0.002 ? 0.5 : clippedFraction < 0.02 ? 1.0
            : clippedFraction < 0.08 ? 1.7 : 2.5;
    // The sensor's own headroom, where a RAW frame was measured just before
    // (BurstScene::rawPeak): the viewfinder's top bin fills with anything
    // bright (snow, paper, a white wall) long before the sensor clips, and
    // bursts came out 2 EV darker than needed. The brightest 0.1% goes to
    // RawPeakTarget of the range: less than the metered exposure where it
    // would clip, up to RawOverMeteredEv more where there is room. A frame
    // that clips at the metered exposure cannot say by how much: steps by
    // the clipped share, as before but of sensor pixels.
    const double clippedHeadroom = scene.rawClipped < 0.005 ? 0.7 : scene.rawClipped < 0.02 ? 1.0
            : scene.rawClipped < 0.08 ? 1.7 : 2.5;
    if (!equalExposure && night && scene.rawPeak >= 0 && scene.rawBright >= 0) {
        // Night mode: its 2 EV over the metered exposure only as far as the
        // brightest 1% keeps clear of the clip level (lamps, smaller, may
        // clip). With that much clipped already, the headroom a normal
        // photo takes by the clipped share (below), counted from the
        // exposure of the reading, and never more than metered: 0.2 EV
        // under metered blew out lamplit subjects that a normal photo
        // 1.7 EV under kept. Twice the frames, for longer, make up for it.
        under = scene.rawBright < RawClipLevel
                ? std::max(0.5, 2.0 + std::log2(std::max(scene.rawBright, 0.02) / NightBrightTarget))
                : 2.0 + std::max(0.0, clippedHeadroom - scene.rawAboveMeteredEv);
    } else if (!equalExposure && scene.rawPeak >= 0) {
        if (scene.rawPeak < RawClipLevel) {
            under = std::log2(std::max(scene.rawPeak, 0.02) / RawPeakTarget);
            // Night mode already collects 2 EV more than metered.
            under = std::max(night ? 0.5 : -RawOverMeteredEv, under);
        } else {
            under = clippedHeadroom;
        }
    }
    // A face in hard light: keep its highlights (a blown forehead cannot be
    // recovered, least of all from YUV frames, which are tone mapped).
    if (scene.faceLuma >= 0) {
        if (scene.faceClipped > 0.02) {
            under = std::max(under, equalExposure ? 1.2 : 1.7);
        } else if (scene.faceLuma > 0.8) {
            under = std::max(under, equalExposure ? 0.7 : 1.0);
        } else if (equalExposure) {
            // Tone-mapped YUV frames cannot lift a face captured dark (it
            // turns noisy and too red): the face sets the exposure, at
            // about 0.3 in the viewfinder, up to 2 EV above the meter for a
            // face lit from behind; the bright background may clip.
            under = std::min(under, std::max(-2.0, 2.2 * std::log2(std::max(0.03, scene.faceLuma) / 0.3)));
        } else {
            // RAW keeps the highlights in its headroom and only gives up
            // most of its usual underexposure for a dark face: at most
            // FaceHeadroomEv of it, so that night mode, which counts from 2
            // EV over the metered exposure, still holds back where a good
            // part of the frame is clipped. Gradually, as the viewfinder's
            // reading of a face moves by a few hundredths between frames:
            // from FaceDarkFrom down, in full at FaceDarkFull.
            const double share = std::max(0.0, std::min(1.0, (FaceDarkFrom - scene.faceLuma)
                                                             / (FaceDarkFrom - FaceDarkFull)));
            const double forFace = std::min(under, std::max(0.5, under - FaceHeadroomEv));
            under += share * (forFace - under);
        }
    }
    const double metered = double(meteredExposureNs) * meteredIso;
    const double wanted = metered * std::pow(2.0, (night ? 2.0 : 0.0) - under);
    // Short frames first: alignment fixes shake between frames, not blur
    // within one, and merging recovers the noise of the higher gain (8
    // frames: about 2.5x). 1/60 s while that stays at ISO 800 or below,
    // 1/30 s up to ISO 3200 (a real indoor burst at 1/15 s was visibly
    // shaken), and the 1/15 s handheld limit only in dim light. Night mode
    // asks the user to hold still and goes to 1/5 s before raising the gain.
    double limit = 1e9 / 60;
    if (wanted / limit > 800) limit = 1e9 / 30;
    if (wanted / limit > 3200) limit = 1e9 / 15;
    if (night) limit = 1e9 / 5;
    // Night mode measures the hand with the gyroscope when there is one:
    // in the dark the viewfinder's shift estimate also sees noise.
    const double motion = night && scene.gyroMotion >= 0 ? scene.gyroMotion : scene.motion;
    // Still for a second (tripod, table) with nothing moving in the frame:
    // the blur budget no longer applies, frames of up to 1 s.
    const bool tripod = night && scene.gyroMotion >= 0 && scene.stillSeconds >= TripodStillSeconds
            && scene.subjectMotion <= 0.05;
    double relaxed = 0;
    double unhurried = 0; // frame time without HandheldFrameSeconds
    if (tripod) {
        limit = 1e9 * TripodMaxFrameSeconds;
    } else if (motion >= 0) {
        // Blur budget in frame widths (1.5 px of a 4096 px frame), against
        // the measured motion; a floor so a quiet reading never trusts more
        // than about a tripod's steadiness.
        const double budget = (night ? 2.5 : 1.5) / 4096;
        const double speed = std::max(motion, night ? 0.0015 : 0.004);
        double seconds = budget / speed;
        // Moving subjects: short frames whatever the hand does.
        if (scene.subjectMotion > 0.05) seconds = std::min(seconds, night ? 1.0 / 15 : 1.0 / 60);
        const double held = std::max(night ? 1.0 / 15 : 1.0 / 250, std::min(night ? 1.0 / 3 : 1.0 / 15, seconds));
        limit = 1e9 * held;
        // Held by hand with gain to spare: shorter frames still
        // (HandheldFrameSeconds). Not for a phone resting on something, nor
        // for YUV frames, whose 8 bits stand less gain.
        if (!night && !equalExposure && scene.stillSeconds < TripodStillSeconds) {
            unhurried = std::min(limit, wanted / minIso);
            limit = std::min(limit, std::max(1e9 * HandheldFrameSeconds,
                                             wanted / std::min<double>(HandheldGainIso, maxIso)));
        }
        // Too dark for the highest ISO (below): the budget relaxes. Not
        // with subjects moving, which blur whatever the hand does.
        if (night && scene.subjectMotion <= 0.05)
            relaxed = 1e9 * std::max(held, std::min(1.0 / 3, NightDarkBudgetFactor * seconds));
    }
    double time = std::min(limit, wanted / minIso);
    // Past the highest ISO the frames would only come out dark and be
    // brightened digitally (a real ISO 19200 shot at 1/80 s was 2x under,
    // using an eighth of the sensor's range): the frame gets longer
    // instead, as far as the metered brightness needs, up to the handheld
    // limit (1/60 s with subjects moving). A little blur costs less than
    // that much noise. Night mode has its own, longer schedule.
    if (!night) {
        const double needed = metered * std::pow(2.0, -std::max(0.0, under));
        const double longest = 1e9 / (scene.subjectMotion > 0.05 ? 60 : 15);
        if (needed / time > maxIso) time = std::max(time, std::min(longest, needed / maxIso));
    }
    // Night mode: longer frames where the highest ISO is not enough
    // (NightDarkBudgetFactor).
    bool lengthened = false;
    if (night && relaxed > time && wanted / time > maxIso) {
        const double longer = std::min(double(maxExposureNs), std::min(relaxed, wanted / maxIso));
        lengthened = longer > time;
        time = std::max(time, longer);
    }
    time = std::max(double(minExposureNs), std::min(double(maxExposureNs), time));
    int iso = int(std::max<double>(minIso, std::min<double>(maxIso, std::round(wanted / time))));
    plan.exposureNs = int64_t(std::llround(time));
    plan.iso = iso;
    // The camera meters beyond its manual range and the plan falls short of
    // both what was wanted and what was metered: the frames at the metered
    // exposure, taken by the camera's own exposure control
    // (BurstScene::autoExposure).
    if (scene.autoExposure && (meteredIso > maxIso || meteredExposureNs > maxExposureNs)
            && double(plan.exposureNs) * iso < 0.8 * std::min(wanted, metered)) {
        plan.autoExposure = true;
        plan.exposureNs = meteredExposureNs;
        plan.iso = iso = meteredIso;
    }
    const double captured = double(plan.exposureNs) * iso;
    plan.targetGain = std::max(0.25, std::min(16.0, metered / captured));
    plan.underexposureEv = std::log2(metered / captured);
    // More frames the more headroom was left and the higher the gain: up to
    // 8, and for RAW at very high gain 12 (ISO 6400) or 16 (ISO 12800), as
    // night mode takes, where each frame adds little time and the noise is
    // what limits the photo. (YUV bursts gain little beyond 8.)
    int frames = std::min(8, 4 + int(std::lround(std::max(0.0, under))) + (iso >= 400 ? 2 : 0)
                             + (iso >= 1600 ? 2 : 0));
    if (!equalExposure) frames += (iso >= 6400 ? 4 : 0) + (iso >= 12800 ? 4 : 0);
    // Shortened by HandheldFrameSeconds: more of them, for the same light.
    if (unhurried > 1.01 * time)
        frames = std::max(frames, std::min(8, int(std::ceil(frames * unhurried / time - 0.01))));
    plan.frames = night ? maxFrames : std::max(2, std::min(maxFrames, frames));
    // Lengthened night frames: about NightHandheldSeconds of light in all.
    if (lengthened)
        plan.frames = std::max(std::min(NightMinLongFrames, maxFrames),
                               std::min(maxFrames, int(NightHandheldSeconds * 1e9 / double(plan.exposureNs))));
    if (tripod) {
        // Long frames, fewer: about TripodTotalSeconds of light in all.
        plan.tripod = true;
        plan.frames = std::max(std::min(4, maxFrames),
                               std::min(maxFrames, int(TripodTotalSeconds * 1e9 / double(plan.exposureNs))));
    }
    return plan;
}

// --- Super-resolution -----------------------------------------------------------------

namespace {

std::vector<float> gaussianBlur(const std::vector<float> &source, int width, int height, double sigma);

// Offset field of one frame in sensor pixels at plane position (u, v),
// bilinear between tile centres (tile tx is centred on plane x = 8 tx).
inline void tileOffsetAt(const Alignment &alignment, float u, float v, float *dx, float *dy)
{
    if (alignment.hasModel) {
        *dx = float(2.0 * (alignment.a[0] + alignment.a[1] * u + alignment.a[2] * v));
        *dy = float(2.0 * (alignment.b[0] + alignment.b[1] * u + alignment.b[2] * v));
        return;
    }
    const float gx = std::max(0.0f, std::min(float(alignment.tilesX - 1), u / MergeTileStride));
    const float gy = std::max(0.0f, std::min(float(alignment.tilesY - 1), v / MergeTileStride));
    const int x0 = std::min(alignment.tilesX - 2, int(gx)), y0 = std::min(alignment.tilesY - 2, int(gy));
    const float ax = gx - x0, ay = gy - y0;
    auto value = [&](int tx, int ty, bool horizontal) {
        const TileOffset &o = alignment.at(tx, ty);
        return horizontal ? o.dx + o.fx : o.dy + o.fy;
    };
    for (int axis = 0; axis < 2; ++axis) {
        const bool horizontal = axis == 0;
        const float a = value(x0, y0, horizontal), b = value(x0 + 1, y0, horizontal);
        const float c = value(x0, y0 + 1, horizontal), d = value(x0 + 1, y0 + 1, horizontal);
        const float plane = (a + (b - a) * ax) * (1 - ay) + (c + (d - c) * ax) * ay;
        (horizontal ? *dx : *dy) = 2.0f * plane; // plane pixels are two sensor pixels
    }
}

std::vector<float> boxMean3(const std::vector<float> &source, int width, int height)
{
    std::vector<float> out(source.size());
    parallelFor(0, height, [&](int y) {
        if (y > 0 && y < height - 1 && width > 2) {
            const float *a = &source[std::size_t(y - 1) * width], *b = a + width, *c = b + width;
            float *row = &out[std::size_t(y) * width];
            for (int x = 1; x < width - 1; ++x)
                row[x] = (a[x - 1] + a[x] + a[x + 1] + b[x - 1] + b[x] + b[x + 1] + c[x - 1] + c[x] + c[x + 1]) / 9;
        }
        const bool done = y > 0 && y < height - 1 && width > 2;
        for (int x = 0; x < width; x += done ? width - 1 : 1) {
            float sum = 0;
            for (int j = -1; j <= 1; ++j)
                for (int i = -1; i <= 1; ++i)
                    sum += source[std::size_t(clampIndex(y + j, height)) * width + clampIndex(x + i, width)];
            out[std::size_t(y) * width + x] = sum / 9;
        }
    });
    return out;
}

} // namespace

std::vector<std::vector<float>> alignedGreenMeans(const std::vector<const BayerFrame *> &frames,
                                                  const std::vector<double> &exposureGains,
                                                  const std::vector<Alignment> &alignments)
{
    std::vector<std::vector<float>> means(frames.size());
    const int planeWidth = frames[0]->width / 2, planeHeight = frames[0]->height / 2;
    for (std::size_t z = 1; z < frames.size(); ++z) {
        const Alignment &alignment = alignments[z - 1];
        const std::vector<float> green = greenImage(*frames[z], exposureGains[z]);
        std::vector<float> aligned(green.size());
        parallelFor(0, planeHeight, [&](int y) {
            for (int x = 0; x < planeWidth; ++x) {
                float dx, dy;
                tileOffsetAt(alignment, float(x), float(y), &dx, &dy);
                const int sx = clampIndex(x + int(std::lround(dx / 2)), planeWidth);
                const int sy = clampIndex(y + int(std::lround(dy / 2)), planeHeight);
                aligned[std::size_t(y) * planeWidth + x] = green[std::size_t(sy) * planeWidth + sx];
            }
        });
        means[z] = boxMean3(aligned, planeWidth, planeHeight);
    }
    return means;
}

namespace {

// Green at every sensor pixel of merged planes, interpolated as demosaic()
// does.
std::vector<float> demosaicGreen(const Planes &planes, int cfa)
{
    const int width = planes.width * 2, height = planes.height * 2;
    std::vector<float> green(std::size_t(width) * height);
    parallelFor(0, height, [&](int y) {
        // Rows y - 2 .. y + 2 of the mosaic.
        const float *rows[5][2];
        for (int j = 0; j < 5; ++j) {
            const int yy = reflect(y + j - 2, height);
            for (int k = 0; k < 2; ++k)
                rows[j][k] = &planes.phase[(yy & 1) * 2 + k][std::size_t(yy / 2) * planes.width];
        }
        auto v = [&](int x, int j) {
            const int xx = reflect(x, width);
            return rows[j + 2][xx & 1][xx >> 1];
        };
        float *out = &green[std::size_t(y) * width];
        for (int x = 0; x < width; ++x) {
            const float c = v(x, 0);
            if (phaseChannel(cfa, (y & 1) * 2 + (x & 1)) == 1) {
                out[x] = c;
                continue;
            }
            const float n = v(x, -1), s = v(x, 1), w = v(x - 1, 0), e = v(x + 1, 0);
            const float value = (4 * c + 2 * (n + s + w + e) - (v(x, -2) + v(x, 2) + v(x - 2, 0) + v(x + 2, 0))) / 8;
            out[x] = std::max(std::min(std::min(n, s), std::min(w, e)),
                              std::min(std::max(std::max(n, s), std::max(w, e)), value));
        }
    });
    return green;
}

// Catmull-Rom weights for a position t in [0, 1] between the middle two.
inline void cubicWeights(float t, float w[4])
{
    const float t2 = t * t, t3 = t2 * t;
    w[0] = 0.5f * (-t3 + 2 * t2 - t);
    w[1] = 0.5f * (3 * t3 - 5 * t2 + 2);
    w[2] = 0.5f * (-3 * t3 + 4 * t2 + t);
    w[3] = 0.5f * (t3 - t2);
}

inline float cubicAt(const std::vector<float> &image, int width, int height, float x, float y)
{
    const int x0 = int(std::floor(x)), y0 = int(std::floor(y));
    // On a pixel (the reference's own samples): its value.
    if (x == x0 && y == y0) return image[std::size_t(clampIndex(y0, height)) * width + clampIndex(x0, width)];
    float wx[4], wy[4];
    cubicWeights(x - x0, wx);
    cubicWeights(y - y0, wy);
    float sum = 0;
    if (x0 >= 1 && y0 >= 1 && x0 + 2 < width && y0 + 2 < height) {
        const float *row = &image[std::size_t(y0 - 1) * width + x0 - 1];
        for (int j = 0; j < 4; ++j, row += width)
            sum += wy[j] * (wx[0] * row[0] + wx[1] * row[1] + wx[2] * row[2] + wx[3] * row[3]);
        return sum;
    }
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            sum += wy[j] * wx[i] * image[std::size_t(clampIndex(y0 - 1 + j, height)) * width + clampIndex(x0 - 1 + i, width)];
    return sum;
}

} // namespace

std::vector<float> superResolveGreen(const std::vector<const BayerFrame *> &frames,
                                     const std::vector<double> &exposureGains,
                                     const std::vector<Alignment> &alignments, const Planes &guide,
                                     const NoiseModel &noise, const ZoomRegion *region,
                                     std::vector<float> *coverage, std::vector<std::vector<float>> *alignedMeans)
{
    const BayerFrame &reference = *frames.front();
    const int width = reference.width, height = reference.height;
    const int planeWidth = width / 2, planeHeight = height / 2;
    const int frameCount = int(frames.size());
    int greenPhases[2], count = 0;
    for (int p = 0; p < 4 && count < 2; ++p)
        if (phaseChannel(reference.cfa, p) == 1) greenPhases[count++] = p;

    // Robustness per alternate frame on the plane grid: local green of the
    // aligned frame against the guide, tolerant of noise and of texture
    // (residual misalignment), then a 3x3 minimum to stay conservative.
    std::vector<float> guideGreen(std::size_t(planeWidth) * planeHeight);
    for (std::size_t i = 0; i < guideGreen.size(); ++i)
        guideGreen[i] = 0.5f * (guide.phase[greenPhases[0]][i] + guide.phase[greenPhases[1]][i]);
    const std::vector<float> guideMean = boxMean3(guideGreen, planeWidth, planeHeight);
    std::vector<float> guideVariance(guideGreen.size());
    {
        std::vector<float> squared(guideGreen.size());
        for (std::size_t i = 0; i < squared.size(); ++i) squared[i] = guideGreen[i] * guideGreen[i];
        squared = boxMean3(squared, planeWidth, planeHeight);
        for (std::size_t i = 0; i < squared.size(); ++i)
            guideVariance[i] = std::max(0.0f, squared[i] - guideMean[i] * guideMean[i]);
    }
    std::vector<std::vector<float>> means;
    if (!alignedMeans) means = alignedGreenMeans(frames, exposureGains, alignments);
    std::vector<std::vector<float>> &frameMeans = alignedMeans ? *alignedMeans : means;
    std::vector<std::vector<float>> robustness(frameCount);
    for (int z = 1; z < frameCount; ++z) {
        std::vector<float> alignedMean;
        alignedMean.swap(frameMeans[z]);
        std::vector<float> weight(alignedMean.size());
        parallelFor(0, planeHeight, [&](int y) {
            for (int x = 0; x < planeWidth; ++x) {
                const std::size_t i = std::size_t(y) * planeWidth + x;
                // Two green samples averaged over 3x3, in both images.
                const double noiseVariance = noise.variance(greenPhases[0], guideMean[i]) / 9.0;
                const double tolerance = noiseVariance + 0.1 * guideVariance[i];
                const double d = alignedMean[i] - guideMean[i];
                weight[i] = float(std::exp(-d * d / (2 * 6.25 * tolerance + 1e-12)));
            }
        });
        robustness[z].resize(weight.size());
        parallelFor(0, planeHeight, [&](int y) {
            const bool inside = y > 0 && y < planeHeight - 1 && planeWidth > 2;
            if (inside) {
                const float *a = &weight[std::size_t(y - 1) * planeWidth], *b = a + planeWidth, *c = b + planeWidth;
                float *out = &robustness[z][std::size_t(y) * planeWidth];
                const auto least = [](float p, float q) { return q < p ? q : p; };
                for (int x = 1; x < planeWidth - 1; ++x) {
                    const float left = least(least(a[x - 1], b[x - 1]), c[x - 1]);
                    const float middle = least(least(a[x], b[x]), c[x]);
                    const float right = least(least(a[x + 1], b[x + 1]), c[x + 1]);
                    out[x] = least(1.0f, least(least(left, middle), right));
                }
            }
            for (int x = 0; x < planeWidth; x += inside ? planeWidth - 1 : 1) {
                float minimum = 1.0f;
                for (int j = -1; j <= 1; ++j)
                    for (int i = -1; i <= 1; ++i)
                        minimum = std::min(minimum, weight[std::size_t(clampIndex(y + j, planeHeight)) * planeWidth
                                                           + clampIndex(x + i, planeWidth)]);
                robustness[z][std::size_t(y) * planeWidth + x] = minimum;
            }
        });
    }

    // Narrow Gaussian splat (sigma 0.3 sensor pixels; wider kernels blur
    // away the detail being recovered) over the nearest output pixels.
    // Output pixel centres map to sensor positions (o + 0.5) / scale - 0.5 + origin.
    ZoomRegion window;
    window.width = width;
    window.height = height;
    if (region && region->active()) window = *region;
    const float scale = float(window.scale);
    const int outWidth = window.outputWidth(), outHeight = window.outputHeight();
    const float sigma = 0.3f;
    float kernel[65];
    for (int i = 0; i <= 64; ++i) {
        const float t = 1.5f * i / 64;
        kernel[i] = std::exp(-t * t / (2 * sigma * sigma));
    }
    // t in sensor pixels.
    auto gauss = [&](float t) { t = std::abs(t); return t >= 1.5f ? 0.0f : kernel[int(t * (64 / 1.5f) + 0.5f)]; };
    auto toOutput = [&](float sensor, int origin) { return (sensor - origin + 0.5f) * scale - 0.5f; };
    auto toSensor = [&](float output, int origin) { return (output + 0.5f) / scale - 0.5f + origin; };

    // What is spread is how far each sample is from the merge at the very
    // place it was taken, not its value: a sample a fraction of a pixel off
    // an output pixel is different there on any edge, and with the uneven
    // places of green that made upright and level edges dotted.
    const std::vector<float> smooth = demosaicGreen(guide, reference.cfa);
    std::vector<float> numerator(std::size_t(outWidth) * outHeight, 0.0f), denominator(numerator.size(), 0.0f);
    const int cellsX = (outWidth + 1) / 2, cellsY = (outHeight + 1) / 2;
    if (coverage) coverage->assign(std::size_t(cellsX) * cellsY, 0.0f);
    // Clipped reference samples per cell: they are skipped, so the cell's
    // estimate leans on its darker neighbours and would dull bright detail
    // (white text, lamps). The swap fades out around them.
    std::vector<float> clipped(coverage ? coverage->size() : 0, 0.0f);
    const int band = 32; // even: a band owns whole rows of coverage cells
    parallelFor(0, (outHeight + band - 1) / band, [&](int bandIndex) {
        const int y0 = bandIndex * band, y1 = std::min(outHeight, y0 + band);
        // Sensor rows of this band (before motion).
        const float sensorTop = toSensor(y0 - scale, window.y), sensorBottom = toSensor(y1 + scale, window.y);
        for (int z = 0; z < frameCount; ++z) {
            const BayerFrame &frame = *frames[z];
            const double gain = z < int(exposureGains.size()) ? exposureGains[z] : 1.0;
            float black[2], scaleValue[2];
            uint16_t clipLevel[2];
            for (int k = 0; k < 2; ++k) {
                const int p = greenPhases[k];
                black[k] = float(frame.black[p]);
                scaleValue[k] = float(gain / std::max(1.0, frame.white - frame.black[p]));
                clipLevel[k] = uint16_t(std::min(65535.0, frame.black[p] + 0.97 * (frame.white - frame.black[p])));
            }
            // Source rows and columns that can land in this band.
            float minDy = 0, maxDy = 0, minDx = 0, maxDx = 0;
            if (z > 0) {
                const Alignment &alignment = alignments[z - 1];
                const int t0 = std::max(0, int(sensorTop / 2) / MergeTileStride - 1);
                const int t1 = std::min(alignment.tilesY - 1, int(sensorBottom / 2) / MergeTileStride + 2);
                minDy = minDx = 1e9f;
                maxDy = maxDx = -1e9f;
                for (int ty = t0; ty <= t1; ++ty)
                    for (int tx = 0; tx < alignment.tilesX; ++tx) {
                        float ox, oy;
                        tileOffsetAt(alignment, float(tx * MergeTileStride), float(ty * MergeTileStride), &ox, &oy);
                        minDy = std::min(minDy, oy);
                        maxDy = std::max(maxDy, oy);
                        minDx = std::min(minDx, ox);
                        maxDx = std::max(maxDx, ox);
                    }
            }
            const int s0 = std::max(0, int(std::floor(sensorTop + minDy)) - 2);
            const int s1 = std::min(height - 1, int(std::ceil(sensorBottom + maxDy)) + 2);
            const int c0 = std::max(0, int(std::floor(window.x - 2 + minDx)));
            const int c1 = std::min(width - 1, int(std::ceil(window.x + window.width + 2 + maxDx)));
            for (int ys = s0; ys <= s1; ++ys) {
                const uint16_t *row = &frame.pixels[std::size_t(ys) * width];
                for (int k = 0; k < 2; ++k) {
                    const int p = greenPhases[k];
                    if ((ys & 1) != (p >> 1)) continue;
                    for (int xs = (c0 & ~1) + (p & 1); xs <= c1; xs += 2) {
                        const uint16_t raw = row[xs];
                        if (raw >= clipLevel[k]) {
                            if (coverage && z == 0) {
                                const float cx = toOutput(float(xs), window.x), cy = toOutput(float(ys), window.y);
                                if (cy >= y0 && cy < y1 && cx >= 0 && cx < outWidth)
                                    clipped[std::size_t(int(cy) / 2) * cellsX + int(cx) / 2] += 1.0f;
                            }
                            continue;
                        }
                        float dx = 0, dy = 0, r = 1.0f;
                        if (z > 0) {
                            tileOffsetAt(alignments[z - 1], xs * 0.5f, ys * 0.5f, &dx, &dy);
                        }
                        const float mx = xs - dx, my = ys - dy; // reference sensor position
                        const float ox = toOutput(mx, window.x), oy = toOutput(my, window.y);
                        if (oy < y0 - 1.5f * scale || oy >= y1 + 1.5f * scale
                                || ox < -1.5f * scale || ox >= outWidth + 1.5f * scale) continue;
                        if (z > 0) {
                            const int rx = clampIndex(int(mx * 0.5f), planeWidth), ry = clampIndex(int(my * 0.5f), planeHeight);
                            r = robustness[z][std::size_t(ry) * planeWidth + rx];
                            if (r < 1e-3f) continue;
                        }
                        if (coverage && z > 0 && oy >= y0 && oy < y1 && ox >= 0 && ox < outWidth)
                            (*coverage)[std::size_t(int(oy) / 2) * cellsX + int(ox) / 2] += r;
                        const float value = (float(raw) - black[k]) * scaleValue[k]
                                - cubicAt(smooth, width, height, mx, my);
                        // sigma 0.3: beyond one sensor pixel the weight is
                        // negligible, so the nearest pixels carry it all.
                        const int px0 = int(std::ceil(ox - scale)), py0 = std::max(y0, int(std::ceil(oy - scale)));
                        const int px1 = int(std::floor(ox + scale)), py1 = std::min(y1 - 1, int(std::floor(oy + scale)));
                        // Weights across, once for all rows (few enough
                        // columns except at extreme zoom).
                        const int first = std::max(0, px0), last = std::min(outWidth - 1, px1);
                        float across[32];
                        const bool ready = last - first < 32;
                        if (ready)
                            for (int px = first; px <= last; ++px) across[px - first] = gauss((px - ox) / scale);
                        for (int py = py0; py <= py1; ++py) {
                            const float wy = gauss((py - oy) / scale) * r;
                            if (wy <= 0) continue;
                            float *num = &numerator[std::size_t(py) * outWidth], *den = &denominator[std::size_t(py) * outWidth];
                            for (int px = first; px <= last; ++px) {
                                const float w = wy * (ready ? across[px - first] : gauss((px - ox) / scale));
                                num[px] += w * value;
                                den[px] += w;
                            }
                        }
                    }
                }
            }
        }
    });
    parallelFor(0, outHeight, [&](int y) {
        const float sy = toSensor(float(y), window.y);
        for (int x = 0; x < outWidth; ++x) {
            const std::size_t i = std::size_t(y) * outWidth + x;
            numerator[i] = denominator[i] > 1e-4f
                    ? cubicAt(smooth, width, height, toSensor(float(x), window.x), sy) + numerator[i] / denominator[i]
                    : std::numeric_limits<float>::quiet_NaN();
        }
    });
    if (coverage) {
        // In frames: each one lands 0.5 green samples per sensor pixel, and
        // a cell spans (2 / scale)^2 sensor pixels. Smoothed so the swap
        // fades instead of switching per cell.
        *coverage = gaussianBlur(*coverage, cellsX, cellsY, 1.5);
        clipped = gaussianBlur(clipped, cellsX, cellsY, 2.0);
        const float perFrame = 0.5f * (2 / scale) * (2 / scale);
        for (std::size_t i = 0; i < coverage->size(); ++i) {
            const float clippedShare = clipped[i] / perFrame;
            (*coverage)[i] = (*coverage)[i] / perFrame * std::max(0.0f, 1.0f - 4.0f * clippedShare);
        }
    }
    return numerator;
}

// --- Lens shading -------------------------------------------------------------------

bool ShadingGrid::valid() const
{
    if (rows < 2 || cols < 2) return false;
    for (const std::vector<float> &p : phase)
        if (int(p.size()) != rows * cols) return false;
    return true;
}

float ShadingGrid::gain(int p, double x, double y) const
{
    const double gx = std::max(0.0, std::min(1.0, x)) * (cols - 1);
    const double gy = std::max(0.0, std::min(1.0, y)) * (rows - 1);
    const int x0 = std::min(cols - 2, int(gx)), y0 = std::min(rows - 2, int(gy));
    const float fx = float(gx - x0), fy = float(gy - y0);
    const std::vector<float> &g = phase[p];
    const float a = g[y0 * cols + x0], b = g[y0 * cols + x0 + 1];
    const float c = g[(y0 + 1) * cols + x0], d = g[(y0 + 1) * cols + x0 + 1];
    return (a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy;
}

bool SharpnessGrid::valid() const
{
    if (rows < 2 || cols < 2 || int(extra.size()) != rows * cols) return false;
    for (float v : extra)
        if (!(v >= 0.0f && v <= 1.0f)) return false;
    return true;
}

float SharpnessGrid::at(double x, double y) const
{
    const double gx = std::max(0.0, std::min(1.0, x)) * (cols - 1);
    const double gy = std::max(0.0, std::min(1.0, y)) * (rows - 1);
    const int x0 = std::min(cols - 2, int(gx)), y0 = std::min(rows - 2, int(gy));
    const float fx = float(gx - x0), fy = float(gy - y0);
    const float *a = &extra[std::size_t(y0) * cols + x0], *b = a + cols;
    return (a[0] + (a[1] - a[0]) * fx) * (1 - fy) + (b[0] + (b[1] - b[0]) * fx) * fy;
}

// --- Demosaic -------------------------------------------------------------------------

std::vector<float> demosaic(const std::vector<float> &mosaic, int width, int height, int cfa)
{
    // Malvar, He and Cutler 2004: bilinear interpolation corrected by the
    // same-position Laplacian of the known channel. The correction is kept
    // within the range of the samples interpolated from: at hard edges,
    // above all clipped ones (a bright sky behind branches), it otherwise
    // overshoots into alternating dark and coloured dots along the edge.
    auto within = [](float value, float a, float b, float c, float d) {
        return std::max(std::min(std::min(a, b), std::min(c, d)), std::min(std::max(std::max(a, b), std::max(c, d)), value));
    };
    std::vector<float> rgb(std::size_t(width) * height * 3);
    parallelFor(0, height, [&](int y) {
        const bool border = y < 2 || y >= height - 2;
        auto v = [&](int xx, int yy) -> float {
            if (border || xx < 0 || xx >= width)
                return mosaic[std::size_t(reflect(yy, height)) * width + reflect(xx, width)];
            return mosaic[std::size_t(yy) * width + xx];
        };
        float *out = &rgb[std::size_t(y) * width * 3];
        for (int x = 0; x < width; ++x) {
            const int phase = (y & 1) * 2 + (x & 1);
            const int channel = phaseChannel(cfa, phase);
            const float c = v(x, y);
            const float n = v(x, y - 1), s = v(x, y + 1), w = v(x - 1, y), e = v(x + 1, y);
            const float nn = v(x, y - 2), ss = v(x, y + 2), ww = v(x - 2, y), ee = v(x + 2, y);
            const float nw = v(x - 1, y - 1), ne = v(x + 1, y - 1), sw = v(x - 1, y + 1), se = v(x + 1, y + 1);
            float r, g, b;
            if (channel == 1) {
                g = c;
                // Green with red/blue horizontal neighbours or vertical ones.
                const float horizontal = within((5 * c + 4 * (w + e) - (nw + ne + sw + se) - (ww + ee) + 0.5f * (nn + ss)) / 8,
                                                w, e, w, e);
                const float vertical = within((5 * c + 4 * (n + s) - (nw + ne + sw + se) - (nn + ss) + 0.5f * (ww + ee)) / 8,
                                              n, s, n, s);
                const int rowNeighbour = phaseChannel(cfa, (y & 1) * 2 + ((x + 1) & 1));
                if (rowNeighbour == 0) {
                    r = horizontal;
                    b = vertical;
                } else {
                    b = horizontal;
                    r = vertical;
                }
            } else {
                g = within((4 * c + 2 * (n + s + w + e) - (nn + ss + ww + ee)) / 8, n, s, w, e);
                const float diagonal = within((6 * c + 2 * (nw + ne + sw + se) - 1.5f * (nn + ss + ww + ee)) / 8,
                                              nw, ne, sw, se);
                if (channel == 0) {
                    r = c;
                    b = diagonal;
                } else {
                    b = c;
                    r = diagonal;
                }
            }
            // Signed: clamping noise at zero here would bias the noisiest
            // channel upwards and tint the shadows.
            out[x * 3] = r;
            out[x * 3 + 1] = g;
            out[x * 3 + 2] = b;
        }
    });
    return rgb;
}

// --- Tone mapping ------------------------------------------------------------------------

namespace {

struct Exposure {
    float s, l, w; // gamma-encoded short/long exposure, weight of short
};

// Where the long exposure approaches white it is blended toward the short
// one before fusion (the weights still come from the real long exposure, and
// the short one has all the weight there, so flat areas come out the same):
// otherwise its clipped white reaches the coarse pyramid levels around a dark
// object and lightens a wide halo of sky around it (a tree against fog or an
// overcast sky, the gaps between bare branches).
const float LongRolloffKnee = 0.9f;

inline float blendedLong(float s, float l)
{
    if (l <= LongRolloffKnee || s >= l) return l;
    float t = std::min(1.0f, (l - LongRolloffKnee) / (1.0f - LongRolloffKnee));
    t = t * t * (3 - 2 * t);
    return l + t * (s - l);
}

// Mertens weights; they depend only on the gamma-encoded exposures, so they
// are tabulated.
struct FusionWeights {
    static const int Steps = 4096;
    std::vector<float> wellExposed, takeover, longWeight;
    FusionWeights() : wellExposed(Steps + 1), takeover(Steps + 1), longWeight(Steps + 1)
    {
        for (int i = 0; i <= Steps; ++i) {
            const float e = float(i) / Steps, d = e - 0.5f;
            wellExposed[i] = std::exp(-d * d * 12.5f);
            // The short exposure only takes over where the long one approaches
            // white, so shadows and mid tones keep the metered brightness.
            takeover[i] = 0.15f + 0.85f * std::min(1.0f, std::max(0.0f, (e - 0.5f) / 0.45f));
            // A clipped long exposure carries no information.
            longWeight[i] = wellExposed[i] * std::min(1.0f, std::max(0.0f, (1.0f - e) * 25.0f));
        }
    }
    Exposure operator()(float s, float l) const
    {
        Exposure e;
        e.s = s;
        e.l = l;
        const int is = int(e.s * Steps + 0.5f), il = int(e.l * Steps + 0.5f);
        const float ws = wellExposed[is] * takeover[il] + 1e-4f;
        const float wl = longWeight[il] + 1e-4f;
        e.w = ws / (ws + wl);
        return e;
    }
};

// Mertens exposure fusion of two exposures of the same image, both derived
// from `luma` by exposure(value). The full-resolution level is evaluated on
// the fly to save memory.
template <typename ExposureOf>
std::vector<float> fuse(const std::vector<float> &luma, int width, int height, const ExposureOf &exposure)
{
    auto lumaAt = [&](int x, int y) { return luma[std::size_t(y) * width + x]; };

    int levels = 1;
    while ((width >> levels) >= 16 && (height >> levels) >= 16 && levels < 10) ++levels;
    if (levels < 2) {
        std::vector<float> fused(luma.size());
        for (std::size_t i = 0; i < luma.size(); ++i) {
            const Exposure e = exposure(luma[i]);
            fused[i] = e.l + e.w * (e.s - e.l);
        }
        return fused;
    }

    // Gaussian pyramids from level 1 for the short, long and weight images.
    std::vector<Image> gS(levels), gL(levels), gW(levels);
    {
        // Separable first REDUCE of all three images: each pixel's exposure
        // is evaluated once per row instead of 25 times per image.
        static const float taps[5] = {1.0f / 16, 4.0f / 16, 6.0f / 16, 4.0f / 16, 1.0f / 16};
        const int outWidth = (width + 1) / 2, outHeight = (height + 1) / 2;
        std::vector<float> rowS(std::size_t(outWidth) * height), rowL(rowS.size()), rowW(rowS.size());
        parallelFor(0, height, [&](int y) {
            std::vector<Exposure> line(width);
            for (int x = 0; x < width; ++x) line[x] = exposure(lumaAt(x, y));
            for (int ox = 0; ox < outWidth; ++ox) {
                float vs = 0, vl = 0, vw = 0;
                for (int i = 0; i < 5; ++i) {
                    const Exposure &e = line[clampIndex(2 * ox + i - 2, width)];
                    vs += taps[i] * e.s;
                    vl += taps[i] * e.l;
                    vw += taps[i] * e.w;
                }
                const std::size_t o = std::size_t(y) * outWidth + ox;
                rowS[o] = vs;
                rowL[o] = vl;
                rowW[o] = vw;
            }
        });
        gS[1] = Image(outWidth, outHeight);
        gL[1] = Image(outWidth, outHeight);
        gW[1] = Image(outWidth, outHeight);
        parallelFor(0, outHeight, [&](int oy) {
            for (int ox = 0; ox < outWidth; ++ox) {
                float vs = 0, vl = 0, vw = 0;
                for (int j = 0; j < 5; ++j) {
                    const std::size_t o = std::size_t(clampIndex(2 * oy + j - 2, height)) * outWidth + ox;
                    vs += taps[j] * rowS[o];
                    vl += taps[j] * rowL[o];
                    vw += taps[j] * rowW[o];
                }
                const std::size_t i = std::size_t(oy) * outWidth + ox;
                gS[1].data[i] = vs;
                gL[1].data[i] = vl;
                gW[1].data[i] = vw;
            }
        });
    }
    for (int l = 2; l < levels; ++l) {
        gS[l] = reduce(gS[l - 1].width, gS[l - 1].height, [&](int x, int y) { return gS[l - 1].data[std::size_t(y) * gS[l - 1].width + x]; });
        gL[l] = reduce(gL[l - 1].width, gL[l - 1].height, [&](int x, int y) { return gL[l - 1].data[std::size_t(y) * gL[l - 1].width + x]; });
        gW[l] = reduce(gW[l - 1].width, gW[l - 1].height, [&](int x, int y) { return gW[l - 1].data[std::size_t(y) * gW[l - 1].width + x]; });
    }
    // Blend Laplacian levels with the weight pyramid and collapse, coarse to fine.
    Image result = gL[levels - 1];
    {
        const Image &s = gS[levels - 1], &w = gW[levels - 1];
        for (std::size_t i = 0; i < result.data.size(); ++i)
            result.data[i] += w.data[i] * (s.data[i] - result.data[i]);
    }
    for (int l = levels - 2; l >= 1; --l) {
        Image next(gS[l].width, gS[l].height);
        const Image &s = gS[l], &lo = gL[l], &w = gW[l];
        const Image &s1 = gS[l + 1], &l1 = gL[l + 1];
        parallelFor(0, next.height, [&](int y) {
            for (int x = 0; x < next.width; ++x) {
                const std::size_t i = std::size_t(y) * next.width + x;
                const float detailS = s.data[i] - expandAt(s1, x, y);
                const float detailL = lo.data[i] - expandAt(l1, x, y);
                next.data[i] = expandAt(result, x, y) + detailL + w.data[i] * (detailS - detailL);
            }
        });
        result = std::move(next);
        gS[l + 1] = Image();
        gL[l + 1] = Image();
        gW[l + 1] = Image();
    }
    std::vector<float> fused(std::size_t(width) * height);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            const Exposure e = exposure(luma[i]);
            const float detailS = e.s - expandAt(gS[1], x, y);
            const float detailL = e.l - expandAt(gL[1], x, y);
            fused[i] = std::max(0.0f, std::min(1.0f, expandAt(result, x, y) + detailL + e.w * (detailS - detailL)));
        }
    });
    return fused;
}

} // namespace

std::vector<float> fuseExposures(const std::vector<float> &luma, int width, int height,
                                 double shortGain, double longGain)
{
    // Two synthetic exposures of the same linear luma: the short one keeps
    // highlights, the long one lifts shadows.
    const Curve &c = curve();
    const float gs = float(shortGain), gl = float(longGain);
    const FusionWeights weights;
    return fuse(luma, width, height, [&](float y) {
        Exposure e = weights(c.toGamma(y * gs), c.toGamma(y * gl));
        e.l = blendedLong(e.s, e.l);
        return e;
    });
}

std::vector<float> fuseCameraExposures(const std::vector<float> &luma, int width, int height,
                                       const std::vector<float> &longCurve)
{
    // The captured (gamma-encoded) luma is the short exposure; the long one
    // is what the camera itself makes of it at the metered exposure.
    const FusionWeights weights;
    const int last = int(longCurve.size()) - 1;
    return fuse(luma, width, height, [&](float y) {
        const float clamped = std::max(0.0f, std::min(1.0f, y));
        const float position = clamped * last;
        const int index = std::min(last - 1, int(position));
        const float fraction = position - index;
        const float l = longCurve[index] + (longCurve[index + 1] - longCurve[index]) * fraction;
        return weights(clamped, std::max(0.0f, std::min(1.0f, l)));
    });
}

namespace {

// Separable Gaussian blur of a single-channel image.
std::vector<float> gaussianBlur(const std::vector<float> &source, int width, int height, double sigma)
{
    const int radius = std::max(1, int(std::ceil(sigma * 2.5)));
    std::vector<float> kernel(2 * radius + 1);
    double sum = 0;
    for (int i = -radius; i <= radius; ++i) sum += kernel[i + radius] = float(std::exp(-0.5 * i * i / (sigma * sigma)));
    for (float &k : kernel) k = float(k / sum);
    std::vector<float> temp(source.size()), out(source.size());
    parallelFor(0, height, [&](int y) {
        const float *row = &source[std::size_t(y) * width];
        float *dst = &temp[std::size_t(y) * width];
        const auto edge = [&](int from, int to) {
            for (int x = from; x < to; ++x) {
                float v = 0;
                for (int i = -radius; i <= radius; ++i) v += kernel[i + radius] * row[reflect(x + i, width)];
                dst[x] = v;
            }
        };
        if (width <= 2 * radius) {
            edge(0, width);
            return;
        }
        edge(0, radius);
        // Inside, tap by tap over short stretches: the same sums, many
        // pixels at once.
        for (int from = radius; from < width - radius; from += 256) {
            const int to = std::min(width - radius, from + 256);
            for (int x = from; x < to; ++x) dst[x] = 0;
            for (int i = -radius; i <= radius; ++i) {
                const float k = kernel[i + radius];
                const float *in = row + i;
                for (int x = from; x < to; ++x) dst[x] += k * in[x];
            }
        }
        edge(width - radius, width);
    });
    parallelFor(0, height, [&](int y) {
        float *dst = &out[std::size_t(y) * width];
        for (int x = 0; x < width; ++x) dst[x] = 0;
        for (int i = -radius; i <= radius; ++i) {
            const float k = kernel[i + radius];
            const float *row = &temp[std::size_t(reflect(y + i, height)) * width];
            for (int x = 0; x < width; ++x) dst[x] += k * row[x];
        }
    });
    return out;
}

// Edge-preserving chroma smoothing: a separable cross bilateral whose range
// kernel is scaled to the chroma noise measured at each brightness, so colour
// edges well above the noise (red against green, often equal in luma) survive.
void chromaBilateral(std::vector<float> *cr, std::vector<float> *cb, const std::vector<float> &guide,
                     int width, int height, double sigma)
{
    const int bins = 20;
    auto binOf = [](float y) {
        const float t = (std::log2(std::max(y, 1e-5f)) + 16.0f) / 17.0f; // 2^-16 .. 2^1
        return std::max(0, std::min(bins - 1, int(t * bins)));
    };
    std::vector<std::vector<float>> residuals(bins);
    for (int y = 1; y < height - 1; y += 2) {
        for (int x = 1; x < width - 1; x += 2) {
            const std::size_t i = std::size_t(y) * width + x;
            const float rr = (*cr)[i] - 0.25f * ((*cr)[i - 1] + (*cr)[i + 1] + (*cr)[i - width] + (*cr)[i + width]);
            const float rb = (*cb)[i] - 0.25f * ((*cb)[i - 1] + (*cb)[i + 1] + (*cb)[i - width] + (*cb)[i + width]);
            residuals[binOf(guide[i])].push_back(std::sqrt(0.5f * (rr * rr + rb * rb)));
        }
    }
    // Median absolute residual -> noise sigma (robust against sparse edges).
    std::vector<float> noise(bins, -1.0f);
    for (int b = 0; b < bins; ++b) {
        std::vector<float> &values = residuals[b];
        if (values.size() < 32) continue;
        std::nth_element(values.begin(), values.begin() + values.size() / 2, values.end());
        noise[b] = values[values.size() / 2] * 1.4826f / std::sqrt(1.25f) * 1.2f;
    }
    float last = -1.0f;
    for (int b = 0; b < bins; ++b) if (noise[b] >= 0) { last = noise[b]; break; }
    for (int b = 0; b < bins; ++b) {
        if (noise[b] < 0) noise[b] = last;
        // A large fully clipped area (window, sky) has exactly zero chroma
        // residual; a zero sigma would make every weight 0 * inf = NaN.
        noise[b] = std::max(noise[b], 1e-6f);
        last = noise[b];
    }
    // exp(-t) table for t in [0, 8].
    float table[257];
    for (int i = 0; i <= 256; ++i) table[i] = float(std::exp(-i / 32.0));
    const int radius = std::max(1, int(std::ceil(sigma * 2.5)));
    std::vector<float> spatial(2 * radius + 1);
    for (int i = -radius; i <= radius; ++i) spatial[i + radius] = float(std::exp(-0.5 * i * i / (sigma * sigma)));
    // Range sigma 2.5x the local noise: noise-level differences merge, edges do not.
    std::vector<float> range(std::size_t(width) * height);
    for (std::size_t i = 0; i < range.size(); ++i) {
        const float s = 2.5f * noise[binOf(guide[i])];
        range[i] = 1.0f / (2.0f * s * s);
    }
    std::vector<float> outR(cr->size()), outB(cb->size());
    for (int pass = 0; pass < 2; ++pass) {
        const std::vector<float> &inR = *cr, &inB = *cb;
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                const float r0 = inR[i], b0 = inB[i], k = range[i];
                float sumW = 0, sumR = 0, sumB = 0;
                for (int t = -radius; t <= radius; ++t) {
                    const std::size_t j = pass == 0 ? std::size_t(y) * width + reflect(x + t, width)
                                                    : std::size_t(reflect(y + t, height)) * width + x;
                    const float dr = inR[j] - r0, db = inB[j] - b0;
                    const float e = (dr * dr + db * db) * k * 32.0f;
                    const float w = spatial[t + radius] * (e < 256.0f ? table[int(e)] : 0.0f);
                    sumW += w;
                    sumR += w * inR[j];
                    sumB += w * inB[j];
                }
                outR[i] = sumW > 0 ? sumR / sumW : r0;
                outB[i] = sumW > 0 ? sumB / sumW : b0;
            }
        });
        cr->swap(outR);
        cb->swap(outB);
    }
}

// Rebuilds sensor-clipped channels of partly clipped 2x2 quads from the
// channels that survived, using the colour of the same surface nearby (skin
// next to a blown forehead, a lamplit wall next to its blown part). The
// sensor is linear up to the clip level, so close to a blown part there are
// two good measurements, kept on coarse grids that are filled by diffusion
// where they have no data:
//  - red against blue, from bright unclipped quads and above all from those
//    where only green clipped;
//  - green against the mean of (white balanced) red and blue, from unclipped
//    quads just below the clip level. Taking it for 1 tints warm walls
//    magenta.
class HighlightRatios
{
public:
    // gains: white balance per phase.
    HighlightRatios(const Planes &planes, int cfa, const double gains[4])
        : m_planes(planes), m_threshold(planes.clip * 0.97f)
    {
        for (int p = 0; p < 4; ++p) {
            m_channel[p] = phaseChannel(cfa, p);
            m_balance[m_channel[p]] = float(gains[p]);
        }
        m_cols = std::max(1, (planes.width + Cell - 1) / Cell);
        m_rows = std::max(1, (planes.height + Cell - 1) / Cell);
        const std::size_t cells = std::size_t(m_cols) * m_rows;
        // Weighted red and blue (balanced), their weight; green's ratio, its weight.
        std::vector<double> sums(cells * 5, 0.0);
        std::vector<int> clippedQuads(cells, 0), fullQuads(cells, 0);
        bool anyClipped = false;
        for (int y = 0; y < planes.height; ++y) {
            for (int x = 0; x < planes.width; ++x) {
                float rgb[3];
                bool clipped[3];
                int clippedCount;
                quad(x, y, rgb, &clippedCount, clipped);
                anyClipped = anyClipped || clippedCount > 0;
                const std::size_t cellIndex = std::size_t(y / Cell) * m_cols + x / Cell;
                if (clippedCount) ++clippedQuads[cellIndex];
                if (clippedCount == 3) ++fullQuads[cellIndex];
                const float peak = std::max(rgb[0], std::max(rgb[1], rgb[2]));
                if (clippedCount > 1 || (clippedCount == 1 && !clipped[1]) || peak < planes.clip * 0.5f) continue;
                const double red = rgb[0] * m_balance[0], blue = rgb[2] * m_balance[2];
                if (!(red > 0) || !(blue > 0)) continue;
                double *cell = &sums[cellIndex * 5];
                // The nearer to the clip level, the likelier the same surface
                // as the blown part, and not a door in the lit wall.
                const double t = std::min(1.0, (peak / planes.clip - 0.5) / 0.47);
                const double weight = clippedCount ? 16.0 : 0.05 + t * t * t;
                const double level = weight * 2 / (red + blue);
                cell[0] += level * red;
                cell[1] += level * blue;
                cell[2] += weight;
                if (!clippedCount) {
                    cell[3] += weight * std::max(0.85, std::min(1.15, 2 * rgb[1] * m_balance[1] / (red + blue)));
                    cell[4] += weight;
                }
            }
        }
        m_active = anyClipped;
        if (!m_active) return;
        std::vector<float> redBlue(cells * 2, 0.0f);
        m_green.assign(cells, 1.0f);
        std::vector<bool> known(cells, false), greenKnown(cells, false);
        bool anyKnown = false;
        for (std::size_t i = 0; i < cells; ++i) {
            if (sums[i * 5 + 2] >= 1) {
                for (int c = 0; c < 2; ++c) redBlue[i * 2 + c] = float(sums[i * 5 + c] / sums[i * 5 + 2]);
                known[i] = anyKnown = true;
            }
            if (sums[i * 5 + 4] >= 1) {
                m_green[i] = float(sums[i * 5 + 3] / sums[i * 5 + 4]);
                greenKnown[i] = true;
            }
        }
        if (!anyKnown) {
            m_active = false;
            return;
        }
        const std::vector<int> distance = diffuse(&redBlue, 2, known);
        const std::vector<int> greenDistance = diffuse(&m_green, 1, greenKnown);
        // Where good measurements are around, their smooth mean instead,
        // each by its weight: next to a blown wall the few quads of a door
        // frame say nothing, and the colour may not change in patches.
        // First from far around, then from close by where that is well
        // measured: a small object (yellow, in front of a grey wall) keeps
        // its own colour.
        for (const Reach &reach : {Reach{3.0, 0.0f, 20.0f}, Reach{0.6, 200.0f, 600.0f}}) {
            std::vector<float> smooth[5];
            for (int k = 0; k < 5; ++k) {
                smooth[k].resize(cells);
                for (std::size_t i = 0; i < cells; ++i) smooth[k][i] = float(sums[i * 5 + k]);
                smooth[k] = gaussianBlur(smooth[k], m_cols, m_rows, reach.sigma);
            }
            auto share = [&](float weight) {
                return std::max(0.0f, std::min(1.0f, (weight - reach.none) / (reach.full - reach.none)));
            };
            for (std::size_t i = 0; i < cells; ++i) {
                const float t = share(smooth[2][i]), g = share(smooth[4][i]);
                if (t > 0)
                    for (int c = 0; c < 2; ++c)
                        redBlue[i * 2 + c] += t * (smooth[c][i] / smooth[2][i] - redBlue[i * 2 + c]);
                if (g > 0) m_green[i] += g * (smooth[3][i] / smooth[4][i] - m_green[i]);
            }
        }
        m_means.assign(cells * 3, 0.0f);
        // Trust per cell: near real colour samples, and not where most of
        // the highlight is saturated in every channel (a blown sky or lamp
        // has no colour to recover; mixing rebuilt and white quads there
        // only produces speckle). With only blue left the light is warm, a
        // lamp's, which colours all it falls on alike: samples from further
        // away still fit.
        m_greenTrust.assign(cells, 0.0f);
        m_trust.assign(cells, 0.0f);
        m_warmTrust.assign(cells, 0.0f);
        for (std::size_t i = 0; i < cells; ++i) {
            // Green's ratio fades to 1 (red and blue's mean) with distance.
            // Not all of it: a light green ring around a lamp is seen
            // sooner than a trace of magenta.
            const float greenNear = greenKnown[i] ? 1.0f
                    : std::max(0.0f, std::min(1.0f, (24.0f - greenDistance[i]) / 12.0f));
            m_green[i] = 1.0f + (m_green[i] - 1.0f) * 0.7f * greenNear;
            m_greenTrust[i] = greenNear;
            const float red = redBlue[i * 2], blue = redBlue[i * 2 + 1];
            m_means[i * 3] = red / m_balance[0];
            m_means[i * 3 + 1] = m_green[i] * 0.5f * (red + blue) / m_balance[1];
            m_means[i * 3 + 2] = blue / m_balance[2];
            const float full = clippedQuads[i] ? float(fullQuads[i]) / clippedQuads[i] : 0.0f;
            const float colour = std::max(0.0f, std::min(1.0f, (0.3f - full) / 0.2f));
            m_trust[i] = colour * std::max(0.0f, std::min(1.0f, (4.0f - distance[i]) / 3.0f));
            m_warmTrust[i] = colour * std::max(0.0f, std::min(1.0f, (16.0f - distance[i]) / 8.0f));
        }
    }

    // What green is of the mean of white balanced red and blue around here.
    float greenRatio(int x, int y) const { return m_active ? sample(m_green, 1, x, y, 0) : 1.0f; }

    // How well that is known (0..1).
    float greenTrust(int x, int y) const { return m_active ? sample(m_greenTrust, 1, x, y, 0) : 0.0f; }

    // For a quad with sensor-clipped channels, writes rebuilt phase values
    // to `rebuilt` and returns how much to trust them (0 when nothing is
    // clipped, everything is clipped, or no real colour sample is near).
    float reconstruct(int x, int y, const float *values, float *rebuilt, bool *anyClipped, bool *onlyGreen) const
    {
        // Defined on every path: callers blend with trust 0 too.
        for (int p = 0; p < 4; ++p) rebuilt[p] = values[p];
        float rgb[3];
        int clippedCount;
        bool clipped[3];
        quad(x, y, rgb, &clippedCount, clipped);
        *anyClipped = clippedCount > 0;
        *onlyGreen = clippedCount == 1 && clipped[1];
        // Only with a single surviving channel: two survivors already fix the
        // colour well (the brightness lift handles it), and borrowing the
        // colour of a differently tinted neighbour (blue sky around a white
        // cloud) would only tint it.
        if (!m_active || clippedCount != 2) return 0.0f;
        const float trust = sample(clipped[0] && clipped[1] ? m_warmTrust : m_trust, 1, x, y, 0);
        if (trust <= 0) return 0.0f;
        // Least noisy surviving channel: green, then the brighter of red/blue.
        const int reference = !clipped[1] ? 1 : (!clipped[0] && (clipped[2] || rgb[0] >= rgb[2]) ? 0 : 2);
        float mean[3];
        meansAt(x, y, mean);
        if (!(mean[reference] > 0)) return 0.0f;
        float channel[3];
        float consistency = 1.0f;
        for (int c = 0; c < 3; ++c) {
            if (!clipped[c]) {
                channel[c] = rgb[c];
                continue;
            }
            const float estimate = rgb[reference] * mean[c] / mean[reference];
            // A clipped channel is truly at least what was recorded; an
            // estimate below that means the nearby colour does not fit here.
            consistency = std::min(consistency, std::max(0.0f, std::min(1.0f, (estimate / rgb[c] - 0.8f) / 0.15f)));
            channel[c] = std::max(rgb[c], estimate);
        }
        if (reference == 2) {
            // Only blue left, and less of it than the colour around explains:
            // something more strongly coloured (yellow, on a grey wall). What
            // was recorded is then the least colour it has, not an unknown
            // one. Green follows from red and blue.
            consistency = 1.0f;
            channel[1] = std::max(channel[1], greenRatio(x, y) * 0.5f
                    * (channel[0] * m_balance[0] + channel[2] * m_balance[2]) / m_balance[1]);
        }
        for (int p = 0; p < 4; ++p) {
            const int c = m_channel[p];
            rebuilt[p] = clipped[c] ? std::max(values[p], channel[c]) : values[p];
        }
        return trust * consistency;
    }

private:
    static const int Cell = 32;
    // A smooth mean: how far it reaches (cells), and the weight per cell (of
    // 1024 quads) up to which it is not used and from which it is used alone.
    struct Reach { double sigma; float none, full; };

    // Fills cells without data from their neighbours; returns how far each
    // is from a known one.
    std::vector<int> diffuse(std::vector<float> *grid, int stride, const std::vector<bool> &known) const
    {
        std::vector<int> distance(known.size(), m_cols + m_rows);
        for (std::size_t i = 0; i < known.size(); ++i) if (known[i]) distance[i] = 0;
        std::vector<bool> filled = known;
        for (int iteration = 0; iteration < m_cols + m_rows; ++iteration) {
            bool changed = false;
            std::vector<bool> next = filled;
            for (int r = 0; r < m_rows; ++r) {
                for (int c = 0; c < m_cols; ++c) {
                    const std::size_t i = std::size_t(r) * m_cols + c;
                    if (filled[i]) continue;
                    float sum[2] = {0, 0};
                    int count = 0;
                    for (int rr = std::max(0, r - 1); rr <= std::min(m_rows - 1, r + 1); ++rr)
                        for (int cc = std::max(0, c - 1); cc <= std::min(m_cols - 1, c + 1); ++cc) {
                            const std::size_t j = std::size_t(rr) * m_cols + cc;
                            if (!filled[j]) continue;
                            for (int k = 0; k < stride; ++k) sum[k] += (*grid)[j * stride + k];
                            ++count;
                        }
                    if (!count) continue;
                    for (int k = 0; k < stride; ++k) (*grid)[i * stride + k] = sum[k] / count;
                    distance[i] = iteration + 1;
                    next[i] = changed = true;
                }
            }
            filled.swap(next);
            if (!changed) break;
        }
        return distance;
    }

    void quad(int x, int y, float *rgb, int *clippedCount, bool *clippedOut) const
    {
        const std::size_t i = std::size_t(y) * m_planes.width + x;
        float sum[3] = {0, 0, 0};
        int count[3] = {0, 0, 0};
        bool clipped[3] = {false, false, false};
        for (int p = 0; p < 4; ++p) {
            const float v = m_planes.phase[p][i];
            const int c = m_channel[p];
            sum[c] += v;
            ++count[c];
            clipped[c] = clipped[c] || v >= m_threshold;
        }
        *clippedCount = 0;
        for (int c = 0; c < 3; ++c) {
            rgb[c] = count[c] ? sum[c] / count[c] : 0.0f;
            *clippedCount += clipped[c];
            if (clippedOut) clippedOut[c] = clipped[c];
        }
    }

    // Bilinear sample of a per-cell grid at quad (x, y).
    float sample(const std::vector<float> &grid, int stride, int x, int y, int offset) const
    {
        const float gx = std::max(0.0f, (x + 0.5f) / Cell - 0.5f), gy = std::max(0.0f, (y + 0.5f) / Cell - 0.5f);
        const int x0 = std::min(m_cols - 1, int(gx)), y0 = std::min(m_rows - 1, int(gy));
        const int x1 = std::min(m_cols - 1, x0 + 1), y1 = std::min(m_rows - 1, y0 + 1);
        const float fx = std::min(1.0f, gx - x0), fy = std::min(1.0f, gy - y0);
        const float a = grid[(std::size_t(y0) * m_cols + x0) * stride + offset];
        const float b = grid[(std::size_t(y0) * m_cols + x1) * stride + offset];
        const float d = grid[(std::size_t(y1) * m_cols + x0) * stride + offset];
        const float e = grid[(std::size_t(y1) * m_cols + x1) * stride + offset];
        return (a + (b - a) * fx) * (1 - fy) + (d + (e - d) * fx) * fy;
    }

    void meansAt(int x, int y, float *mean) const
    {
        for (int c = 0; c < 3; ++c) mean[c] = sample(m_means, 3, x, y, c);
    }

    const Planes &m_planes;
    float m_threshold;
    int m_channel[4];
    float m_balance[3] = {1, 1, 1};
    int m_cols = 1, m_rows = 1;
    bool m_active = false;
    std::vector<float> m_means;
    std::vector<float> m_green, m_greenTrust, m_trust, m_warmTrust;
};

double percentile(std::vector<float> values, double fraction)
{
    if (values.empty()) return 0;
    const std::size_t k = std::min(values.size() - 1, std::size_t(fraction * values.size()));
    std::nth_element(values.begin(), values.begin() + k, values.end());
    return values[k];
}

} // namespace

namespace {

// Crop of interleaved camera RGB upscaled to the zoom's output size:
// bilinear colour, with the brightness refined by the RAISR filters in a
// square-root domain (where they were trained, close to display gamma).
std::vector<float> upscaleCrop(const std::vector<float> &rgb, int width, const ZoomRegion &zoom,
                               const Raisr::Filters *filters)
{
    const int outWidth = zoom.outputWidth(), outHeight = zoom.outputHeight();
    Raisr::Image channel[3], tone;
    for (Raisr::Image *image : {&channel[0], &channel[1], &channel[2], &tone}) {
        image->width = zoom.width;
        image->height = zoom.height;
        image->data.resize(std::size_t(zoom.width) * zoom.height);
    }
    parallelFor(0, zoom.height, [&](int y) {
        for (int x = 0; x < zoom.width; ++x) {
            const float *p = &rgb[(std::size_t(zoom.y + y) * width + zoom.x + x) * 3];
            const std::size_t i = std::size_t(y) * zoom.width + x;
            for (int k = 0; k < 3; ++k) channel[k].data[i] = p[k];
            const float luma = 0.25f * (p[0] + 2 * p[1] + p[2]);
            tone.data[i] = std::copysign(std::sqrt(std::abs(luma)), luma);
        }
    });
    Raisr::Image up[3];
    for (int k = 0; k < 3; ++k) up[k] = Raisr::resize(channel[k], outWidth, outHeight);
    std::vector<float> out(std::size_t(outWidth) * outHeight * 3);
    const bool learned = filters && filters->valid();
    Raisr::Image coarse, sharp;
    if (learned) {
        coarse = Raisr::resize(tone, outWidth, outHeight);
        sharp = Raisr::upscale(tone, outWidth, outHeight, *filters);
    }
    // Below 2x the filters (trained for 2x) would oversharpen.
    const float strength = float(std::max(0.0, std::min(1.0, zoom.scale - 1.0)));
    parallelFor(0, outHeight, [&](int y) {
        for (int x = 0; x < outWidth; ++x) {
            const std::size_t i = std::size_t(y) * outWidth + x;
            float delta = 0;
            if (learned) {
                const float s = sharp.data[i], c = coarse.data[i];
                delta = strength * (s * std::abs(s) - c * std::abs(c));
            }
            for (int k = 0; k < 3; ++k) out[i * 3 + k] = up[k].data[i] + delta;
        }
    });
    return out;
}

}

// Black and white points of an output, from its display luma (0..1):
// the darkest 0.2% go down to blackTarget when the image has no real blacks
// (shadows only, fading out by mid-grey); the brightest 0.5% are stretched
// towards 0.9 when they stop short, in the upper tones only.
struct ToneEnds {
    float blackPoint = 0, whiteScale = 1, whiteReference = 1, low = 0, high = 0;
    float blackTarget = 0.02f;

    float operator()(float v) const
    {
        if (blackPoint > 0) {
            if (v < blackPoint) {
                v *= blackTarget / blackPoint;
            } else if (v < 0.5f) {
                const float w = (0.5f - v) / (0.5f - blackPoint);
                v -= (blackPoint - blackTarget) * w * w;
            }
        }
        if (whiteScale > 1) {
            float t = std::max(0.0f, std::min(1.0f, (v - 0.4f) / std::max(0.05f, whiteReference - 0.4f)));
            t = t * t * (3 - 2 * t);
            v += (v * whiteScale - v) * t;
            if (v > 0.94f) v = 0.94f + 0.06f * (1 - std::exp(-(v - 0.94f) / 0.06f));
        }
        return v;
    }
};

static ToneEnds measureToneEnds(std::vector<float> &sample, bool black, bool white)
{
    ToneEnds ends;
    if (sample.empty()) return ends;
    ends.low = float(percentile(sample, 0.002));
    ends.high = float(percentile(sample, 0.995));
    // A hazy scene (fog, a wet window) has no real blacks to restore: from
    // 0.35 the move gets smaller, none from 0.47. (It used to stop at once
    // at 0.25, so two shots of one foggy scene could come out differently;
    // and bright, even scenes now render brighter, a snowy apron through a
    // wet window at 0.31 where it was 0.21.)
    if (black && ends.low > 0.03f && ends.low < 0.47f) {
        ends.blackPoint = ends.low;
        const float keep = std::max(0.0f, std::min(1.0f, (ends.low - 0.35f) / 0.12f));
        ends.blackTarget = 0.02f + (ends.low - 0.02f) * keep;
    }
    if (white && ends.high > 0.45f && ends.high < 0.86f) {
        ends.whiteScale = std::min(1.12f, 0.9f / ends.high);
        ends.whiteReference = ends.high;
    }
    return ends;
}

// Rows (landscape) or columns (portrait) of an image inside the centred
// share `kept` of its short side, as a [first, last) range.
static void keptRange(int width, int height, double kept, int *first, int *last)
{
    const int shortSide = width >= height ? height : width;
    *first = int(shortSide * (1 - std::max(0.1, std::min(1.0, kept))) / 2);
    *last = shortSide - *first;
}

// A face's surroundings for skin-aware processing: centre and half size of
// its box, in output pixels.
struct FaceZone {
    float cx, cy, halfWidth, halfHeight;
};

// How much pixel (x, y) with display colour rgb (gamma) is skin on or near a
// face, 0..1: within 1.3x the face's half size, fading out by 1.8x, and red
// to orange (R > G >= B, HSV hue up to about 50 degrees). `elsewhere` is the
// weight of the same hues away from any face: not every face is detected.
static float skinWeight(const std::vector<FaceZone> &zones, int x, int y, const float rgb[3],
                        float elsewhere = 0.0f)
{
    float zone = 0;
    for (const FaceZone &z : zones) {
        const float d = std::max(std::abs(x - z.cx) / z.halfWidth, std::abs(y - z.cy) / z.halfHeight);
        zone = std::max(zone, std::min(1.0f, std::max(0.0f, (1.8f - d) / 0.5f)));
    }
    if (elsewhere > zone) {
        // Fades in with the colour: near-greys have no reliable hue.
        const float t = std::min(1.0f, std::max(0.0f, (rgb[0] - rgb[2] - 0.02f) / 0.06f));
        zone = std::max(zone, elsewhere * t);
    }
    if (zone <= 0 || rgb[0] <= rgb[1] || rgb[1] < rgb[2] || rgb[0] - rgb[2] < 0.02f) return 0.0f;
    // HSV hue 0..60 degrees as 0..1.
    const float hue = (rgb[1] - rgb[2]) / (rgb[0] - rgb[2]);
    auto step = [](float a, float b, float v) {
        const float t = std::min(1.0f, std::max(0.0f, (v - a) / (b - a)));
        return t * t * (3 - 2 * t);
    };
    return zone * step(0.0f, 0.12f, hue) * (1.0f - step(0.6f, 0.85f, hue));
}

// Share of the saturation boost a display colour (gamma) gets by its own
// strength (largest minus smallest channel): 1.6 for near-greys, 1 for
// medium colours, 0.4 for strong ones, which look overdone first.
static float boostShare(const float rgb[3])
{
    const float strength = std::max(rgb[0], std::max(rgb[1], rgb[2])) - std::min(rgb[0], std::min(rgb[1], rgb[2]));
    const float t = std::min(1.0f, std::max(0.0f, strength / 0.6f));
    return 1.6f - 1.2f * t * t * (3 - 2 * t);
}

// Strong bright colours (softHeadroom): where the limit sets in on the
// linear colour, and on the display colour after contrast and saturation.
constexpr float HeadroomKnee = 0.8f;
constexpr float BoostKnee = 0.9f;

// Brightening for detail (clarity, sharpening) that leaves the strongest
// channel some room: added in full, it would clip and shift the hue.
static float withinHeadroom(const float rgb[3], float delta)
{
    return delta <= 0 ? delta
                      : std::min(delta, 0.75f * std::max(0.0f, 1.0f - std::max(rgb[0], std::max(rgb[1], rgb[2]))));
}

// Clarity: local contrast at a medium scale (5 px) in the mid-tones of the
// display luma `y`, never in deep shadows or highlights; apply(i, delta)
// receives the change for pixel i (y itself is updated). Noise-aware: most
// of an image is flat, so the median deviation from the 5 px blur measures
// the noise at that scale; only what exceeds 1.5x that is boosted (flat
// walls otherwise got a third grainier). `scale`, if given, multiplies the
// amount per pixel.
template <typename Apply>
static void applyClarity(std::vector<float> &y, int width, int height, float amount, Apply apply,
                         const std::vector<float> *scale = nullptr)
{
    const std::vector<float> wide = gaussianBlur(y, width, height, 5.0);
    std::vector<float> deviation;
    deviation.reserve(y.size() / 7 + 1);
    for (std::size_t i = 0; i < y.size(); i += 7)
        if (y[i] > 0.1f && y[i] < 0.9f) deviation.push_back(std::abs(y[i] - wide[i]));
    const float floor = deviation.empty() ? 0.0f : 1.5f * 1.4826f * float(percentile(deviation, 0.5));
    parallelFor(0, height, [&](int row) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(row) * width + x;
            const float f = y[i];
            float lowSide = std::max(0.0f, std::min(1.0f, (f - 0.04f) / 0.12f));
            float highSide = std::max(0.0f, std::min(1.0f, (0.95f - f) / 0.15f));
            lowSide = lowSide * lowSide * (3 - 2 * lowSide);
            highSide = highSide * highSide * (3 - 2 * highSide);
            const float d = f - wide[i];
            const float excess = std::max(0.0f, std::abs(d) - floor);
            const float gain = scale ? amount * (*scale)[i] : amount;
            const float delta = std::max(-0.06f, std::min(0.06f, gain * lowSide * highSide * (d < 0 ? -excess : excess)));
            y[i] = f + delta;
            apply(i, delta);
        }
    });
}

// Mean linear level of the central part of the largest face (a face box also
// holds hair and background) in an image whose pixel (x, y) shows sensor
// position origin + (x, y) * step; -1 without a face of at least 0.3% of the
// image. `bright`, if given, receives its 90th percentile: the lit side of a
// face in hard light.
static double largestFaceLevel(const std::vector<float> &luma, int width, int height, const FaceRects &faces,
                               double originX, double originY, double step, int sensorWidth, int sensorHeight,
                               double *bright = nullptr)
{
    double level = -1, bestArea = 0;
    std::vector<float> values;
    for (const std::array<float, 4> &face : faces) {
        auto toX = [&](float v) { return std::max(0, std::min(width, int((v * sensorWidth - originX) / step))); };
        auto toY = [&](float v) { return std::max(0, std::min(height, int((v * sensorHeight - originY) / step))); };
        int x0 = toX(face[0]), x1 = toX(face[2]), y0 = toY(face[1]), y1 = toY(face[3]);
        const double area = double(x1 - x0) * (y1 - y0);
        if (area < 0.003 * width * height || area <= bestArea) continue;
        const int insetX = (x1 - x0) / 5, insetY = (y1 - y0) / 5;
        x0 += insetX; x1 -= insetX; y0 += insetY; y1 -= insetY;
        const int stride = std::max(1, int(std::sqrt(area / 4000)));
        double sum = 0;
        values.clear();
        for (int y = y0; y < y1; y += stride)
            for (int x = x0; x < x1; x += stride) {
                values.push_back(std::max(0.0f, luma[std::size_t(y) * width + x]));
                sum += values.back();
            }
        if (values.empty()) continue;
        level = sum / values.size();
        bestArea = area;
        if (bright) {
            auto at = values.begin() + std::ptrdiff_t(values.size() * 9 / 10);
            std::nth_element(values.begin(), at, values.end());
            *bright = *at;
        }
    }
    return level;
}

// Where a face should land after tone mapping (linear): from a darker skin
// in shade to a lighter one in good light (sRGB about 100 to 187).
static const double FaceLow = 0.13, FaceHigh = 0.5;
// The lit side of a face (its 90th percentile) stays below this, so skin in
// sun keeps its colour after contrast and saturation instead of clipping to
// pale pink (a face half in sun, half in shade averages within range).
static const double FaceBright = 0.6;

// fuseExposures() for one flat area of linear level y (gamma-encoded result),
// with the same weights; the pyramid only matters at edges.
static double fusedLevel(double y, double shortGain, double longGain)
{
    const Curve &c = curve();
    const double s = c.toGamma(float(std::min(1.0, y * shortGain)));
    const double l = c.toGamma(float(std::min(1.0, y * longGain)));
    auto wellExposed = [](double e) { return std::exp(-(e - 0.5) * (e - 0.5) * 12.5); };
    const double takeover = 0.15 + 0.85 * std::min(1.0, std::max(0.0, (l - 0.5) / 0.45));
    const double ws = wellExposed(s) * takeover + 1e-4;
    const double wl = wellExposed(l) * std::min(1.0, std::max(0.0, (1.0 - l) * 25.0)) + 1e-4;
    const double blended = blendedLong(float(s), float(l));
    return blended + ws / (ws + wl) * (s - blended);
}

// Short and long gains closest to the given ones (in exposure stops; moving
// the short one, which sets the highlights, counts double) that put a face
// of linear level `face` within FaceLow..FaceHigh after fusion.
static void fitFace(double face, double *shortGain, double *longGain, double maxLong)
{
    const Curve &c = curve();
    const double low = c.toGamma(float(FaceLow)), high = c.toGamma(float(FaceHigh));
    const double s0 = *shortGain, l0 = *longGain;
    double best = 1e9;
    for (int i = 0; i <= 12; ++i) {
        const double s = s0 * std::pow(2.0, -0.25 * i); // up to 3 stops darker
        for (int j = 0; j <= 32; ++j) {
            const double l = std::max(s, std::min(maxLong, s * std::pow(2.0, 0.125 * j)));
            const double f = fusedLevel(face, s, l);
            const double miss = f < low ? low - f : f > high ? f - high : 0.0;
            const double cost = 100 * miss + std::abs(std::log2(l / l0)) + 2 * std::abs(std::log2(s / s0));
            if (cost < best) {
                best = cost;
                *shortGain = s;
                *longGain = l;
            }
        }
    }
}

// fitFace() models a flat area, but the fusion pyramid blends its weights
// over a wide neighbourhood: a small face in a dark scene (a portrait in a
// forest) follows the long exposure much more than modelled and its lit side
// clips. Checked on a fusion of the luma at 1/8 scale (the same coarse
// levels, a few ms each): the long gain, then both, come down in quarter
// stops until the face's lit side is below FaceBright, the short one by at
// most 2 stops (a face the sensor clipped cannot be recovered).
static void protectLitFace(const std::vector<float> &luma, int width, int height, const FaceRects &faces,
                           double originX, double originY, double step, int sensorWidth, int sensorHeight,
                           double *shortGain, double *longGain)
{
    const int f = 8, w = width / f, h = height / f;
    if (w < 32 || h < 32) return;
    std::vector<float> small(std::size_t(w) * h);
    parallelFor(0, h, [&](int y) {
        for (int x = 0; x < w; ++x) {
            double sum = 0;
            for (int yy = 0; yy < f; ++yy) {
                const float *row = &luma[std::size_t(y * f + yy) * width + x * f];
                for (int xx = 0; xx < f; ++xx) sum += row[xx];
            }
            small[std::size_t(y) * w + x] = float(sum / (f * f));
        }
    });
    const double cap = curve().toGamma(float(FaceBright));
    const double s0 = *shortGain, l0 = *longGain;
    for (int i = 0;; ++i) {
        // Long down to the short one first (the shadow lift), then both.
        const double l = std::max(s0, l0 * std::pow(2.0, -0.25 * i));
        const double s = std::min(s0, l0 * std::pow(2.0, -0.25 * i));
        if (s < 0.25 * s0 * 0.999) return;
        const std::vector<float> fused = fuseExposures(small, w, h, s, l);
        double bright = -1;
        largestFaceLevel(fused, w, h, faces, originX + 0.5 * (f - 1) * step, originY + 0.5 * (f - 1) * step,
                         step * f, sensorWidth, sensorHeight, &bright);
        if (bright < 0) return;
        *shortGain = s;
        *longGain = l;
        if (bright <= cap) return;
    }
}

// Super-resolved detail is swapped in only where it exceeds this many times
// the measured difference noise (see the detail swap in finish()).
static const float DetailCoring = 2.0f;

// Cool cast (FinishOptions::coolCast): gains for red and blue that pull a
// bluish scene part of the way to neutral. At dusk and in deep shade the
// light is bluer than the camera's white balance goes, and snow, concrete
// and paper all come out blue. Colours are compared as log(R/G), log(B/G)
// over the brighter half of the frame (weighted by brightness: light
// surfaces show the light's colour best). Nothing is changed when
//  - part of the scene is already neutral (the white balance is right and
//    the blue things are blue: sky over a road, a window in a lit room),
//  - the scene's colours do not share one cast (a colourful scene), or
//  - the cast is not a cool one (warm light is usually wanted as it is).
struct CastEstimate {
    double red = 1, blue = 1;
    double neutralShare = 0, clusterShare = 0, cool = 0;
};
template <typename Clipped>
static CastEstimate coolCastGains(const std::vector<float> &rgb, const std::vector<float> &luma, int width,
                                  int height, Clipped clipped, double strength)
{
    CastEstimate estimate;
    std::vector<float> lumas;
    lumas.reserve(std::size_t(width / 4 + 1) * (height / 4 + 1));
    for (int y = 0; y < height; y += 4)
        for (int x = (y / 4) % 4; x < width; x += 4) lumas.push_back(luma[std::size_t(y) * width + x]);
    if (lumas.size() < 256) return estimate;
    const float floor = float(percentile(lumas, 0.5)), cap = float(percentile(lumas, 0.95));
    std::vector<float>().swap(lumas);
    if (!(floor > 0) || !(cap > floor)) return estimate;
    struct Sample { float a, b, w; };
    std::vector<Sample> samples;
    double total = 0, neutral = 0, sumA = 0, sumB = 0, sumW = 0;
    for (int y = 0; y < height; y += 4) {
        for (int x = (y / 4) % 4; x < width; x += 4) {
            const std::size_t i = std::size_t(y) * width + x;
            const float l = luma[i];
            if (l < floor || clipped(x, y)) continue;
            const float w = std::min(l, cap);
            total += w;
            const float r = rgb[i * 3], g = rgb[i * 3 + 1], b = rgb[i * 3 + 2];
            if (!(r > 0) || !(g > 0) || !(b > 0)) continue;
            const float a = std::log(r / g), c = std::log(b / g);
            if (std::abs(a) > 0.9f || std::abs(c) > 0.9f) continue; // a strong colour of its own
            if (a * a + c * c < 0.12f * 0.12f) neutral += w;
            samples.push_back({a, c, w});
            sumA += double(w) * a;
            sumB += double(w) * c;
            sumW += w;
        }
    }
    if (!(total > 0) || !(sumW > 0)) return estimate;
    estimate.neutralShare = neutral / total;
    // The cast: the mean of what lies around the mean (two rounds, so a
    // second group of colours pulls it less).
    double centreA = sumA / sumW, centreB = sumB / sumW, near = 0;
    for (int round = 0; round < 2; ++round) {
        double a = 0, b = 0, w = 0;
        for (const Sample &sample : samples) {
            const double da = sample.a - centreA, db = sample.b - centreB;
            if (da * da + db * db > 0.25 * 0.25) continue;
            a += double(sample.w) * sample.a;
            b += double(sample.w) * sample.b;
            w += sample.w;
        }
        if (!(w > 0)) return estimate;
        centreA = a / w;
        centreB = b / w;
        near = w;
    }
    estimate.clusterShare = near / total;
    // Half the log blue/red ratio: positive = bluish.
    estimate.cool = 0.5 * (centreB - centreA);
    const double deadband = 0.06;
    if (estimate.neutralShare >= 0.05 || estimate.clusterShare < 0.5 || estimate.cool <= deadband
            || centreA > 0 || centreB < 0)
        return estimate;
    const double shift = std::min(std::log(1.3), std::max(0.0, std::min(1.0, strength)) * (estimate.cool - deadband));
    estimate.red = std::exp(shift);
    estimate.blue = std::exp(-shift);
    return estimate;
}

RgbImage finish(const Planes &merged, const FinishOptions &options, FinishStats *stats)
{
    const int sensorWidth = merged.width * 2, sensorHeight = merged.height * 2;
    int width = sensorWidth, height = sensorHeight;
    const Curve &c = curve();
    RgbImage output;
    output.width = width;
    output.height = height;
    if (width < 4 || height < 4) return output;

    auto stageStart = std::chrono::steady_clock::now();
    auto lap = [&](int stage) {
        const auto now = std::chrono::steady_clock::now();
        if (stats) stats->stageMs[stage] = std::chrono::duration<double, std::milli>(now - stageStart).count();
        stageStart = now;
    };

    // 1. Highlight reconstruction, white balance, lens shading, re-mosaic.
    double gains[4];
    double minGain = 1e9;
    for (int p = 0; p < 4; ++p) {
        const int channel = phaseChannel(options.cfa, p);
        gains[p] = channel == 0 ? options.wbGains[0] : channel == 2 ? options.wbGains[3]
                : (p >> 1) ? options.wbGains[2] : options.wbGains[1];
        if (!(gains[p] > 0) || !std::isfinite(gains[p])) gains[p] = 1;
        minGain = std::min(minGain, gains[p]);
    }
    for (double &g : gains) g /= minGain;
    const float clip = merged.clip;
    const HighlightRatios ratios(merged, options.cfa, gains);
    const bool shading = options.shading && options.shading->valid();
    std::vector<float> mosaic(std::size_t(width) * height);
    // How much of each quad's colour is guessed (0 measured, 1 unknown).
    std::vector<float> guess(std::size_t(merged.width) * merged.height, 0.0f);
    parallelFor(0, merged.height, [&](int y) {
        for (int x = 0; x < merged.width; ++x) {
            const std::size_t i = std::size_t(y) * merged.width + x;
            float values[4], rebuilt[4];
            for (int p = 0; p < 4; ++p) values[p] = merged.phase[p][i];
            bool clipped = false, onlyGreen = false;
            const float trust = ratios.reconstruct(x, y, values, rebuilt, &clipped, &onlyGreen);
            // After white balance a clipped channel is estimated as the mean
            // of the surviving colour channels (at least what was recorded):
            // near-grey highlights such as clouds stay neutral instead of
            // turning magenta or green, and the result is continuous. With
            // nothing surviving, every channel takes the brightest level.
            // White balance and lens shading first, so a neutral fill stays
            // neutral (shading gains differ slightly per channel).
            float balancedValues[4];
            for (int p = 0; p < 4; ++p) {
                float v = values[p] * float(gains[p]);
                if (shading)
                    v *= options.shading->gain(p, double(2 * x + (p & 1)) / (width - 1),
                                               double(2 * y + (p >> 1)) / (height - 1));
                balancedValues[p] = v;
            }
            float channelSum[3] = {0, 0, 0}, maximum = 0;
            int channelCount[3] = {0, 0, 0};
            for (int p = 0; p < 4; ++p) {
                const float balanced = balancedValues[p];
                maximum = std::max(maximum, balanced);
                if (values[p] < clip * 0.97f) {
                    channelSum[phaseChannel(options.cfa, p)] += balanced;
                    ++channelCount[phaseChannel(options.cfa, p)];
                }
            }
            float lift = 0;
            int survivors = 0;
            for (int c = 0; c < 3; ++c) {
                if (!channelCount[c]) continue;
                lift += channelSum[c] / channelCount[c];
                ++survivors;
            }
            lift = survivors ? lift / survivors : maximum;
            // Green alone: as it is to red and blue on this surface.
            if (onlyGreen) lift *= ratios.greenRatio(x, y);
            if (clipped) {
                // One clipped channel: the survivors' mean is a fair estimate.
                // One survivor: as good as the rebuild. None: no colour.
                guess[i] = onlyGreen ? 0.25f * (1.0f - ratios.greenTrust(x, y)) : survivors >= 2 ? 0.25f : survivors == 1 ? 1.0f - trust : 1.0f;
            }
            for (int p = 0; p < 4; ++p) {
                const int mx = 2 * x + (p & 1), my = 2 * y + (p >> 1);
                float v = balancedValues[p];
                if (clipped && values[p] >= clip * 0.97f) {
                    const float base = std::max(v, lift);
                    // Colour rebuilt from nearby unclipped pixels, where trusted.
                    const float shade = values[p] > 0 ? v / (values[p] * float(gains[p])) : 1.0f;
                    v = base + trust * (std::max(base, rebuilt[p] * float(gains[p]) * shade) - base);
                }
                mosaic[std::size_t(my) * width + mx] = v;
            }
        }
    });

    lap(0);

    // 2. Demosaic and colour matrix to linear sRGB.
    std::vector<float> rgb = demosaic(mosaic, width, height, options.cfa);
    std::vector<float>().swap(mosaic);
    bool anyGuess = false;
    for (float g : guess) if (g > 0) { anyGuess = true; break; }
    if (anyGuess) guess = gaussianBlur(guess, merged.width, merged.height, 4.0);
    else std::vector<float>().swap(guess);
    int guessWidth = merged.width, guessHeight = merged.height;
    // Output pixel -> normalised sensor position (lens shading lookups).
    double originX = 0, originY = 0, pixelStep = 1;

    // Zoom: only the crop goes on, upscaled before the super-resolved detail
    // (which has the output resolution) is swapped in.
    const ZoomRegion &zoom = options.zoom;
    if (zoom.active() && zoom.x >= 0 && zoom.y >= 0 && zoom.x + zoom.width <= width
            && zoom.y + zoom.height <= height) {
        const int outWidth = zoom.outputWidth(), outHeight = zoom.outputHeight();
        rgb = upscaleCrop(rgb, width, zoom, options.upscaleFilters);
        if (!guess.empty()) {
            Raisr::Image crop;
            crop.width = zoom.width / 2;
            crop.height = zoom.height / 2;
            crop.data.resize(std::size_t(crop.width) * crop.height);
            for (int y = 0; y < crop.height; ++y)
                for (int x = 0; x < crop.width; ++x)
                    crop.data[std::size_t(y) * crop.width + x] = guess[std::size_t(zoom.y / 2 + y) * merged.width + zoom.x / 2 + x];
            guessWidth = (outWidth + 1) / 2;
            guessHeight = (outHeight + 1) / 2;
            guess = Raisr::resize(crop, guessWidth, guessHeight).data;
        }
        originX = zoom.x + 0.5 / zoom.scale - 0.5;
        originY = zoom.y + 0.5 / zoom.scale - 0.5;
        pixelStep = 1.0 / zoom.scale;
        width = outWidth;
        height = outHeight;
        output.width = width;
        output.height = height;
    }
    auto guessAt = [&](int x, int y) {
        return guess[std::size_t(std::min(guessHeight - 1, y >> 1)) * guessWidth + std::min(guessWidth - 1, x >> 1)];
    };

    // Super-resolution: fine detail of the super-resolved green (real samples
    // from the shifted frames) replaces the demosaicked fine detail; coarse
    // structure and colour stay from the robust merge. Not in highlights,
    // where colour was rebuilt.
    if (options.detailGreen && options.detailStrength > 0
            && options.detailGreen->size() == std::size_t(width) * height) {
        std::vector<float> &detail = *options.detailGreen;
        int greenPhases[2], count = 0;
        for (int p = 0; p < 4 && count < 2; ++p)
            if (phaseChannel(options.cfa, p) == 1) greenPhases[count++] = p;
        const float greenGain = float(0.5 * (gains[greenPhases[0]] + gains[greenPhases[1]]));
        std::vector<float> demosaicked(std::size_t(width) * height);
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                demosaicked[i] = rgb[i * 3 + 1];
                float v = detail[i];
                if (!std::isfinite(v)) {
                    detail[i] = demosaicked[i]; // nothing landed here: no detail change
                    continue;
                }
                v *= greenGain;
                if (shading) {
                    const double u = std::max(0.0, std::min(1.0, (originX + x * pixelStep) / (sensorWidth - 1)));
                    const double w = std::max(0.0, std::min(1.0, (originY + y * pixelStep) / (sensorHeight - 1)));
                    v *= 0.5f * (options.shading->gain(greenPhases[0], u, w) + options.shading->gain(greenPhases[1], u, w));
                }
                detail[i] = v;
            }
        });
        const std::vector<float> detailLow = gaussianBlur(detail, width, height, 1.0);
        const std::vector<float> demosaickedLow = gaussianBlur(demosaicked, width, height, 1.0);
        const float strength = float(std::min(1.0, options.detailStrength));
        // Noise-aware swap: the super-resolved estimate rests on fewer
        // samples per pixel than the merge, so where the two fine details
        // differ by no more than noise (flat walls, sky) the difference is
        // grain, not detail. Per brightness band, the median absolute
        // difference measures that noise; only what exceeds a multiple of it
        // is swapped in (soft threshold), so real edges stay crisp.
        const int bands = 16;
        auto bandOf = [](float v) {
            const float t = (std::log2(std::max(v, 1.0f / 4096)) + 12.0f) / 13.0f;
            return std::max(0, std::min(bands - 1, int(t * bands)));
        };
        float coring[bands];
        {
            std::vector<std::vector<float>> samples(bands);
            for (int y = 0; y < height; y += 3)
                for (int x = (y / 3) % 3; x < width; x += 3) {
                    const std::size_t i = std::size_t(y) * width + x;
                    const float d = (detail[i] - detailLow[i]) - (demosaicked[i] - demosaickedLow[i]);
                    samples[bandOf(demosaickedLow[i])].push_back(std::abs(d));
                }
            float previous = 0;
            for (int b = 0; b < bands; ++b) {
                std::vector<float> &v = samples[b];
                float sigma = previous;
                if (v.size() >= 64) {
                    std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                    sigma = 1.4826f * v[v.size() / 2];
                }
                coring[b] = DetailCoring * sigma;
                previous = sigma;
            }
        }
        const int coverageCells = (width + 1) / 2, coverageRows = (height + 1) / 2;
        const bool coverageOk = options.detailCoverage
                && options.detailCoverage->size() == std::size_t(coverageCells) * coverageRows;
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                float weight = strength;
                if (!guess.empty())
                    weight *= 1.0f - std::min(1.0f, guessAt(x, y));
                if (coverageOk)
                    weight *= std::min(1.0f, 0.5f * (*options.detailCoverage)[
                            std::size_t(std::min(coverageRows - 1, y >> 1)) * coverageCells + std::min(coverageCells - 1, x >> 1)]);
                if (weight <= 0) continue;
                const float difference = (detail[i] - detailLow[i]) - (demosaicked[i] - demosaickedLow[i]);
                const float excess = std::abs(difference) - coring[bandOf(demosaickedLow[i])];
                if (excess <= 0) continue;
                const float delta = weight * (difference < 0 ? -excess : excess);
                for (int k = 0; k < 3; ++k) rgb[i * 3 + k] += delta;
            }
        });
    }
    const std::array<double, 9> &m = options.colorMatrix;
    const std::size_t pixels = std::size_t(width) * height;
    std::vector<float> luma(pixels);
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            float *p = &rgb[i * 3];
            const float r = p[0], g = p[1], b = p[2];
            for (int k = 0; k < 3; ++k) p[k] = float(m[k * 3] * r + m[k * 3 + 1] * g + m[k * 3 + 2] * b);
            luma[i] = float(Luma[0] * p[0] + Luma[1] * p[1] + Luma[2] * p[2]);
            // Guessed highlight colour (blown cloud cores, lamps) fades to neutral.
            if (!guess.empty()) {
                const float t = std::min(1.0f, guessAt(x, y));
                if (t > 0) for (int k = 0; k < 3; ++k) p[k] = luma[i] + (p[k] - luma[i]) * (1 - t);
            }
        }
    });

    if (options.coolCast > 0) {
        const CastEstimate cast = coolCastGains(rgb, luma, width, height, [&](int x, int y) {
            return !guess.empty() && guessAt(x, y) >= 0.25f;
        }, options.coolCast);
        if (stats) {
            stats->castRed = cast.red;
            stats->castBlue = cast.blue;
            stats->castNeutralShare = cast.neutralShare;
            stats->castClusterShare = cast.clusterShare;
            stats->castCool = cast.cool;
        }
        if (cast.red != 1 || cast.blue != 1) {
            const float red = float(cast.red), blue = float(cast.blue);
            parallelFor(0, height, [&](int y) {
                for (int x = 0; x < width; ++x) {
                    const std::size_t i = std::size_t(y) * width + x;
                    float *p = &rgb[i * 3];
                    // Rebuilt highlights were made neutral: they stay so.
                    const float keep = guess.empty() ? 1.0f : 1.0f - std::min(1.0f, guessAt(x, y));
                    p[0] *= 1 + (red - 1) * keep;
                    p[2] *= 1 + (blue - 1) * keep;
                    luma[i] = float(Luma[0] * p[0] + Luma[1] * p[1] + Luma[2] * p[2]);
                }
            });
        }
    }

    lap(1);

    // 3. Chroma denoise: blur colour differences at half resolution.
    if (options.chromaDenoise > 0) {
        const int hw = width / 2, hh = height / 2;
        std::vector<float> cr(std::size_t(hw) * hh), cb(std::size_t(hw) * hh), yh(std::size_t(hw) * hh);
        parallelFor(0, hh, [&](int y) {
            for (int x = 0; x < hw; ++x) {
                float sr = 0, sb = 0, sy = 0;
                for (int dy = 0; dy < 2; ++dy) {
                    for (int dx = 0; dx < 2; ++dx) {
                        const std::size_t i = std::size_t(2 * y + dy) * width + 2 * x + dx;
                        sr += rgb[i * 3] - luma[i];
                        sb += rgb[i * 3 + 2] - luma[i];
                        sy += luma[i];
                    }
                }
                cr[std::size_t(y) * hw + x] = sr * 0.25f;
                cb[std::size_t(y) * hw + x] = sb * 0.25f;
                yh[std::size_t(y) * hw + x] = sy * 0.25f;
            }
        });
        const double sigma = std::max(1.0, std::min(6.0, (1.0 + 30.0 * options.relativeNoise) * options.chromaDenoise));
        chromaBilateral(&cr, &cb, yh, hw, hh, sigma);
        Image crImage, cbImage;
        crImage.width = cbImage.width = hw;
        crImage.height = cbImage.height = hh;
        crImage.data.swap(cr);
        cbImage.data.swap(cb);
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                // Half-resolution sample centres sit between full-resolution pixels.
                const float fx = std::max(0.0f, (x - 0.5f) * 0.5f), fy = std::max(0.0f, (y - 0.5f) * 0.5f);
                const int x0 = int(fx), y0 = int(fy);
                const float ax = fx - x0, ay = fy - y0;
                auto sample = [&](const Image &image) {
                    const float a = image.at(x0, y0), b = image.at(x0 + 1, y0);
                    const float cc = image.at(x0, y0 + 1), d = image.at(x0 + 1, y0 + 1);
                    return (a + (b - a) * ax) * (1 - ay) + (cc + (d - cc) * ax) * ay;
                };
                const float yv = luma[i];
                const float r = yv + sample(crImage);
                const float b = yv + sample(cbImage);
                const float g = float((yv - Luma[0] * r - Luma[2] * b) / Luma[1]);
                rgb[i * 3] = r;
                rgb[i * 3 + 1] = g;
                rgb[i * 3 + 2] = b;
            }
        });
    }

    lap(2);

    // 4. Exposure: the short gain brings highlights just below white without
    // exceeding the metered exposure; the long gain lifts the scene key.
    // Highlights clipped in every channel (a window onto the sky) carry no
    // detail to keep: they only set the short gain if nothing else is
    // bright, otherwise compressing them darkens a halo around them.
    std::vector<float> samples, highlights;
    samples.reserve(pixels / 16 + 1);
    highlights.reserve(pixels / 16 + 1);
    double logSum = 0;
    for (int y = 0; y < height; y += 4) {
        for (int x = 0; x < width; x += 4) {
            const float v = luma[std::size_t(y) * width + x];
            samples.push_back(v);
            if (guess.empty() || guessAt(x, y) < 0.5f) highlights.push_back(v);
        }
    }
    const double highlight = percentile(highlights.size() >= samples.size() / 4 ? highlights : samples, 0.999);
    std::vector<float>().swap(highlights);
    const double targetGain = std::max(1e-3, options.targetGain);
    // Highlights may rise to the camera's own rendering of the metered
    // exposure (FinishOptions::highlightRoom), never above.
    const double highlightGain = targetGain * std::max(1.0, options.highlightRoom);
    // With exposure fusion, down to half the captured exposure, so rebuilt
    // highlights above the sensor clip level are compressed rather than
    // clipped again (the long exposure keeps the mid tones).
    const double shortFloor = options.localToneMapping > 0 ? 0.5 : 1.0;
    double shortGain = std::max(shortFloor * std::min(1.0, targetGain),
                                std::min(highlightGain, 0.92 / std::max(highlight, 1e-6)));
    // Scene key at the metered exposure (noise below black counts as black).
    for (float v : samples) logSum += std::log(std::max(0.0f, v) * targetGain + 1e-4);
    const double key = std::exp(logSum / std::max<std::size_t>(1, samples.size()));
    // The long exposure is at least the metered one (what a normal capture
    // would show), up to 3x brighter for dark scenes; half that when the
    // highlights had to be compressed by 1 EV or more, so contrasty scenes
    // (a window in a dim room) stay natural. Relative to the metered
    // exposure, so a single frame and an underexposed burst of the same
    // scene come out equally bright.
    // Night mode lifts further but aims lower, so a night still looks like
    // night (dusk), not day; with little light, less (nightLiftCap), as
    // the stock camera keeps such a scene dark rather than showing grain.
    double keySnr = -1, liftCap = 8.0;
    if (options.night) {
        const NoiseModel &n = options.mergedNoise;
        bool known = false;
        for (int p = 0; p < 4; ++p) known = known || n.scale[p] > 0 || n.offset[p] > 0;
        if (known) {
            const double signal = key / targetGain;
            keySnr = signal / std::sqrt(n.meanVariance(signal));
            liftCap = nightLiftCap(keySnr);
        }
    }
    const double keyLift = options.night ? std::max(1.25, std::min(liftCap, 0.15 / std::max(key, 1e-6)))
                                         : std::max(1.25, std::min(3.0, 0.22 / std::max(key, 1e-6)));
    const double lift = std::max(1.0, keyLift * std::max(0.5, std::min(1.0, shortGain / targetGain)));
    double longGain = shortGain;
    if (options.localToneMapping > 0) {
        // At most 2 EV between the two exposures: beyond that the fusion
        // darkens a wide halo around bright areas. Highlights that would
        // need more are compressed only that far.
        const double maxRatio = 4.0;
        const double wanted = targetGain * lift;
        shortGain = std::max(shortGain, wanted / maxRatio);
        const double ratio = std::max(1.5, wanted / shortGain);
        longGain = shortGain * std::pow(ratio, std::min(1.0, options.localToneMapping));
    }
    // Faces: mid-tones follow the long exposure, so a face lands near
    // faceLevel * longGain. Keep it within FaceLow..FaceHigh: a face in hard
    // light is not blown by the shadow lift, a backlit one is lifted.
    double faceBright = -1;
    const double faceLevel = options.faces.empty() ? -1.0
            : largestFaceLevel(luma, width, height, options.faces, originX, originY, pixelStep,
                               sensorWidth, sensorHeight, &faceBright);
    // A face may be lifted up to 3 stops above the highlight exposure, past
    // the scene-key limit: against a bright sky it is the subject.
    if (faceLevel > 1e-5 && options.localToneMapping > 0) {
        fitFace(faceLevel, &shortGain, &longGain, std::max(longGain, shortGain * 8.0));
        if (faceBright > faceLevel)
            protectLitFace(luma, width, height, options.faces, originX, originY, pixelStep, sensorWidth,
                           sensorHeight, &shortGain, &longGain);
    }
    std::vector<float>().swap(samples);
    if (stats) {
        stats->shortGain = shortGain;
        stats->longGain = longGain;
        stats->highlightLevel = highlight;
        stats->keyLevel = key;
        stats->keySnr = keySnr;
        stats->nightLiftCap = options.night ? liftCap : 0.0;
        stats->faceLevel = faceLevel;
        stats->faceBright = faceBright;
    }
    std::vector<float> fused;
    if (options.localToneMapping > 0) {
        fused = fuseExposures(luma, width, height, shortGain, longGain);
        if (stats && faceLevel > 1e-5) {
            double b = -1;
            largestFaceLevel(fused, width, height, options.faces, originX, originY, pixelStep, sensorWidth,
                             sensorHeight, &b);
            stats->faceOutput = b;
        }
    } else {
        fused.resize(pixels);
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                const float v = float(luma[i] * shortGain);
                // Soft shoulder above 0.8 instead of a hard clip.
                const float shoulder = v < 0.8f ? v : 0.8f + 0.2f * (1.0f - std::exp(-(v - 0.8f) / 0.2f));
                fused[i] = c.toGamma(shoulder);
            }
        });
    }

    lap(3);

    // 5. Apply the fused luma to colour, add contrast and saturation in the
    // display domain. `fused` becomes the output luma used for sharpening.
    const float contrast = float(std::max(0.0, std::min(1.0, options.contrast)));
    const float shadowChroma = options.blackNoise > 0 ? float(1.0 / (8.0 * options.blackNoise)) : 0.0f;
    const float saturation = float(std::max(0.0, options.saturation));
    auto contrastCurve = [contrast](float l) { return (1 - contrast) * l + contrast * l * l * (3 - 2 * l); };
    // Display colour (gamma) and its luma for pixel i, before contrast.
    auto display = [&](std::size_t i, float g[3]) {
        const float *p = &rgb[i * 3];
        const float target = c.toLinear(fused[i]);
        const float scale = target / std::max(luma[i], 1e-7f);
        // Colour within the noise floor is mostly noise: fade it out
        // (luma at or below zero has no colour at all).
        float chroma = shadowChroma > 0 ? std::max(0.0f, std::min(1.0f, luma[i] * shadowChroma)) : 1.0f;
        chroma = chroma * chroma * (3 - 2 * chroma);
        float lin[3];
        float maximum = 0;
        for (int k = 0; k < 3; ++k) {
            lin[k] = target + (p[k] * scale - target) * chroma;
            maximum = std::max(maximum, lin[k]);
        }
        // Desaturate towards the luma instead of clipping a channel, from
        // HeadroomKnee on.
        if (target >= 1.0f) {
            if (maximum > 1.0f) for (float &v : lin) v = target;
        } else if (maximum > target + HeadroomKnee * (1.0f - target)) {
            const float share = (maximum - target) / (1.0f - target);
            const float t = softHeadroom(share, HeadroomKnee) / share;
            for (float &v : lin) v = target + (v - target) * t;
        }
        for (int k = 0; k < 3; ++k) g[k] = c.toGamma(lin[k]);
        return float(Luma[0] * g[0] + Luma[1] * g[1] + Luma[2] * g[2]);
    };
    // Black and white points from the output luma's extremes (sampled,
    // inside the part of the frame the photo keeps).
    ToneEnds toneEnds;
    if (options.blackPoint || options.whitePoint) {
        std::vector<float> sample;
        sample.reserve(pixels / 16 + 1);
        int first, last;
        keptRange(width, height, options.keptShortSide, &first, &last);
        const bool landscape = width >= height;
        for (int y = 0; y < height; y += 4)
            for (int x = (y / 4) % 4; x < width; x += 4) {
                const int s = landscape ? y : x;
                if (s < first || s >= last) continue;
                float g[3];
                sample.push_back(contrastCurve(display(std::size_t(y) * width + x, g)));
            }
        toneEnds = measureToneEnds(sample, options.blackPoint, options.whitePoint);
        if (stats) {
            stats->lowLevel = toneEnds.low;
            stats->highLevel = toneEnds.high;
        }
    }
    // The black and white points move the smooth layer only and the fine
    // detail is added back unchanged: stretching the bright tones would
    // otherwise amplify their noise too (indoor walls: half again grainier).
    std::vector<float> curvedLuma, smoothLuma;
    if (toneEnds.blackPoint > 0 || toneEnds.whiteScale > 1) {
        curvedLuma.resize(pixels);
        parallelFor(0, height, [&](int y) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(y) * width + x;
                float g[3];
                curvedLuma[i] = contrastCurve(display(i, g));
            }
        });
        smoothLuma = gaussianBlur(curvedLuma, width, height, 2.0);
    }
    // Skin: the saturation boost, there for the camera's flat colour, turns
    // skin red-pink and clips its red channel in sun. Skin hues on and
    // around a face get a third of it, elsewhere (a face the camera missed,
    // hands, but also wood and sand) about half.
    constexpr float SkinElsewhere = 0.7f;
    std::vector<FaceZone> faceZones;
    for (const std::array<float, 4> &face : options.faces) {
        const float x0 = float((face[0] * sensorWidth - originX) / pixelStep);
        const float x1 = float((face[2] * sensorWidth - originX) / pixelStep);
        const float y0 = float((face[1] * sensorHeight - originY) / pixelStep);
        const float y1 = float((face[3] * sensorHeight - originY) / pixelStep);
        if (x1 - x0 >= 8 && y1 - y0 >= 8)
            faceZones.push_back({0.5f * (x0 + x1), 0.5f * (y0 + y1), 0.5f * (x1 - x0), 0.5f * (y1 - y0)});
    }
    parallelFor(0, height, [&](int y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            float *p = &rgb[i * 3];
            float g[3];
            const float l = display(i, g);
            const float curved = contrastCurve(l);
            const float lc = smoothLuma.empty() ? toneEnds(curved)
                                                : toneEnds(smoothLuma[i]) + (curved - smoothLuma[i]);
            // Darkened shadows keep their colour in proportion.
            const float chromaScale = lc < curved ? lc / std::max(curved, 1e-4f) : 1.0f;
            const float pixelSaturation = saturation <= 1.0f ? saturation
                    : 1.0f + (saturation - 1.0f) * boostShare(g)
                            * (1.0f - skinWeight(faceZones, x, y, g, SkinElsewhere) * 2.0f / 3.0f);
            // The boost stops where a channel would leave the range: a
            // colour that is already strong (LED light, a painted sign)
            // keeps its hue and gradation instead of clipping flat. At the
            // top that holds for the colour itself too, which contrast and
            // the white point may have moved up against the limit.
            float amount = pixelSaturation * chromaScale;
            const float plain = std::min(1.0f, pixelSaturation) * chromaScale;
            const float lowest = std::min(g[0], std::min(g[1], g[2])) - l;
            const float highest = std::max(g[0], std::max(g[1], g[2])) - l;
            if (amount > plain && lowest < -1e-6f) amount = std::max(plain, std::min(amount, lc / -lowest));
            if (highest > 1e-6f) {
                if (lc >= 1.0f) {
                    amount = 0;
                } else if (amount * highest > BoostKnee * (1.0f - lc)) {
                    const float room = (1.0f - lc) / highest;
                    amount = room * softHeadroom(amount / room, BoostKnee);
                }
            }
            for (int k = 0; k < 3; ++k)
                p[k] = std::max(0.0f, std::min(1.0f, lc + amount * (g[k] - l)));
            fused[i] = lc;
        }
    });
    std::vector<float>().swap(luma);
    std::vector<float>().swap(curvedLuma);
    std::vector<float>().swap(smoothLuma);
    if (stats) {
        stats->blackPoint = toneEnds.blackPoint;
        stats->whiteScale = toneEnds.whiteScale;
    }

    // Clarity: local contrast at a medium scale in the mid-tones (texture of
    // wood, fabric, foliage), less in noisy shots, never in deep shadows or
    // highlights.
    if (options.clarity > 0) {
        const float amount = float(options.clarity
                                   * std::max(0.3, std::min(1.0, 1.0 - std::max(0.0, options.relativeNoise) / 0.05)));
        applyClarity(fused, width, height, amount, [&](std::size_t i, float delta) {
            delta = withinHeadroom(&rgb[i * 3], delta);
            for (int k = 0; k < 3; ++k) rgb[i * 3 + k] = std::max(0.0f, std::min(1.0f, rgb[i * 3 + k] + delta));
        });
    }

    lap(4);

    // 6. Luma sharpening with coring so noise is not amplified.
    const double noise = std::max(0.0, options.relativeNoise);
    const float amount = float(std::max(0.0, options.sharpening) * std::max(0.2, std::min(0.6, 0.6 - 2.0 * noise)));
    const float coring = float(0.004 + 0.12 * noise);
    // More where the lens is soft; none of that from 5 % noise at mid grey.
    const float lensAmount = options.lensSharpness && options.lensSharpness->valid() && amount > 0
            ? float(std::min(1.0, options.sharpening) * std::max(0.0, 1.0 - noise / 0.05)) : 0.0f;
    std::vector<float> blurred = amount > 0 ? gaussianBlur(fused, width, height, 1.0) : std::vector<float>();
    output.rgb.resize(pixels * 3);
    parallelFor(0, height, [&](int y) {
        const double sensorY = (originY + y * pixelStep) / (sensorHeight - 1);
        float amountHere = amount;
        for (int x = 0; x < width; ++x) {
            const std::size_t i = std::size_t(y) * width + x;
            if (lensAmount > 0 && x % 16 == 0)
                amountHere = amount + lensAmount
                        * options.lensSharpness->at((originX + (x + 8) * pixelStep) / (sensorWidth - 1), sensorY);
            float delta = 0;
            if (amount > 0) {
                const float d = fused[i] - blurred[i];
                const float magnitude = std::max(0.0f, std::abs(d) - coring);
                // Lifted shadows are mostly noise: sharpen them less.
                const float shadow = std::max(0.15f, std::min(1.0f, (fused[i] - 0.08f) / 0.25f));
                delta = withinHeadroom(&rgb[i * 3], amountHere * shadow
                                       * std::max(-0.08f, std::min(0.08f, d < 0 ? -magnitude : magnitude)));
            }
            for (int k = 0; k < 3; ++k) {
                const float v = rgb[i * 3 + k] + delta;
                output.rgb[i * 3 + k] = uint8_t(std::max(0, std::min(255, int(v * 255.0f + 0.5f))));
            }
        }
    });
    lap(5);
    return output;
}

// --- YUV bursts ------------------------------------------------------------------------

namespace {

// Noise of planes whose signal hardly varies (chroma): a low percentile of
// 16x16 block variances of the 4-neighbour residual, as a constant model.
NoiseModel flatNoise(const Planes &planes)
{
    NoiseModel model;
    const int block = 16;
    for (int p = 0; p < 4; ++p) {
        const std::vector<float> &plane = planes.phase[p];
        std::vector<double> variances;
        for (int by = 1; by + block < planes.height; by += block) {
            for (int bx = 1; bx + block < planes.width; bx += block) {
                double sum = 0, sum2 = 0;
                for (int y = by; y < by + block; ++y) {
                    for (int x = bx; x < bx + block; ++x) {
                        const std::size_t i = std::size_t(y) * planes.width + x;
                        const double r = plane[i] - 0.25 * (plane[i - 1] + plane[i + 1]
                                                           + plane[i - planes.width] + plane[i + planes.width]);
                        sum += r;
                        sum2 += r * r;
                    }
                }
                const double n = block * block;
                variances.push_back(std::max(0.0, sum2 / n - (sum / n) * (sum / n)) / 1.25);
            }
        }
        if (variances.empty()) continue;
        const std::size_t k = variances.size() / 10;
        std::nth_element(variances.begin(), variances.begin() + k, variances.end());
        model.scale[p] = 0;
        model.offset[p] = std::max(1e-8, variances[k]);
    }
    return model;
}

}

std::vector<float> measureCameraCurve(const YuvFrame &captured, const YuvFrame &metered)
{
    const int cell = 16;
    const int width = captured.width, height = captured.height;
    if (width != metered.width || height != metered.height || width < cell * 8 || height < cell * 8
            || captured.data.size() < std::size_t(width) * height || metered.data.size() < std::size_t(width) * height)
        return std::vector<float>();
    const int bins = 64;
    std::vector<std::vector<float>> values(bins);
    for (int cy = 0; cy + cell <= height; cy += cell)
        for (int cx = 0; cx + cell <= width; cx += cell) {
            int a = 0, b = 0;
            for (int y = cy; y < cy + cell; ++y) {
                const uint8_t *ra = &captured.data[std::size_t(y) * width + cx];
                const uint8_t *rb = &metered.data[std::size_t(y) * width + cx];
                for (int x = 0; x < cell; ++x) {
                    a += ra[x];
                    b += rb[x];
                }
            }
            const float la = a / (255.0f * cell * cell), lb = b / (255.0f * cell * cell);
            values[std::min(bins - 1, int(la * bins))].push_back(lb);
        }
    // Knots: (0, 0), the median per well-populated bin, (1, 1).
    std::vector<std::pair<float, float>> knots{{0.0f, 0.0f}};
    float covered = 0;
    int valid = 0;
    for (int i = 0; i < bins; ++i) {
        std::vector<float> &v = values[i];
        if (v.size() < 16) continue;
        std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
        const float centre = (i + 0.5f) / bins;
        // A brightening curve: never darker than the input, never falling.
        const float median = std::max({v[v.size() / 2], centre, knots.back().second});
        knots.emplace_back(centre, std::min(1.0f, median));
        covered += 1.0f / bins;
        ++valid;
    }
    knots.emplace_back(1.0f, 1.0f);
    // Too little of the tonal range, or a lift no exposure change makes
    // (moving scene, different framing): not trusted.
    if (valid < 8 || covered < 0.3f) return std::vector<float>();
    std::vector<float> curve(257);
    std::size_t k = 0;
    for (int i = 0; i <= 256; ++i) {
        const float x = i / 256.0f;
        while (k + 2 < knots.size() && knots[k + 1].first < x) ++k;
        const auto &p = knots[k], &q = knots[k + 1];
        const float t = q.first > p.first ? (x - p.first) / (q.first - p.first) : 0.0f;
        curve[i] = std::max(curve[std::max(0, i - 1)], p.second + (q.second - p.second) * std::max(0.0f, std::min(1.0f, t)));
        if (curve[i] - x > 0.5f) return std::vector<float>();
    }
    return curve;
}

RgbImage renderYuvBurst(const std::vector<const YuvFrame *> &frames, const YuvOptions &options,
                        YuvStats *stats)
{
    RgbImage output;
    if (frames.empty() || !frames[0]) return output;
    const YuvFrame &reference = *frames[0];
    const int width = reference.width & ~1, height = reference.height & ~1;
    const int hw = width / 2, hh = height / 2;
    const std::size_t lumaSize = std::size_t(reference.width) * reference.height;
    const std::size_t chromaSize = std::size_t((reference.width + 1) / 2) * ((reference.height + 1) / 2);
    const int chromaStride = (reference.width + 1) / 2;
    std::vector<const YuvFrame *> usable;
    for (const YuvFrame *frame : frames) {
        if (frame && frame->width == reference.width && frame->height == reference.height
                && frame->data.size() >= lumaSize + 2 * chromaSize)
            usable.push_back(frame);
    }
    if (usable.empty() || width < 32 || height < 32) return output;
    const int count = int(usable.size());
    auto started = std::chrono::steady_clock::now();
    auto lap = [&](int stage) {
        const auto now = std::chrono::steady_clock::now();
        if (stats) stats->stageMs[stage] = std::chrono::duration<double, std::milli>(now - started).count();
        started = now;
    };

    // The merge works at half resolution: luma as its four 2x2 polyphase
    // planes, chroma (centred on 0.5) with U and V each in two of the four
    // slots. Tiles are read straight from the 8-bit frames (float copies of
    // a whole burst would need gigabytes).
    auto lumaAt = [&](const YuvFrame &f, int px, int py, int p) {
        return f.data[std::size_t(2 * py + (p >> 1)) * f.width + 2 * px + (p & 1)] * (1.0f / 255);
    };
    auto chromaAt = [&](const YuvFrame &f, int px, int py, int p) {
        const std::size_t offset = lumaSize + ((p & 1) ? chromaSize : 0);
        return f.data[offset + std::size_t(py) * chromaStride + px] * (1.0f / 255);
    };
    auto planesOf = [&](const YuvFrame &f, bool lumaPlanes) {
        Planes planes;
        planes.width = hw;
        planes.height = hh;
        for (int p = 0; p < 4; ++p) {
            planes.phase[p].resize(std::size_t(hw) * hh);
            parallelFor(0, hh, [&](int py) {
                for (int px = 0; px < hw; ++px)
                    planes.phase[p][std::size_t(py) * hw + px] = lumaPlanes ? lumaAt(f, px, py, p) : chromaAt(f, px, py, p);
            });
        }
        return planes;
    };
    auto grayOf = [&](const YuvFrame &f) {
        std::vector<float> gray(std::size_t(hw) * hh);
        parallelFor(0, hh, [&](int py) {
            for (int px = 0; px < hw; ++px)
                gray[std::size_t(py) * hw + px] = 0.25f * (lumaAt(f, px, py, 0) + lumaAt(f, px, py, 1)
                                                           + lumaAt(f, px, py, 2) + lumaAt(f, px, py, 3));
        });
        return gray;
    };
    auto loader = [&](bool lumaPlanes) {
        return [&, lumaPlanes](int z, int originX, int originY, float (*tiles)[256]) {
            const YuvFrame &f = *usable[z];
            for (int ty = 0; ty < MergeTileSize; ++ty) {
                const int py = reflect(originY + ty, hh);
                for (int tx = 0; tx < MergeTileSize; ++tx) {
                    const int px = reflect(originX + tx, hw);
                    for (int p = 0; p < 4; ++p)
                        tiles[p][ty * MergeTileSize + tx] = lumaPlanes ? lumaAt(f, px, py, p) : chromaAt(f, px, py, p);
                }
            }
        };
    };

    const std::vector<float> referenceGray = grayOf(reference);
    std::vector<Alignment> alignments;
    const AlignmentReference alignTo(referenceGray, hw, hh);
    for (int z = 1; z < count; ++z) alignments.push_back(alignTo.align(grayOf(*usable[z])));
    lap(0);

    // Noise: luma from the brightness-dependent fit, chroma flat. Spatial
    // denoising follows the noise expected in the shadows after merging.
    NoiseModel lumaNoise;
    {
        const Planes planes = planesOf(reference, true);
        lumaNoise = estimateNoise(planes);
        if (!(lumaNoise.meanVariance(0.2) > 0)) lumaNoise = flatNoise(planes);
    }
    const NoiseModel chromaNoise = flatNoise(planesOf(reference, false));
    // A burst shows its own noise, which those two estimates get wrong for
    // processed frames (NoiseSpectrum): in an ultrawide burst the luma noise
    // of the mid-tones was 1.7x the fit and the chroma noise 3x the
    // estimate, most of it in blotches several pixels wide, so the picture
    // came out as grainy as a plain average of the frames. Chroma noise
    // goes by the luma's brightness too.
    const std::vector<float> levels = tileLevels(referenceGray, hw, hh);
    NoiseSpectrum lumaSpectrum, chromaSpectrum;
    if (count > 1) {
        lumaSpectrum = measureSpectrum(hw, hh, count, loader(true), alignments, levels);
        chromaSpectrum = measureSpectrum(hw, hh, count, loader(false), alignments, levels);
    }
    auto lumaVariance = [&](double level) {
        return lumaSpectrum.valid ? lumaSpectrum.variance(level) : lumaNoise.meanVariance(level);
    };
    // Judged after the expected merge (some frames are rejected for motion)
    // and after the shadow lift of an underexposed burst (gamma domain).
    const double brightness = std::isfinite(options.brightness) ? std::max(1.0, std::min(4.0, options.brightness)) : 1.0;
    const double effectiveFrames = 1.0 + (count - 1) * 0.6;
    const double shadowSigma = std::sqrt(lumaVariance(0.15) / effectiveFrames)
            * std::pow(brightness, 1 / 2.2);
    const double severity = std::max(0.0, std::min(1.0, (shadowSigma - 0.003) / 0.012));
    MergeOptions lumaOptions;
    lumaOptions.spatialStrength = (1.0 + 1.5 * severity) * std::max(0.0, options.spatialDenoise);
    lumaOptions.spatialFloor = 0.5 * severity;
    lumaOptions.spatialPilot = 2.5 * severity;
    // Chroma noise is blotchy and carries little detail: always strong.
    MergeOptions chromaOptions = lumaOptions;
    chromaOptions.spatialStrength = 3.0 * std::max(0.0, options.spatialDenoise);
    chromaOptions.spatialFloor = 0.6;
    chromaOptions.spatialPilot = 2.5;
    if (lumaSpectrum.valid) {
        lumaOptions.spectrum = &lumaSpectrum;
        lumaOptions.tileLevel = &levels;
    }
    if (chromaSpectrum.valid) {
        chromaOptions.spectrum = &chromaSpectrum;
        chromaOptions.tileLevel = &levels;
    }
    MergeStats mergeStats;
    const Planes mergedLuma = mergeFrames(hw, hh, 1.0f, count, loader(true), alignments, lumaNoise,
                                          lumaOptions, &mergeStats);
    const Planes mergedChroma = mergeFrames(hw, hh, 1.0f, count, loader(false), alignments, chromaNoise,
                                            chromaOptions, nullptr);
    lap(1);

    // Reassemble full-resolution luma; chroma back to signed values with an
    // edge-aware clean-up guided by luma.
    int outWidth = width, outHeight = height;
    std::vector<float> y(std::size_t(width) * height);
    parallelFor(0, hh, [&](int py) {
        for (int px = 0; px < hw; ++px) {
            const std::size_t i = std::size_t(py) * hw + px;
            for (int p = 0; p < 4; ++p)
                y[std::size_t(2 * py + (p >> 1)) * width + 2 * px + (p & 1)] = mergedLuma.phase[p][i];
        }
    });
    std::vector<float> u(std::size_t(hw) * hh), v(u.size());
    for (std::size_t i = 0; i < u.size(); ++i) {
        u[i] = 0.5f * (mergedChroma.phase[0][i] + mergedChroma.phase[2][i]) - 0.5f;
        v[i] = 0.5f * (mergedChroma.phase[1][i] + mergedChroma.phase[3][i]) - 0.5f;
    }
    chromaBilateral(&u, &v, grayImage(mergedLuma), hw, hh, 2.0 + 4.0 * severity);

    // An underexposed burst (highlights kept) is brought back to the metered
    // brightness by exposure fusion on linear luma, as for RAW: the short
    // exposure keeps faces and skies, the long one lifts the room. Chroma
    // follows the luma change.
    std::vector<float> chromaGain;
    // The largest face, from the merged luma (zoomed renders skip it).
    double faceLevel = -1;
    if (!options.faces.empty() && !options.zoom.active()) {
        std::vector<float> faceLuma(y.size());
        const Curve &c = curve();
        for (std::size_t i = 0; i < y.size(); ++i) faceLuma[i] = c.toLinear(std::max(0.0f, std::min(1.0f, y[i])));
        faceLevel = largestFaceLevel(faceLuma, width, height, options.faces, 0, 0, 1, width, height);
    }
    if (stats) stats->faceLevel = faceLevel;
    const bool faceNeedsTone = faceLevel > 1e-5
            && (faceLevel * brightness > FaceHigh || faceLevel * brightness < FaceLow);
    if (!options.cameraCurve.empty()) {
        // The camera's own brightening, measured from its frame at the
        // metered exposure: the long exposure is what the camera made of the
        // scene there, the captured frames keep the highlights it clipped.
        // Colour follows the luma change as the camera's does, except in
        // deep shadows, where it is partly noise.
        // The camera's metered rendering of a bright scene is washed out
        // (Xperia 10 III daylight: saturation 10.3 against 14.4 in the
        // burst's own frames), so the lift stops at a median luma of 0.5:
        // dark scenes get all of it, bright ones keep the captured contrast.
        std::vector<float> sample;
        for (std::size_t i = 0; i < y.size(); i += 97) sample.push_back(y[i]);
        std::nth_element(sample.begin(), sample.begin() + sample.size() / 2, sample.end());
        const float median = sample.empty() ? 0.5f : sample[sample.size() / 2];
        const std::vector<float> &curveIn = options.cameraCurve;
        const int last = int(curveIn.size()) - 1;
        const float position = std::max(0.0f, std::min(1.0f, median)) * last;
        const int index = std::min(last - 1, int(position));
        const float lifted = curveIn[index] + (curveIn[index + 1] - curveIn[index]) * (position - index);
        const float strength = lifted > median + 1e-3f
                ? std::max(0.0f, std::min(1.0f, (0.5f - median) / (lifted - median))) : 0.0f;
        std::vector<float> longCurve(curveIn.size());
        for (int i = 0; i <= last; ++i) {
            const float x = float(i) / last;
            longCurve[i] = x + strength * (curveIn[i] - x);
        }
        if (stats) stats->cameraLift = strength;
        const std::vector<float> fused = fuseCameraExposures(y, width, height, longCurve);
        chromaGain.resize(y.size());
        parallelFor(0, height, [&](int row) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(row) * width + x;
                const float ratio = fused[i] / std::max(0.02f, y[i]);
                const float t = std::max(0.0f, std::min(1.0f, (y[i] - 0.1f) / 0.2f));
                const float exponent = 0.5f + 0.5f * t * t * (3 - 2 * t);
                chromaGain[i] = std::max(0.5f, std::min(2.0f, std::pow(ratio, exponent)));
                y[i] = fused[i];
            }
        });
    } else if (brightness > 1.01 || options.night || faceNeedsTone) {
        const Curve &c = curve();
        std::vector<float> linear(y.size());
        parallelFor(0, height, [&](int row) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(row) * width + x;
                linear[i] = c.toLinear(std::max(0.0f, std::min(1.0f, y[i])));
            }
        });
        // The ISP's tone curve crushes the shadows of the darker capture
        // (device selfies: lower quartile 9-19 against 58 at the metered
        // exposure), so dark scenes get extra lift, as the RAW path does:
        // up to 2x the metered exposure, no more than the underexposure.
        double logSum = 0;
        long samples = 0;
        for (std::size_t i = 0; i < linear.size(); i += 16, ++samples)
            logSum += std::log(linear[i] * brightness + 1e-4);
        const double key = std::exp(logSum / std::max(1L, samples));
        const double lift = std::max(1.0, std::min(options.night ? 3.0 : std::min(2.0, brightness),
                                                   0.2 / std::max(key, 1e-6)));
        double longGain = brightness * lift;
        if (faceLevel > 1e-5) {
            // As for RAW, but the short exposure stays the captured one: YUV
            // cannot go darker than the ISP's frame usefully, nor recover a
            // face it already clipped (the burst plan gives faces headroom).
            double shortGain = 1.0;
            // Up to 3 stops above the captured frame, as for RAW.
            fitFace(faceLevel, &shortGain, &longGain, std::max(longGain, 8.0));
            longGain = std::max(1.0, longGain / shortGain);
        }
        const std::vector<float> fused = fuseExposures(linear, width, height, 1.0, longGain);
        chromaGain.resize(y.size());
        parallelFor(0, height, [&](int row) {
            for (int x = 0; x < width; ++x) {
                const std::size_t i = std::size_t(row) * width + x;
                // A gentle toe instead of crushed blacks.
                const float toe = std::max(0.0f, 1.0f - fused[i] / 0.12f);
                const float out = fused[i] + 0.025f * toe * toe;
                // Chroma follows the luma change, much less where it is lifted:
                // the ISP's colour in dark areas is already exaggerated (a
                // face captured dark came out 3x too red for its luma) and
                // partly noise.
                const float ratio = out / std::max(0.02f, y[i]);
                chromaGain[i] = std::max(0.5f, std::min(2.0f, std::pow(ratio, ratio > 1.0f ? 0.5f : 0.8f)));
                y[i] = out;
            }
        });
    }

    // Upsampled chroma at full resolution (bilinear, sample centres between pixels).
    Raisr::Image uImage, vImage;
    uImage.width = vImage.width = hw;
    uImage.height = vImage.height = hh;
    uImage.data.swap(u);
    vImage.data.swap(v);
    Raisr::Image uFull = Raisr::resize(uImage, width, height), vFull = Raisr::resize(vImage, width, height);
    if (!chromaGain.empty()) {
        for (std::size_t i = 0; i < chromaGain.size(); ++i) {
            uFull.data[i] *= chromaGain[i];
            vFull.data[i] *= chromaGain[i];
        }
        std::vector<float>().swap(chromaGain);
    }

    // Zoom: the centre crop, upscaled (learned filters on luma).
    const ZoomRegion &zoom = options.zoom;
    if (zoom.active() && zoom.x >= 0 && zoom.y >= 0 && zoom.x + zoom.width <= width
            && zoom.y + zoom.height <= height) {
        outWidth = zoom.outputWidth();
        outHeight = zoom.outputHeight();
        auto crop = [&](const float *source) {
            Raisr::Image image;
            image.width = zoom.width;
            image.height = zoom.height;
            image.data.resize(std::size_t(zoom.width) * zoom.height);
            for (int row = 0; row < zoom.height; ++row)
                std::copy(source + std::size_t(zoom.y + row) * width + zoom.x,
                          source + std::size_t(zoom.y + row) * width + zoom.x + zoom.width,
                          image.data.begin() + std::size_t(row) * zoom.width);
            return image;
        };
        const Raisr::Image yCrop = crop(y.data());
        const Raisr::Image yCoarse = Raisr::resize(yCrop, outWidth, outHeight);
        Raisr::Image ySharp = options.upscaleFilters && options.upscaleFilters->valid()
                ? Raisr::upscale(yCrop, outWidth, outHeight, *options.upscaleFilters) : yCoarse;
        const float strength = float(std::max(0.0, std::min(1.0, zoom.scale - 1.0)));
        for (std::size_t i = 0; i < ySharp.data.size(); ++i)
            ySharp.data[i] = yCoarse.data[i] + strength * (ySharp.data[i] - yCoarse.data[i]);
        y.swap(ySharp.data);
        uFull = Raisr::resize(crop(uFull.data.data()), outWidth, outHeight);
        vFull = Raisr::resize(crop(vFull.data.data()), outWidth, outHeight);
    }

    const double mergedSigma = std::sqrt(lumaVariance(0.3) / (1.0 + (count - 1) * (1.0 - mergeStats.rejection)));
    // What clarity and sharpening below have to stay clear of. With the
    // measured noise the spatial step has taken most of it out: a fifth was
    // left on a plain wall of the ultrawide burst, more inside detail. (The
    // fitted estimate stays as it is: it was that much too low.)
    const double liftedSigma = mergedSigma * std::pow(brightness, 1 / 2.2) * (lumaSpectrum.valid ? 0.35 : 1.0);

    // Tone refinements, as for RAW: black and white points on the luma,
    // colour kept in proportion where shadows darken, a little more
    // saturation, and clarity in the mid-tones (less when noisy).
    if (options.blackPoint || options.whitePoint || options.saturation != 1.0) {
        ToneEnds ends;
        if (options.blackPoint || options.whitePoint) {
            std::vector<float> sample;
            int first, last;
            keptRange(outWidth, outHeight, options.keptShortSide, &first, &last);
            const bool landscape = outWidth >= outHeight;
            for (int row = 0; row < outHeight; row += 4)
                for (int x = (row / 4) % 4; x < outWidth; x += 4) {
                    const int s = landscape ? row : x;
                    if (s >= first && s < last) sample.push_back(y[std::size_t(row) * outWidth + x]);
                }
            ends = measureToneEnds(sample, options.blackPoint, options.whitePoint);
            if (stats) {
                stats->blackPoint = ends.blackPoint;
                stats->whiteScale = ends.whiteScale;
            }
        }
        const float saturation = float(std::max(0.0, options.saturation));
        // As for RAW: the tone ends move the smooth layer, detail unchanged.
        const std::vector<float> smooth = ends.blackPoint > 0 || ends.whiteScale > 1
                ? gaussianBlur(y, outWidth, outHeight, 2.0) : std::vector<float>();
        parallelFor(0, outHeight, [&](int row) {
            for (int x = 0; x < outWidth; ++x) {
                const std::size_t i = std::size_t(row) * outWidth + x;
                const float before = y[i];
                const float after = smooth.empty() ? ends(before) : ends(smooth[i]) + (before - smooth[i]);
                const float chroma = saturation * (after < before ? after / std::max(before, 1e-4f) : 1.0f);
                y[i] = after;
                uFull.data[i] *= chroma;
                vFull.data[i] *= chroma;
            }
        });
    }
    // Skin on and around faces gets a third of the clarity and less
    // sharpening: selfies are close-ups, where boosted pores, wrinkles and
    // stubble look harsh rather than detailed.
    std::vector<float> skin;
    if (!options.faces.empty() && !zoom.active()) {
        std::vector<FaceZone> zones;
        for (const std::array<float, 4> &f : options.faces) {
            const float x0 = f[0] * outWidth, x1 = f[2] * outWidth, y0 = f[1] * outHeight, y1 = f[3] * outHeight;
            if (x1 - x0 >= 8 && y1 - y0 >= 8)
                zones.push_back({0.5f * (x0 + x1), 0.5f * (y0 + y1), 0.5f * (x1 - x0), 0.5f * (y1 - y0)});
        }
        if (!zones.empty()) {
            skin.assign(y.size(), 0.0f);
            parallelFor(0, outHeight, [&](int row) {
                for (int x = 0; x < outWidth; ++x) {
                    const std::size_t i = std::size_t(row) * outWidth + x;
                    const float luma = y[i], cb = uFull.data[i], cr = vFull.data[i];
                    const float rgb[3] = {luma + 1.402f * cr, luma - 0.344136f * cb - 0.714136f * cr, luma + 1.772f * cb};
                    skin[i] = skinWeight(zones, x, row, rgb);
                }
            });
        }
    }
    if (options.clarity > 0) {
        const float clarity = float(options.clarity * std::max(0.3, std::min(1.0, 1.0 - liftedSigma / 0.03)));
        std::vector<float> clarityScale;
        if (!skin.empty()) {
            clarityScale.resize(skin.size());
            for (std::size_t i = 0; i < skin.size(); ++i) clarityScale[i] = 1.0f - 0.7f * skin[i];
        }
        applyClarity(y, outWidth, outHeight, clarity, [](std::size_t, float) {},
                     clarityScale.empty() ? nullptr : &clarityScale);
    }

    // Luma sharpening with coring above the merged noise, less in shadows.
    const float amount = float(std::max(0.0, options.sharpening) * std::max(0.2, std::min(0.55, 0.55 - 15.0 * liftedSigma)));
    const float coring = float(0.004 + 2.5 * liftedSigma);
    if (amount > 0) {
        const std::vector<float> blurred = gaussianBlur(y, outWidth, outHeight, 1.0);
        parallelFor(0, outHeight, [&](int row) {
            for (int x = 0; x < outWidth; ++x) {
                const std::size_t i = std::size_t(row) * outWidth + x;
                const float detail = y[i] - blurred[i];
                const float magnitude = std::abs(detail);
                const float cored = magnitude <= coring ? 0.0f : (magnitude - coring) * (detail < 0 ? -1.0f : 1.0f);
                const float shadow = std::max(0.3f, std::min(1.0f, (y[i] - 0.05f) / 0.2f));
                const float onSkin = skin.empty() ? 1.0f : 1.0f - 0.4f * skin[i];
                y[i] += amount * shadow * onSkin * cored;
            }
        });
    }

    // White balance towards neutral: the ISP's own balance leaves casts
    // (front camera: a pink white ceiling, R/G 1.30 and B/G 0.96; under warm
    // lamps R/G up to 1.6). Near-neutral mid-tones are averaged in linear
    // light, weighted towards the greyest and leaving faces out (skin is not
    // a cast); red and blue are then moved 60% of the way to green, so a warm
    // room keeps some of its mood. Needs enough near-neutral surfaces: a
    // uniformly coloured subject is never "corrected".
    float channelGain[3] = {1.0f, 1.0f, 1.0f};
    {
        const Curve &c = curve();
        const bool faceMask = !options.faces.empty() && !zoom.active();
        auto inFace = [&](int x, int row) {
            for (const std::array<float, 4> &f : options.faces)
                if (x >= f[0] * outWidth && x < f[2] * outWidth && row >= f[1] * outHeight && row < f[3] * outHeight)
                    return true;
            return false;
        };
        double red = 0, green = 0, blue = 0, weightSum = 0;
        long considered = 0;
        for (int row = 0; row < outHeight; row += 3) {
            for (int x = (row / 3) % 3; x < outWidth; x += 3) {
                const std::size_t i = std::size_t(row) * outWidth + x;
                const float luma = y[i], cb = uFull.data[i], cr = vFull.data[i];
                if (luma < 0.2f || luma > 0.85f) continue;
                const float chroma = std::sqrt(cb * cb + cr * cr);
                if (faceMask && inFace(x, row)) continue;
                ++considered;
                // Wide enough that the grey surfaces under a strong lamp
                // (themselves orange) still count.
                const double w = 1.0 / (1.0 + std::pow(chroma / 0.12, 2.0));
                red += w * c.toLinear(std::max(0.0f, std::min(1.0f, luma + 1.402f * cr)));
                green += w * c.toLinear(std::max(0.0f, std::min(1.0f, luma - 0.344136f * cb - 0.714136f * cr)));
                blue += w * c.toLinear(std::max(0.0f, std::min(1.0f, luma + 1.772f * cb)));
                weightSum += w;
            }
        }
        if (considered > 200 && weightSum > 0.3 * considered && red > 0 && green > 0 && blue > 0) {
            auto gain = [](double ratio) {
                // A 3% deadband, then 60% of the way, at most 1.6x either way.
                if (ratio > 0.97 && ratio < 1.03) return 1.0f;
                return float(std::max(0.62, std::min(1.6, std::pow(1.0 / ratio, 0.6))));
            };
            channelGain[0] = gain(red / green);
            channelGain[2] = gain(blue / green);
        }
    }
    const bool castCorrection = channelGain[0] != 1.0f || channelGain[2] != 1.0f;

    // Full-range BT.601 (JFIF), as camera YUV_420_888 is delivered.
    output.width = outWidth;
    output.height = outHeight;
    output.rgb.resize(std::size_t(outWidth) * outHeight * 3);
    parallelFor(0, outHeight, [&](int row) {
        for (int x = 0; x < outWidth; ++x) {
            const std::size_t i = std::size_t(row) * outWidth + x;
            const float luma = y[i], cb = uFull.data[i], cr = vFull.data[i];
            float rgb[3] = {luma + 1.402f * cr, luma - 0.344136f * cb - 0.714136f * cr, luma + 1.772f * cb};
            if (castCorrection) {
                const Curve &c = curve();
                for (int k = 0; k < 3; k += 2)
                    if (channelGain[k] != 1.0f)
                        rgb[k] = c.toGamma(c.toLinear(std::max(0.0f, std::min(1.0f, rgb[k]))) * channelGain[k]);
            }
            for (int k = 0; k < 3; ++k)
                output.rgb[i * 3 + k] = uint8_t(std::max(0, std::min(255, int(rgb[k] * 255.0f + 0.5f))));
        }
    });
    lap(2);
    if (stats) {
        stats->rejection = mergeStats.rejection;
        stats->lumaNoise = std::sqrt(lumaVariance(0.3));
        stats->chromaNoise = std::sqrt(chromaSpectrum.valid ? chromaSpectrum.variance(0.3)
                                                            : chromaNoise.meanVariance(0.5));
        stats->severity = severity;
    }
    return output;
}

}
