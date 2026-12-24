// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Exports training data for the burst denoiser from saved burst frames
// (Pictures/ProCam/*_burstN.json + .raw16, "keep burst frames" on). For
// every burst it aligns all frames to the sharpest one, as the renderer does,
// and writes temporal merges of the first k frames (k = 1, 2, 4, ... below
// the frame count) and of all frames, with the spatial denoise off, as
// linear CFA planes (black 0, white 1) in float16 .npy files of shape
// (4, height/2, width/2). For comparison, every level below the full merge is
// also written with the renderer's spatial denoise (k<N>_spatial.npy, same
// strength as RawPipeline::renderImage would use for that many frames).
// k<N>_tiles.npy / full_tiles.npy hold each merge's effective frame count per
// tile (MergeStats::tileFrames). meta.json has the noise model and merge
// stats.
//
// Every level below the full merge also gets a target that shares no frame
// with it (k<N>_target.npy): the average of the frames the level left out,
// on the reference's grid. The full merge keeps much of the reference frame
// (about 40 % of its noise in a 15 frame burst, and more of the first k
// frames' together), so as a target it teaches a network to keep that share
// of the input's noise. See independentTargets() below; k<N>_target_tiles.npy
// says per tile how much of the target is such an average.
//
//   burstpairs [--max-frames N] <burst folder> <output folder> [stem...]
#include "../../src/rawframecheck.h"
#include "../../src/rawpipeline.h"
#include "../../src/rawpipelinemath.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>
#include <QSaveFile>
#include <QTemporaryFile>
#include <QTextStream>
#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <stdexcept>

using namespace RawPipeline;

