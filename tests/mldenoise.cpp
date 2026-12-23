// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// The learned denoiser (src/mldenoise.*) against its PyTorch model: the CPU
// reference must reproduce the test vector written by train.py --export, and
// the GPU path (half precision) must stay close to the CPU. Test vectors that
// carry the crop's planes also check that networkInput() builds the same z
// from them (transfer curve, noise slope). With a size, also times the GPU on
// a full frame of noise.
//
//   tst_mldenoise denoise.bin denoise-test.bin [width height]
#include "../src/mldenoise.h"

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

using namespace MlDenoise;

// The "PCDI" part of a test vector: the crop with 8 more pixels on every
// side, and what train.py made z from.
struct InputTest {
    bool present = false;
    float gain = 0, ratio = 0, norm = 0;
    quint32 transfer = 0;
    std::array<double, 4> scale{}, offset{};
    Tensor planes;
    std::vector<float> relative;
};

static bool readInputTest(QFile &file, InputTest *t)
{
    char magic[4];
    if (file.read(magic, 4) != 4) return true; // older test vectors end here
    quint32 h = 0, w = 0;
    float coefficients[8];
    if (std::memcmp(magic, "PCDI", 4) != 0 || file.read(reinterpret_cast<char *>(&h), 4) != 4
            || file.read(reinterpret_cast<char *>(&w), 4) != 4 || file.read(reinterpret_cast<char *>(&t->gain), 4) != 4
            || file.read(reinterpret_cast<char *>(&t->ratio), 4) != 4
            || file.read(reinterpret_cast<char *>(&t->norm), 4) != 4
            || file.read(reinterpret_cast<char *>(&t->transfer), 4) != 4
            || file.read(reinterpret_cast<char *>(coefficients), sizeof coefficients) != qint64(sizeof coefficients))
        return false;
    for (int k = 0; k < 4; ++k) {
        t->scale[std::size_t(k)] = coefficients[k];
        t->offset[std::size_t(k)] = coefficients[4 + k];
    }
    t->planes.channels = 4;
    t->planes.width = int(w);
    t->planes.height = int(h);
    t->planes.data.resize(std::size_t(4) * w * h);
    t->relative.resize(std::size_t(w) * h);
    const qint64 pb = qint64(t->planes.data.size() * 4), rb = qint64(t->relative.size() * 4);
    if (file.read(reinterpret_cast<char *>(t->planes.data.data()), pb) != pb
            || file.read(reinterpret_cast<char *>(t->relative.data()), rb) != rb)
        return false;
    t->present = true;
    return true;
}

static bool readTest(const QString &path, Tensor *z, Tensor *expected, float *norm, InputTest *input)
{
    QFile file(path);
    char magic[4];
    quint32 h = 0, w = 0;
    if (!file.open(QIODevice::ReadOnly) || file.read(magic, 4) != 4 || std::memcmp(magic, "PCDT", 4) != 0
            || file.read(reinterpret_cast<char *>(&h), 4) != 4 || file.read(reinterpret_cast<char *>(&w), 4) != 4
            || file.read(reinterpret_cast<char *>(norm), 4) != 4)
        return false;
    z->channels = 8;
    expected->channels = 4;
    z->width = expected->width = int(w);
    z->height = expected->height = int(h);
    z->data.resize(std::size_t(8) * w * h);
    expected->data.resize(std::size_t(4) * w * h);
    const qint64 zb = qint64(z->data.size() * 4), eb = qint64(expected->data.size() * 4);
    return file.read(reinterpret_cast<char *>(z->data.data()), zb) == zb
            && file.read(reinterpret_cast<char *>(expected->data.data()), eb) == eb && readInputTest(file, input);
}