namespace {

QTextStream out(stdout);

double number(const QJsonObject &m, const char *key)
{
    const QJsonValue v = m.value(QLatin1String(key));
    return v.isString() ? v.toString().toDouble() : v.toDouble();
}

// The sidecars name the frame's path on the phone: read it from next to the
// sidecar instead.
QJsonObject loadLocalFrame(const QString &sidecar, BayerFrame *frame)
{
    QFile file(sidecar);
    if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("Cannot read sidecar");
    QJsonObject m = QJsonDocument::fromJson(file.readAll()).object();
    const QFileInfo info(sidecar);
    m.insert(QStringLiteral("raw_path"), info.absolutePath() + QLatin1Char('/') + info.completeBaseName()
             + QStringLiteral(".raw16"));
    QTemporaryFile local;
    if (!local.open() || local.write(QJsonDocument(m).toJson(QJsonDocument::Compact)) <= 0)
        throw std::runtime_error("Cannot write temporary sidecar");
    local.close();
    return loadRawFrame(local.fileName(), frame);
}

bool writeNpy(const QString &path, const Planes &planes)
{
    const QString shape = QStringLiteral("(4, %1, %2)").arg(planes.height).arg(planes.width);
    QByteArray header = QStringLiteral("{'descr': '<f2', 'fortran_order': False, 'shape': %1, }")
            .arg(shape).toLatin1();
    // Magic (6) + version (2) + length (2) + header, padded to 64 with '\n'.
    while ((10 + header.size() + 1) % 64) header.append(' ');
    header.append('\n');
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QByteArray prefix("\x93NUMPY\x01\x00", 8);
    prefix.append(char(header.size() & 0xff)).append(char(header.size() >> 8));
    file.write(prefix);
    file.write(header);
    std::vector<_Float16> row(std::size_t(planes.width));
    for (int k = 0; k < 4; ++k) {
        for (int y = 0; y < planes.height; ++y) {
            const float *src = &planes.phase[k][std::size_t(y) * planes.width];
            for (int x = 0; x < planes.width; ++x) row[x] = _Float16(src[x] / planes.clip);
            file.write(reinterpret_cast<const char *>(row.data()), qint64(row.size() * sizeof(_Float16)));
        }
    }
    return file.commit();
}

// The merge's effective frame count per tile (MergeStats::tileFrames) as a
// float32 .npy of shape (tilesY, tilesX).
bool writeTilesNpy(const QString &path, const MergeStats &stats)
{
    QByteArray header = QStringLiteral("{'descr': '<f4', 'fortran_order': False, 'shape': (%1, %2), }")
            .arg(stats.tilesY).arg(stats.tilesX).toLatin1();
    while ((10 + header.size() + 1) % 64) header.append(' ');
    header.append('\n');
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QByteArray prefix("\x93NUMPY\x01\x00", 8);
    prefix.append(char(header.size() & 0xff)).append(char(header.size() >> 8));
    file.write(prefix);
    file.write(header);
    file.write(reinterpret_cast<const char *>(stats.tileFrames.data()), qint64(stats.tileFrames.size() * sizeof(float)));
    return file.commit();
}

QJsonArray toArray(const std::array<double, 4> &values)
{
    QJsonArray a;
    for (double v : values) a.append(v);
    return a;
}

// --- Independent targets -------------------------------------------------------
//
// For a level (the merge of frames 0 .. k-1, frame 0 the reference) the
// average of frames k .. N-1 on the reference's grid. Nothing of frames
// 0 .. k-1 enters it, so its noise is independent of the level's.
//
// The merge places each frame's tiles at whole-pixel offsets and leaves the
// sub-pixel rest to its Wiener weights, which fall back on the reference; a
// target must not. Here each tile is read at its full offset, whole pixels
// and sub-pixel rest as steadyAlignment() leaves them (the alignment's own
// offsets follow the reference's noise where a tile has no structure, and an
// average of tiles placed that way carried 3 to 19 % of that noise and lost
// fine detail), the sub-pixel part through a 16 tap windowed sinc
// (flat to 0.8 of the planes' Nyquist frequency). What the kernel loses
// above that depends on the shift (all of the Nyquist frequency at half a
// pixel) and is known, so per coefficient the frames are combined by it:
// sum(g a) / sum(g^2) has the full response as long as some frame has it.
//
// Checked against frames held back as truth (BURSTPAIRS_TARGET_END; the
// scripts are in ProCam-data/models/indep/tools): on tripod bursts a target
// carries 0.5 to 2 % of its level's noise (the full merge: 40 to 96 %) and
// all of the fine detail; on copies of those bursts with every frame moved
// by a known sub-pixel amount 1 to 4 %, with 95 % or more of the detail up
// to 0.9 of the Nyquist frequency.
//
// A frame may still not show what the reference does (something moved,
// detail no shift recovers, a light changed). Per tile and frame, in three
// frequency bands, the power of its difference to the reference frame is
// compared with what noise alone gives (the model's variance, times the
// frame's typical ratio over the picture, which absorbs an imprecise noise
// model); a frame clearly above that is left out of the band and of the
// finer ones. The test pools hundreds of coefficients and only acts far
// outside the noise's own spread, so it hardly selects frames by their noise
// (per-coefficient Wiener weights would pull the average some 9 % towards
// the reference's noise). Where less than one frame's worth remains the band
// is filled from the level itself, i.e. the target asks for no change there:
// strong detail that no frame matches closely enough is far above the noise
// anyway. (One frame is enough for a target; asking for two made every
// chance rejection among two frames let the level in: 11 % of its noise.)
//
// The tiles are the merge's, but windowed before the transform too (the root
// of its window each time), which keeps the bands apart.
// confidence: per level 6 x tilesY x tilesX floats, per band the share of
// the average (0 .. 1), then per band the frames in it.

const int TargetBands = 3;
const int ShiftTaps = 16;
const int ShiftSteps = 128;

struct TargetTables {
    float window[MergeTileSize];
    uint8_t band[256];
    int bandSize[TargetBands];
    float tolerance[TargetBands];
    // Per sub-pixel fraction i / ShiftSteps: the kernel (for the samples
    // -7 .. 8 around the whole pixel) and its gain per DFT bin.
    float taps[ShiftSteps + 1][ShiftTaps];
    float gain[ShiftSteps + 1][16];
    TargetTables()
    {
        std::fill(bandSize, bandSize + TargetBands, 0);
        // The root of the merge's window: sqrt(0.5 - 0.5 cos(2 pi (i + 0.5) / 16)).
        for (int i = 0; i < 16; ++i) window[i] = float(std::sin(M_PI * (i + 0.5) / 16));
        for (int ky = 0; ky < 16; ++ky) {
            for (int kx = 0; kx < 16; ++kx) {
                const double fx = std::min(kx, 16 - kx), fy = std::min(ky, 16 - ky);
                const double r = std::sqrt(fx * fx + fy * fy);
                const int b = r <= 2.5 ? 0 : r <= 5.5 ? 1 : 2;
                band[ky * 16 + kx] = uint8_t(b);
                ++bandSize[b];
            }
        }
        // The ratio's own spread from noise is 1 / sqrt(independent
        // coefficients x 4 phases), and the window leaves 4 / 9 of them
        // independent: 3.5 of those, at least a fifth.
        for (int b = 0; b < TargetBands; ++b)
            tolerance[b] = float(std::max(0.2, 3.5 / std::sqrt(4.0 * bandSize[b] * 4.0 / 9.0)));
        // Kaiser (beta 5) windowed sinc.
        auto bessel = [](double x) {
            double sum = 1, term = 1;
            for (int k = 1; k < 30; ++k) {
                term *= (x / (2 * k)) * (x / (2 * k));
                sum += term;
            }
            return sum;
        };
        const int half = ShiftTaps / 2;
        for (int step = 0; step <= ShiftSteps; ++step) {
            const double a = double(step) / ShiftSteps;
            double t[ShiftTaps], total = 0;
            for (int n = 0; n < ShiftTaps; ++n) {
                const double x = n - (half - 1) - a;
                const double sinc = std::abs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
                const double inside = 1 - (x / half) * (x / half);
                t[n] = inside > 0 ? sinc * bessel(5.0 * std::sqrt(inside)) / bessel(5.0) : 0.0;
                total += t[n];
            }
            for (int n = 0; n < ShiftTaps; ++n) taps[step][n] = float(t[n] / total);
            for (int k = 0; k < 16; ++k) {
                const double nu = (k < 8 ? k : k - 16) / 16.0;
                double re = 0;
                // The response with the ideal shift's phase taken out.
                for (int n = 0; n < ShiftTaps; ++n)
                    re += t[n] / total * std::cos(2 * M_PI * nu * (n - (half - 1) - a));
                gain[step][k] = float(std::max(0.0, std::min(1.0, re)));
            }
        }
    }
};

const TargetTables &targetTables()
{
    static const TargetTables instance;
    return instance;
}

inline int reflectIndex(int p, int size)
{
    if (p < 0) p = -p - 1;
    if (p >= size) p = 2 * size - 1 - p;
    return std::max(0, std::min(size - 1, p));
}

// A 16x16 tile of a plane at (ox + fx, oy + fy); steps: the fractions used
// (TargetTables::gain index per axis).
void loadShiftedTile(const std::vector<float> &plane, int width, int height, int ox, int oy, float fx, float fy,
                     float *tile, int *steps)
{
    const TargetTables &tables = targetTables();
    int base[2], step[2];
    const float f[2] = {fx, fy};
    for (int axis = 0; axis < 2; ++axis) {
        base[axis] = int(std::floor(f[axis]));
        step[axis] = int(std::lround((f[axis] - base[axis]) * ShiftSteps));
        if (step[axis] == ShiftSteps) {
            step[axis] = 0;
            ++base[axis];
        }
        steps[axis] = step[axis];
    }
    const int half = ShiftTaps / 2;
    const int x0 = ox + base[0], y0 = oy + base[1];
    // Rows y0 - 7 .. y0 + 23 when filtering vertically, else y0 .. y0 + 15.
    const int rowFirst = step[1] ? y0 - (half - 1) : y0, rows = step[1] ? 16 + ShiftTaps - 1 : 16;
    float temp[16 + ShiftTaps - 1][16];
    const float *tx = tables.taps[step[0]], *ty = tables.taps[step[1]];
    const bool insideX = x0 - (half - 1) >= 0 && x0 + 16 + half <= width;
    for (int r = 0; r < rows; ++r) {
        const float *row = &plane[std::size_t(reflectIndex(rowFirst + r, height)) * width];
        if (!step[0]) {
            for (int x = 0; x < 16; ++x) temp[r][x] = row[insideX ? x0 + x : reflectIndex(x0 + x, width)];
        } else if (insideX) {
            const float *first = row + x0 - (half - 1);
            for (int x = 0; x < 16; ++x) {
                float sum = 0;
                for (int n = 0; n < ShiftTaps; ++n) sum += tx[n] * first[x + n];
                temp[r][x] = sum;
            }
        } else {
            for (int x = 0; x < 16; ++x) {
                float sum = 0;
                for (int n = 0; n < ShiftTaps; ++n) sum += tx[n] * row[reflectIndex(x0 + x + n - (half - 1), width)];
                temp[r][x] = sum;
            }
        }
    }
    if (!step[1]) {
        for (int y = 0; y < 16; ++y) std::copy(temp[y], temp[y] + 16, tile + y * 16);
        return;
    }
    for (int y = 0; y < 16; ++y) {
        float *out = tile + y * 16;
        std::fill(out, out + 16, 0.0f);
        for (int n = 0; n < ShiftTaps; ++n) {
            const float w = ty[n];
            const float *in = temp[y + n];
            for (int x = 0; x < 16; ++x) out[x] += w * in[x];
        }
    }
}

// The spectra (unnormalised DFT) of the four windowed phase tiles at
// (ox + fx, oy + fy); means: of the plain tiles; steps: as loadShiftedTile.
void tileSpectra(const Planes &planes, int ox, int oy, float fx, float fy, float (*re)[256], float (*im)[256],
                 float *means, int *steps)
{
    const float *window = targetTables().window;
    int unused[2];
    for (int p = 0; p < 4; ++p) {
        loadShiftedTile(planes.phase[p], planes.width, planes.height, ox, oy, fx, fy, re[p], steps ? steps : unused);
        double sum = 0;
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) {
                sum += re[p][y * 16 + x];
                re[p][y * 16 + x] *= window[y] * window[x];
            }
        std::fill(im[p], im[p] + 256, 0.0f);
        fft16x16(re[p], im[p], false);
        if (means) means[p] = float(sum / 256);
    }
}

// Per band: the power of (reference - alternate) over what noise gives,
// sigma2 (1 + g^2) per coefficient for an alternate read with gains g.
void bandRatios(const float (*rr)[256], const float (*ri)[256], const float (*ar)[256], const float (*ai)[256],
                const float *sigma2, const float *gain2, float *ratios)
{
    const TargetTables &tables = targetTables();
    double sums[TargetBands] = {0, 0, 0}, expected[TargetBands] = {0, 0, 0};
    for (int i = 0; i < 256; ++i) expected[tables.band[i]] += 1.0 + gain2[i];
    for (int p = 0; p < 4; ++p) {
        float band[TargetBands] = {0, 0, 0};
        for (int i = 0; i < 256; ++i) {
            const float dr = rr[p][i] - ar[p][i], di = ri[p][i] - ai[p][i];
            band[tables.band[i]] += dr * dr + di * di;
        }
        for (int b = 0; b < TargetBands; ++b) sums[b] += band[b] / sigma2[p];
    }
    for (int b = 0; b < TargetBands; ++b) ratios[b] = float(sums[b] / (4.0 * expected[b]));
}

struct TargetOptions {
    bool subpixel = true; // false: whole pixels only
    int sign = 1;         // of the shift (-1 only to test the convention)
    bool reject = true;
    int lastFrame = -1; // use frames below this only (to keep some as truth in tests); -1: all
};