// Largest absolute difference, relative to the largest reference value.
static double compare(const Tensor &a, const Tensor &b, double *maxAbs)
{
    double worst = 0, range = 0;
    for (std::size_t i = 0; i < a.data.size(); ++i) {
        worst = std::max(worst, double(std::abs(a.data[i] - b.data[i])));
        range = std::max(range, double(std::abs(b.data[i])));
    }
    *maxAbs = worst;
    return worst / std::max(range, 1e-12);
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc < 3) {
        std::printf("usage: tst_mldenoise denoise.bin denoise-test.bin [width height]\n");
        return 2;
    }
    Model model;
    QString error;
    if (!loadModel(QString::fromLocal8Bit(argv[1]), &model, &error)) {
        std::printf("FAIL load: %s\n", qPrintable(error));
        return 1;
    }
    Tensor z, expected;
    float norm = 0;
    InputTest input;
    if (!readTest(QString::fromLocal8Bit(argv[2]), &z, &expected, &norm, &input)) {
        std::printf("FAIL: cannot read test vector\n");
        return 1;
    }
    int failures = 0;
    {
        // The curve: continuous at the knee, inverse and slope consistent.
        double worstInverse = 0, worstSlope = 0;
        std::vector<double> samples{-0.01, -0.001, 0.0};
        for (double v = 1e-5; v < 4.0; v *= 1.07) samples.push_back(v);
        for (double v : samples) {
            const float f = toSrgb(float(v));
            worstInverse = std::max(worstInverse, std::abs(fromSrgb(f) - v) / std::max(std::abs(v), 1e-3));
            const double step = std::max(1e-5, std::abs(v) * 1e-3);
            const double numeric = (double(toSrgb(float(v + step))) - double(toSrgb(float(v - step)))) / (2 * step);
            if (std::abs(v - 0.0031308) > 2 * step)
                worstSlope = std::max(worstSlope, std::abs(numeric - srgbSlope(float(v))) / srgbSlope(float(v)));
        }
        const bool ok = worstInverse < 1e-5 && worstSlope < 1e-2
                && std::abs(toSrgb(0.0031308f) - 0.04045f) < 1e-5f && std::abs(toSrgb(1.0f) - 1.0f) < 1e-5f;
        failures += !ok;
        std::printf("%s sRGB curve: inverse %.2g, slope %.2g\n", ok ? "PASS" : "FAIL", worstInverse, worstSlope);
    }
    {
        // The per-pixel noise factor raises the noise channel (std, so by
        // its square root) and nothing else.
        Tensor planes;
        planes.channels = 4;
        planes.width = 32;
        planes.height = 16;
        planes.data.assign(std::size_t(4) * 32 * 16, 0.02f);
        const std::array<double, 4> scale{{1e-3, 1e-3, 1e-3, 1e-3}}, offset{{1e-5, 1e-5, 1e-5, 1e-5}};
        NoiseEstimate level;
        level.ratio = 0.5;
        level.level = 0.003;
        std::vector<float> factor(std::size_t(32) * 16, 1.0f);
        for (int y = 0; y < 16; ++y)
            for (int x = 0; x < 16; ++x) factor[std::size_t(y) * 32 + x] = 4.0f;
        double worst = 0;
        bool normOk = true;
        for (Transfer transfer : {Transfer::Identity, Transfer::Srgb}) {
            const double n = networkNorm(planes, scale, offset, level, 2.0, transfer);
            normOk = normOk && n > 0 && (transfer != Transfer::Identity || n == level.level * 2.0);
            const Tensor plain = networkInput(planes, scale, offset, level, 2.0, n, nullptr, transfer);
            const Tensor raised = networkInput(planes, scale, offset, level, 2.0, n, &factor, transfer);
            for (int c = 0; c < 8; ++c)
                for (std::size_t i = 0; i < std::size_t(32) * 16; ++i) {
                    const float expected = c >= 4 && i % 32 < 16 ? 2.0f * plain.plane(c)[i] : plain.plane(c)[i];
                    worst = std::max(worst, double(std::abs(raised.plane(c)[i] - expected)) / std::abs(expected));
                }
        }
        const bool ok = worst < 1e-6 && normOk;
        failures += !ok;
        std::printf("%s noise factor map: max relative error %.2g\n", ok ? "PASS" : "FAIL", worst);
    }
    if (input.present) {
        // z rebuilt from the crop's planes as the app does it, against
        // train.py's (the 8-pixel border only feeds the 5x5 smoothing).
        NoiseEstimate level;
        level.ratio = input.ratio;
        const Transfer transfer = input.transfer == 1 ? Transfer::Srgb : Transfer::Identity;
        const Tensor rebuilt = networkInput(input.planes, input.scale, input.offset, level, input.gain, input.norm,
                                            &input.relative, transfer);
        double worst = 0;
        for (int c = 0; c < 8; ++c)
            for (int y = 0; y < z.height; ++y)
                for (int x = 0; x < z.width; ++x) {
                    const float a = rebuilt.plane(c)[std::size_t(y + 8) * rebuilt.width + x + 8];
                    const float b = z.plane(c)[std::size_t(y) * z.width + x];
                    worst = std::max(worst, double(std::abs(a - b)) / std::max(1.0, double(std::abs(b))));
                }
        const bool ok = worst < 1e-4 && transfer == model.transfer;
        failures += !ok;
        std::printf("%s network input from planes (%s): max error %.2g\n", ok ? "PASS" : "FAIL",
                    transfer == Transfer::Srgb ? "srgb" : "identity", worst);
    }
    const Tensor cpu = runCpu(model, z, norm);
    double cpuAbs = 0;
    const double cpuRel = compare(cpu, expected, &cpuAbs);
    const bool cpuOk = cpuRel < 1e-4;
    failures += !cpuOk;
    std::printf("%s CPU vs PyTorch: max error %.3g (relative %.2g), model width %d, %dx%d, residual scale %g\n",
                cpuOk ? "PASS" : "FAIL", cpuAbs, cpuRel, model.width, z.width, z.height, double(model.residualScale));

    Tensor gpu;
    GpuStats stats;
    if (!runGpu(model, z, norm, &gpu, &stats, &error)) {
        std::printf("FAIL GPU: %s\n", qPrintable(error));
        return 1;
    }
    double gpuAbs = 0;
    const double gpuRel = compare(gpu, cpu, &gpuAbs);
    // Half precision: activations and weights carry 11 significant bits.
    const bool gpuOk = gpuRel < 1e-2;
    failures += !gpuOk;
    // In noise units (the network's own scale): how much the GPU deviates
    // compared with the noise it removes.
    std::printf("%s GPU vs CPU: max error %.3g (relative %.2g, %.3f noise std), compile %.0f ms\n",
                gpuOk ? "PASS" : "FAIL", gpuAbs, gpuRel, gpuAbs / norm, stats.compileMs);

    if (argc >= 5) {
        const int w = std::atoi(argv[3]) & ~3, h = std::atoi(argv[4]) & ~3;
        Tensor big;
        big.channels = 8;
        big.width = w;
        big.height = h;
        big.data.resize(std::size_t(8) * w * h);
        std::mt19937 random(1);
        std::normal_distribution<float> noise(0.0f, 1.0f);
        for (std::size_t i = 0; i < big.data.size(); ++i)
            big.data[i] = i < big.data.size() / 2 ? 20.0f + noise(random) : 1.0f;
        for (int run = 0; run < 3; ++run) {
            QElapsedTimer timer;
            timer.start();
            if (!runGpu(model, big, norm, &gpu, &stats, &error)) {
                std::printf("FAIL GPU %dx%d: %s\n", w, h, qPrintable(error));
                return 1;
            }
            std::printf("GPU %dx%d: total %lld ms (compile %.0f, upload %.0f, compute %.0f, download %.0f)\n", w, h,
                        timer.elapsed(), stats.compileMs, stats.uploadMs, stats.computeMs, stats.downloadMs);
        }
    }
    return failures ? 1 : 0;
}