// planes: every frame at the reference's exposure, the reference first.
// levels: frame counts k (each below the frame count), inputs: their merges.
void independentTargets(const std::vector<Planes> &planes, const std::vector<Alignment> &alignments,
                        const NoiseModel &noise, const std::vector<int> &levels, const std::vector<Planes> &inputs,
                        const TargetOptions &options, std::vector<Planes> *targets,
                        std::vector<std::vector<float>> *confidence, QJsonObject *info)
{
    const TargetTables &tables = targetTables();
    const Planes &reference = planes[0];
    const int width = reference.width, height = reference.height;
    const int tilesX = mergeTileCount(width), tilesY = mergeTileCount(height);
    const int count = options.lastFrame > 0 ? std::min(int(planes.size()), options.lastFrame) : int(planes.size());
    const int levelCount = int(levels.size());

    auto sigmas = [&](const float *means, float *sigma2) {
        // Of a coefficient of the windowed tile: the window's squares sum to 64.
        for (int p = 0; p < 4; ++p) sigma2[p] = float(noise.variance(p, means[p]) * 64.0);
    };
    // The alternate's tile spectra on the reference's grid, and the gain
    // (and its square) its shift left per coefficient.
    auto alternate = [&](int z, int tx, int ty, float (*ar)[256], float (*ai)[256], float *gain, float *gain2) {
        const Alignment &alignment = alignments[z - 1];
        const TileOffset offset = alignment.tilesX == tilesX && alignment.tilesY == tilesY ? alignment.at(tx, ty)
                                                                                         : TileOffset();
        const float fx = options.subpixel ? options.sign * offset.fx : 0.0f;
        const float fy = options.subpixel ? options.sign * offset.fy : 0.0f;
        int steps[2];
        tileSpectra(planes[z], tx * MergeTileStride - MergeTileStride + offset.dx,
                    ty * MergeTileStride - MergeTileStride + offset.dy, fx, fy, ar, ai, nullptr, steps);
        const float *gx = tables.gain[steps[0]], *gy = tables.gain[steps[1]];
        for (int ky = 0; ky < 16; ++ky)
            for (int kx = 0; kx < 16; ++kx) {
                const float g = gx[kx] * gy[ky];
                gain[ky * 16 + kx] = g;
                gain2[ky * 16 + kx] = g * g;
            }
    };

    // Each frame's typical ratio per band, on every 4th tile each way.
    const int sampleX = (tilesX + 3) / 4, sampleY = (tilesY + 3) / 4;
    std::vector<float> samples(std::size_t(count) * TargetBands * sampleX * sampleY, 1.0f);
    parallelFor(0, sampleY, [&](int sy) {
        float rr[4][256], ri[4][256], ar[4][256], ai[4][256], means[4], sigma2[4], ratios[TargetBands];
        float gain[256], gain2[256];
        for (int sx = 0; sx < sampleX; ++sx) {
            const int tx = sx * 4, ty = sy * 4;
            tileSpectra(reference, tx * MergeTileStride - MergeTileStride, ty * MergeTileStride - MergeTileStride,
                        0, 0, rr, ri, means, nullptr);
            sigmas(means, sigma2);
            for (int z = 1; z < count; ++z) {
                alternate(z, tx, ty, ar, ai, gain, gain2);
                bandRatios(rr, ri, ar, ai, sigma2, gain2, ratios);
                for (int b = 0; b < TargetBands; ++b)
                    samples[((std::size_t(z) * TargetBands + b) * sampleY + sy) * sampleX + sx] = ratios[b];
            }
        }
    });
    std::vector<float> typical(std::size_t(count) * TargetBands, 1.0f);
    QJsonArray typicalInfo;
    for (int z = 1; z < count; ++z) {
        QJsonArray frame;
        for (int b = 0; b < TargetBands; ++b) {
            float *first = &samples[(std::size_t(z) * TargetBands + b) * sampleY * sampleX];
            const std::size_t n = std::size_t(sampleX) * sampleY;
            std::nth_element(first, first + n / 2, first + n);
            const float median = first[n / 2];
            frame.append(std::round(median * 1000.0) / 1000.0);
            // A frame that is off over most of the picture is not noise.
            typical[std::size_t(z) * TargetBands + b] = std::max(0.8f, std::min(1.3f, median));
        }
        typicalInfo.append(frame);
    }

    targets->assign(levelCount, Planes());
    confidence->assign(levelCount, std::vector<float>(std::size_t(2 * TargetBands) * tilesX * tilesY, 0.0f));
    for (Planes &target : *targets) {
        target.width = width;
        target.height = height;
        target.clip = reference.clip;
        for (int p = 0; p < 4; ++p) target.phase[p].assign(std::size_t(width) * height, 0.0f);
    }
    std::vector<double> rowKept(std::size_t(tilesY) * levelCount * TargetBands, 0.0);
    // Tile rows two apart never overlap, so each pass can run in parallel.
    for (int pass = 0; pass < 2; ++pass) {
        parallelFor(0, (tilesY + 1 - pass) / 2, [&](int index) {
            const int ty = 2 * index + pass;
            float rr[4][256], ri[4][256], ar[4][256], ai[4][256], means[4], sigma2[4], ratios[TargetBands];
            float gain[256], gain2[256];
            // Per level: sum(w g a) per phase, sum(w g^2), and per band sum(w).
            std::vector<float> sumR(std::size_t(levelCount) * 4 * 256), sumI(std::size_t(levelCount) * 4 * 256);
            std::vector<float> sumGain2(std::size_t(levelCount) * 256);
            std::vector<float> weightSum(std::size_t(levelCount) * TargetBands);
            for (int tx = 0; tx < tilesX; ++tx) {
                const int ox = tx * MergeTileStride - MergeTileStride, oy = ty * MergeTileStride - MergeTileStride;
                tileSpectra(reference, ox, oy, 0, 0, rr, ri, means, nullptr);
                sigmas(means, sigma2);
                std::fill(sumR.begin(), sumR.end(), 0.0f);
                std::fill(sumI.begin(), sumI.end(), 0.0f);
                std::fill(sumGain2.begin(), sumGain2.end(), 0.0f);
                std::fill(weightSum.begin(), weightSum.end(), 0.0f);
                for (int z = levels.front(); z < count; ++z) {
                    alternate(z, tx, ty, ar, ai, gain, gain2);
                    float weight[TargetBands] = {1, 1, 1};
                    if (options.reject) {
                        bandRatios(rr, ri, ar, ai, sigma2, gain2, ratios);
                        for (int b = 0; b < TargetBands; ++b) {
                            const float excess = std::max(0.0f, ratios[b] / typical[std::size_t(z) * TargetBands + b] - 1.0f)
                                    / tables.tolerance[b];
                            const float e2 = excess * excess;
                            weight[b] = 1.0f / (1.0f + e2 * e2);
                            // A frame that differs coarsely (a light
                            // changed, something moved) shows something
                            // else in its fine detail too, even where
                            // that is lost in the noise.
                            if (b > 0) weight[b] = std::min(weight[b], weight[b - 1]);
                        }
                    }
                    float weighted[256], weighted2[256];
                    for (int i = 0; i < 256; ++i) {
                        const float w = weight[tables.band[i]];
                        weighted[i] = w * gain[i];
                        weighted2[i] = w * gain2[i];
                    }
                    for (int l = 0; l < levelCount; ++l) {
                        if (z < levels[l]) continue;
                        float *accR = &sumR[std::size_t(l) * 4 * 256], *accI = &sumI[std::size_t(l) * 4 * 256];
                        for (int p = 0; p < 4; ++p)
                            for (int i = 0; i < 256; ++i) {
                                accR[p * 256 + i] += weighted[i] * ar[p][i];
                                accI[p * 256 + i] += weighted[i] * ai[p][i];
                            }
                        float *accGain2 = &sumGain2[std::size_t(l) * 256];
                        for (int i = 0; i < 256; ++i) accGain2[i] += weighted2[i];
                        for (int b = 0; b < TargetBands; ++b) weightSum[std::size_t(l) * TargetBands + b] += weight[b];
                    }
                }
                for (int l = 0; l < levelCount; ++l) {
                    // The level itself where too little is left.
                    tileSpectra(inputs[l], ox, oy, 0, 0, ar, ai, nullptr, nullptr);
                    const float enough = count > levels[l] ? 1.0f : 0.0f;
                    float share[TargetBands], sums[TargetBands];
                    for (int b = 0; b < TargetBands; ++b) {
                        sums[b] = weightSum[std::size_t(l) * TargetBands + b];
                        share[b] = enough > 0 && sums[b] > 1e-6f ? std::min(1.0f, sums[b] / enough) : 0.0f;
                        std::vector<float> &c = (*confidence)[l];
                        c[(std::size_t(b) * tilesY + ty) * tilesX + tx] = share[b];
                        c[(std::size_t(TargetBands + b) * tilesY + ty) * tilesX + tx] = sums[b];
                        rowKept[(std::size_t(ty) * levelCount + l) * TargetBands + b] += share[b];
                    }
                    const float *accR = &sumR[std::size_t(l) * 4 * 256], *accI = &sumI[std::size_t(l) * 4 * 256];
                    const float *accGain2 = &sumGain2[std::size_t(l) * 256];
                    float scale[256];
                    for (int i = 0; i < 256; ++i) {
                        const int b = tables.band[i];
                        // sum(w g a) / sum(w g^2); where every frame lost
                        // most of a coefficient, no more than twice its
                        // noise.
                        scale[i] = share[b] > 0 ? share[b] / std::max(accGain2[i], 0.25f * sums[b]) : 0.0f;
                    }
                    for (int p = 0; p < 4; ++p) {
                        for (int i = 0; i < 256; ++i) {
                            const float keep = 1.0f - share[tables.band[i]];
                            ar[p][i] = scale[i] * accR[p * 256 + i] + keep * ar[p][i];
                            ai[p][i] = scale[i] * accI[p * 256 + i] + keep * ai[p][i];
                        }
                        fft16x16(ar[p], ai[p], true);
                        std::vector<float> &plane = (*targets)[l].phase[p];
                        for (int y = 0; y < 16; ++y) {
                            const int py = oy + y;
                            if (py < 0 || py >= height) continue;
                            const float wy = tables.window[y] / 256.0f;
                            float *row = &plane[std::size_t(py) * width];
                            for (int x = 0; x < 16; ++x) {
                                const int px = ox + x;
                                if (px < 0 || px >= width) continue;
                                row[px] += ar[p][y * 16 + x] * wy * tables.window[x];
                            }
                        }
                    }
                }
            }
        });
    }
    QJsonArray keptInfo;
    for (int l = 0; l < levelCount; ++l) {
        QJsonArray level;
        for (int b = 0; b < TargetBands; ++b) {
            double sum = 0;
            for (int ty = 0; ty < tilesY; ++ty) sum += rowKept[(std::size_t(ty) * levelCount + l) * TargetBands + b];
            level.append(std::round(sum / (double(tilesX) * tilesY) * 1000.0) / 1000.0);
        }
        keptInfo.append(level);
    }
    // Per frame (after the reference) and band: its median difference to the
    // reference over the noise's; 1 where the noise model holds.
    info->insert(QStringLiteral("frame_ratio"), typicalInfo);
    // Per level and band: the share of the target that is the average.
    info->insert(QStringLiteral("share"), keptInfo);
}

// float32 .npy of shape (6, tilesY, tilesX): independentTargets() confidence.
bool writeConfidenceNpy(const QString &path, const std::vector<float> &values, int tilesX, int tilesY)
{
    QByteArray header = QStringLiteral("{'descr': '<f4', 'fortran_order': False, 'shape': (%1, %2, %3), }")
            .arg(2 * TargetBands).arg(tilesY).arg(tilesX).toLatin1();
    while ((10 + header.size() + 1) % 64) header.append(' ');
    header.append('\n');
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) return false;
    QByteArray prefix("\x93NUMPY\x01\x00", 8);
    prefix.append(char(header.size() & 0xff)).append(char(header.size() >> 8));
    file.write(prefix);
    file.write(header);
    file.write(reinterpret_cast<const char *>(values.data()), qint64(values.size() * sizeof(float)));
    return file.commit();
}

bool exportBurst(const QString &stem, const QStringList &sidecars, const QString &target, int maxFrames)
{
    QElapsedTimer timer;
    timer.start();
    std::vector<std::unique_ptr<BayerFrame>> frames;
    std::vector<QJsonObject> metadata;
    for (const QString &path : sidecars) {
        std::unique_ptr<BayerFrame> frame(new BayerFrame);
        QJsonObject m;
        try {
            m = loadLocalFrame(path, frame.get());
        } catch (const std::exception &e) {
            out << stem << ": skipping " << QFileInfo(path).fileName() << ": " << e.what() << Qt::endl;
            continue;
        }
        if (!rawFrameDamage(frame->pixels.data(), frame->width, frame->height, frame->black.data()).isEmpty()) {
            out << stem << ": skipping damaged " << QFileInfo(path).fileName() << Qt::endl;
            continue;
        }
        if (!frames.empty() && (frame->width != frames[0]->width || frame->height != frames[0]->height
                                || frame->cfa != frames[0]->cfa)) {
            out << stem << ": skipping " << QFileInfo(path).fileName() << ": geometry differs" << Qt::endl;
            continue;
        }
        frames.push_back(std::move(frame));
        metadata.push_back(m);
    }

    // As the renderer: frames more than 25% off the requested exposure are
    // late preview frames.
    std::vector<double> exposures;
    for (const QJsonObject &m : metadata) {
        const double t = number(m, "exposure_time_ns"), iso = number(m, "iso");
        exposures.push_back(t > 0 && iso > 0 ? t * iso : 1.0);
    }
    if (!frames.empty()) {
        double requested = number(metadata[0], "exposure_time_requested_ns")
                * number(metadata[0], "sensor_sensitivity_requested");
        if (!(requested > 0)) {
            std::vector<double> sorted = exposures;
            std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
            requested = sorted[sorted.size() / 2];
        }
        std::size_t kept = 0;
        for (std::size_t i = 0; i < frames.size(); ++i) {
            const double ratio = exposures[i] / requested;
            if (ratio < 0.8 || ratio > 1.25) continue;
            frames[kept].swap(frames[i]);
            std::swap(metadata[kept], metadata[i]);
            std::swap(exposures[kept], exposures[i]);
            ++kept;
        }
        frames.resize(kept);
        metadata.resize(kept);
        exposures.resize(kept);
    }
    if (maxFrames > 0 && int(frames.size()) > maxFrames) {
        frames.resize(maxFrames);
        metadata.resize(maxFrames);
        exposures.resize(maxFrames);
    }
    const int count = int(frames.size());
    if (count < 2) {
        out << stem << ": fewer than 2 usable frames, skipped" << Qt::endl;
        return false;
    }

    // Reference: the sharpest frame, moved to the front.
    int reference = 0;
    double best = -1;
    for (int i = 0; i < count; ++i) {
        const std::vector<float> gray = greenImage(*frames[i], exposures[0] / exposures[i]);
        const double s = sharpness(gray, frames[i]->width / 2, frames[i]->height / 2);
        if (s > best) {
            best = s;
            reference = i;
        }
    }
    std::swap(frames[0], frames[reference]);
    std::swap(metadata[0], metadata[reference]);
    std::swap(exposures[0], exposures[reference]);
    std::vector<double> gains(count);
    for (int i = 0; i < count; ++i) gains[i] = exposures[0] / exposures[i];
    const int planeWidth = frames[0]->width / 2, planeHeight = frames[0]->height / 2;
    const std::vector<float> referenceGray = greenImage(*frames[0], 1.0);
    std::vector<Alignment> alignments;
    for (int i = 1; i < count; ++i)
        alignments.push_back(align(referenceGray, greenImage(*frames[i], gains[i]), planeWidth, planeHeight));

    // Noise: the HAL profile if it agrees with the image, as the renderer.
    const NoiseModel measured = estimateNoise(toPlanes(*frames[0], 1.0));
    NoiseModel noise = measured;
    QString noiseSource = QStringLiteral("measured");
    std::vector<double> profileValues;
    for (const QJsonValue &v : metadata[0].value(QStringLiteral("noise_profile")).toArray())
        profileValues.push_back(v.toDouble());
    NoiseModel profile;
    if (noiseFromProfile(profileValues, &profile)) {
        const double ratio = profile.meanVariance(0.1) / measured.meanVariance(0.1);
        if (ratio > 1.0 / 3 && ratio < 3) {
            noise = profile;
            noiseSource = QStringLiteral("profile");
        }
    }

    // As the renderer: tiles without structure take the motion of those
    // around them, and frames that did not move are averaged in further.
    // BURSTPAIRS_PLAIN_ALIGNMENT=1: neither (the merge before 2026-12-20).
    std::vector<AlignmentSupport> support(alignments.size());
    std::vector<float> steady(alignments.size(), 1.0f);
    QJsonArray motionInfo;
    if (qgetenv("BURSTPAIRS_PLAIN_ALIGNMENT") != "1") {
        const std::vector<float> greenVariance = greenTileVariance(tileLevels(referenceGray, planeWidth, planeHeight),
                                                                   noise, frames[0]->cfa);
        for (std::size_t i = 0; i < alignments.size(); ++i) steadyAlignment(&alignments[i], greenVariance, &support[i]);
        steady = steadyStrength(support);
        // A frame nothing is known about keeps its offsets; their sub-pixel
        // parts follow the reference's noise and are not for the targets.
        for (std::size_t i = 0; i < alignments.size(); ++i)
            if (support[i].shift < 0)
                for (TileOffset &offset : alignments[i].offsets) offset.fx = offset.fy = 0;
    }
    for (std::size_t i = 0; i < alignments.size(); ++i) {
        // Per frame after the reference: its largest shift (plane pixels,
        // -1 without a fit), the tiles the fit rests on, the share of tiles
        // whose offset was replaced, and the merge strength factor.
        QJsonObject frame;
        frame.insert(QStringLiteral("shift"), std::round(support[i].shift * 1000) / 1000);
        frame.insert(QStringLiteral("tiles"), support[i].fitted);
        frame.insert(QStringLiteral("replaced"), std::round(1000.0 * support[i].replaced / alignments[i].offsets.size()) / 1000);
        frame.insert(QStringLiteral("steady"), std::round(steady[i] * 100) / 100);
        motionInfo.append(frame);
    }

    // The renderer's settings for this capture (capture sidecar).
    double targetGain = 1.0, exposure = 1.0;
    {
        QFile capture(QFileInfo(sidecars.value(0)).absolutePath() + QLatin1Char('/') + stem + QStringLiteral(".json"));
        if (capture.open(QIODevice::ReadOnly)) {
            const QJsonObject c = QJsonDocument::fromJson(capture.readAll()).object();
            const QString text = QString::fromUtf8(QJsonDocument(c).toJson(QJsonDocument::Compact));
            static const QRegularExpression gain(QStringLiteral("\"target_gain\":([0-9.eE+-]+)"));
            const QRegularExpressionMatch match = gain.match(text);
            if (match.hasMatch()) targetGain = match.captured(1).toDouble();
            if (c.value(QStringLiteral("render_exposure")).toDouble() > 0)
                exposure = c.value(QStringLiteral("render_exposure")).toDouble();
        }
    }

    QDir().mkpath(target);
    MergeOptions options;
    options.spatialStrength = 0.0;
    std::vector<int> levels;
    for (int k = 1; k < count; k *= 2) levels.push_back(k);
    levels.push_back(count);
    QJsonArray levelInfo;
    std::vector<int> targetLevels;
    std::vector<Planes> targetInputs;
    for (int k : levels) {
        std::vector<const BayerFrame *> pointers;
        for (int i = 0; i < k; ++i) pointers.push_back(frames[i].get());
        const std::vector<double> levelGains(gains.begin(), gains.begin() + k);
        const std::vector<Alignment> levelAlignments(alignments.begin(), alignments.begin() + (k - 1));
        const std::vector<float> levelSteady(steady.begin(), steady.begin() + (k - 1));
        options.steadyStrength = &levelSteady;
        MergeStats stats;
        const Planes merged = merge(pointers, levelGains, levelAlignments, noise, options, &stats);
        const QString name = k == count ? QStringLiteral("full.npy") : QStringLiteral("k%1.npy").arg(k);
        if (!writeNpy(target + QLatin1Char('/') + name, merged)) {
            out << stem << ": cannot write " << name << Qt::endl;
            return false;
        }
        QJsonObject level;
        level.insert(QStringLiteral("frames"), k);
        level.insert(QStringLiteral("file"), name);
        level.insert(QStringLiteral("rejection"), stats.rejection);
        const QString tilesName = k == count ? QStringLiteral("full_tiles.npy") : QStringLiteral("k%1_tiles.npy").arg(k);
        if (!writeTilesNpy(target + QLatin1Char('/') + tilesName, stats)) {
            out << stem << ": cannot write " << tilesName << Qt::endl;
            return false;
        }
        level.insert(QStringLiteral("tiles_file"), tilesName);
        if (k < count) {
            // As RawPipeline::renderFullFrame (spatialDenoise 1, automatic
            // floor and pilot).
            const double expectedShadow = 0.06 / (std::max(0.05, targetGain) * exposure);
            const double expectedNoise = std::sqrt(noise.meanVariance(expectedShadow) / k) / expectedShadow;
            const double severity = std::max(0.0, std::min(1.0, (expectedNoise - 0.015) / 0.085));
            MergeOptions spatial;
            spatial.spatialStrength = 1.0 + 1.5 * severity;
            spatial.spatialFloor = 0.5 * severity;
            spatial.spatialPilot = 2.5 * severity;
            spatial.steadyStrength = &levelSteady;
            MergeStats spatialStats;
            const Planes denoised = merge(pointers, levelGains, levelAlignments, noise, spatial, &spatialStats);
            const QString spatialName = QStringLiteral("k%1_spatial.npy").arg(k);
            if (!writeNpy(target + QLatin1Char('/') + spatialName, denoised)) {
                out << stem << ": cannot write " << spatialName << Qt::endl;
                return false;
            }
            level.insert(QStringLiteral("spatial_file"), spatialName);
            level.insert(QStringLiteral("severity"), severity);
            targetLevels.push_back(k);
            targetInputs.push_back(merged);
        }
        levelInfo.append(level);
    }

    // Targets from the frames each level left out.
    QJsonObject targetInfo;
    {
        std::vector<Planes> planes;
        for (int i = 0; i < count; ++i) planes.push_back(toPlanes(*frames[i], gains[i]));
        // For tests (ProCam-data/models/indep/tools): BURSTPAIRS_SUBPIXEL
        // none (whole pixels only) or flip (the shift's sign),
        // BURSTPAIRS_REJECT=0 (average every frame),
        // BURSTPAIRS_TARGET_END=L (targets from frames below L only, so the
        // rest can serve as truth).
        TargetOptions targetOptions;
        const QByteArray subpixel = qgetenv("BURSTPAIRS_SUBPIXEL");
        if (subpixel == "none") targetOptions.subpixel = false;
        if (subpixel == "flip") targetOptions.sign = -1;
        if (qgetenv("BURSTPAIRS_REJECT") == "0") targetOptions.reject = false;
        if (!qgetenv("BURSTPAIRS_TARGET_END").isEmpty()) targetOptions.lastFrame = qgetenv("BURSTPAIRS_TARGET_END").toInt();
        std::vector<int> usedLevels;
        std::vector<Planes> usedInputs;
        for (std::size_t l = 0; l < targetLevels.size(); ++l) {
            if (targetOptions.lastFrame > 0 && targetLevels[l] >= targetOptions.lastFrame) continue;
            usedLevels.push_back(targetLevels[l]);
            usedInputs.push_back(std::move(targetInputs[l]));
        }
        std::vector<Planes> targets;
        std::vector<std::vector<float>> confidence;
        if (!usedLevels.empty())
            independentTargets(planes, alignments, noise, usedLevels, usedInputs, targetOptions, &targets, &confidence,
                               &targetInfo);
        const int tilesX = mergeTileCount(planeWidth), tilesY = mergeTileCount(planeHeight);
        for (std::size_t l = 0; l < usedLevels.size(); ++l) {
            const QString name = QStringLiteral("k%1_target.npy").arg(usedLevels[l]);
            const QString tilesName = QStringLiteral("k%1_target_tiles.npy").arg(usedLevels[l]);
            if (!writeNpy(target + QLatin1Char('/') + name, targets[l])
                    || !writeConfidenceNpy(target + QLatin1Char('/') + tilesName, confidence[l], tilesX, tilesY)) {
                out << stem << ": cannot write " << name << Qt::endl;
                return false;
            }
            for (int i = 0; i < levelInfo.size(); ++i) {
                QJsonObject level = levelInfo[i].toObject();
                if (level.value(QStringLiteral("frames")).toInt() != usedLevels[l]) continue;
                level.insert(QStringLiteral("target_file"), name);
                level.insert(QStringLiteral("target_tiles_file"), tilesName);
                level.insert(QStringLiteral("target_frames"),
                             (targetOptions.lastFrame > 0 ? std::min(count, targetOptions.lastFrame) : count) - usedLevels[l]);
                level.insert(QStringLiteral("target_share"), targetInfo.value(QStringLiteral("share")).toArray().at(int(l)));
                levelInfo[i] = level;
            }
        }
    }

    const QJsonObject &m = metadata[0];
    QJsonObject meta;
    meta.insert(QStringLiteral("stem"), stem);
    meta.insert(QStringLiteral("frames"), count);
    meta.insert(QStringLiteral("reference_sidecar"), QFileInfo(sidecars.value(0)).absolutePath() + QLatin1Char('/')
                + QFileInfo(m.value(QStringLiteral("raw_path")).toString()).completeBaseName() + QStringLiteral(".json"));
    meta.insert(QStringLiteral("width"), planeWidth);
    meta.insert(QStringLiteral("height"), planeHeight);
    meta.insert(QStringLiteral("cfa"), frames[0]->cfa);
    meta.insert(QStringLiteral("iso"), number(m, "iso"));
    meta.insert(QStringLiteral("exposure_time_ns"), number(m, "exposure_time_ns"));
    meta.insert(QStringLiteral("noise_source"), noiseSource);
    meta.insert(QStringLiteral("target_gain"), targetGain);
    meta.insert(QStringLiteral("render_exposure"), exposure);
    // variance(x) = scale * x + offset per CFA phase, x in the .npy units.
    meta.insert(QStringLiteral("noise_scale"), toArray(noise.scale));
    meta.insert(QStringLiteral("noise_offset"), toArray(noise.offset));
    meta.insert(QStringLiteral("as_shot_neutral"), m.value(QStringLiteral("as_shot_neutral")));
    meta.insert(QStringLiteral("color_transform"), m.value(QStringLiteral("color_transform")));
    meta.insert(QStringLiteral("levels"), levelInfo);
    meta.insert(QStringLiteral("target_frame_ratio"), targetInfo.value(QStringLiteral("frame_ratio")));
    meta.insert(QStringLiteral("motion"), motionInfo);
    QSaveFile metaFile(target + QStringLiteral("/meta.json"));
    if (!metaFile.open(QIODevice::WriteOnly)) return false;
    metaFile.write(QJsonDocument(meta).toJson());
    if (!metaFile.commit()) return false;
    out << stem << ": " << count << " frames, ISO " << number(m, "iso") << ", levels";
    for (const QJsonValue &v : levelInfo) {
        const QJsonObject level = v.toObject();
        out << " " << level.value(QStringLiteral("frames")).toInt()
            << " (rejection " << QString::number(level.value(QStringLiteral("rejection")).toDouble(), 'f', 3);
        const QJsonArray share = level.value(QStringLiteral("target_share")).toArray();
        if (!share.isEmpty()) {
            out << ", target";
            for (const QJsonValue &b : share) out << " " << QString::number(b.toDouble(), 'f', 2);
        }
        out << ")";
    }
    out << ", " << timer.elapsed() << " ms" << Qt::endl;
    return true;
}

}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QStringList args = app.arguments().mid(1);
    int maxFrames = 0;
    if (args.size() >= 2 && args[0] == QLatin1String("--max-frames")) {
        maxFrames = args[1].toInt();
        args = args.mid(2);
    }
    if (args.size() < 2) {
        out << "usage: burstpairs [--max-frames N] <burst folder> <output folder> [stem...]" << Qt::endl;
        return 2;
    }
    const QDir source(args[0]);
    const QString output = args[1];
    const QStringList wanted = args.mid(2);

    // stem -> sidecars in frame order.
    static const QRegularExpression burstName(QStringLiteral("^(.+)_burst(\\d+)\\.json$"));
    std::map<QString, std::map<int, QString>> bursts;
    for (const QString &name : source.entryList({QStringLiteral("*_burst*.json")}, QDir::Files)) {
        const QRegularExpressionMatch match = burstName.match(name);
        if (match.hasMatch() && QFileInfo::exists(source.filePath(match.captured(1) + QStringLiteral("_burst")
                                                                  + match.captured(2) + QStringLiteral(".raw16"))))
            bursts[match.captured(1)][match.captured(2).toInt()] = source.absoluteFilePath(name);
    }
    int exported = 0, skipped = 0;
    for (const auto &burst : bursts) {
        if (!wanted.isEmpty() && !wanted.contains(burst.first)) continue;
        if (burst.second.size() < 2) {
            ++skipped;
            continue;
        }
        if (QFileInfo::exists(output + QLatin1Char('/') + burst.first + QStringLiteral("/meta.json"))) {
            out << burst.first << ": already exported" << Qt::endl;
            ++exported;
            continue;
        }
        QStringList sidecars;
        for (const auto &frame : burst.second) sidecars << frame.second;
        try {
            if (exportBurst(burst.first, sidecars, output + QLatin1Char('/') + burst.first, maxFrames)) ++exported;
            else ++skipped;
        } catch (const std::exception &e) {
            out << burst.first << ": failed: " << e.what() << Qt::endl;
            ++skipped;
        }
    }
    out << "exported " << exported << ", skipped " << skipped << " (single frames or unusable)" << Qt::endl;
    return 0;
}
