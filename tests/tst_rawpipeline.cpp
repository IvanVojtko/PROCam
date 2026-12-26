// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include <QtTest>
#include <QImage>
#include <cmath>
#include <QElapsedTimer>
#include <random>
#include <thread>
#include "../src/rawpipelinemath.h"
#include "../src/gyrotrace.h"
#include "../src/rawpipeline.h"
#include "../src/rawframecheck.h"
#include "../src/raisr.h"
#include "../src/photoaspect.h"
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>
using namespace RawPipeline;

namespace {

// Linear RGB scene in [0, 1+] used to synthesise sensor frames.
struct Scene {
    int width = 0, height = 0;
    std::vector<float> rgb;
    float at(int x, int y, int c) const
    {
        x = std::max(0, std::min(width - 1, x));
        y = std::max(0, std::min(height - 1, y));
        return rgb[(std::size_t(y) * width + x) * 3 + c];
    }
};

// Value noise used for natural-looking texture.
float valueNoise(float x, float y, unsigned seed)
{
    auto hash = [seed](int ix, int iy) {
        unsigned h = unsigned(ix) * 374761393u + unsigned(iy) * 668265263u + seed * 2246822519u;
        h = (h ^ (h >> 13)) * 1274126177u;
        return float((h ^ (h >> 16)) & 0xffff) / 65535.0f;
    };
    const int ix = int(std::floor(x)), iy = int(std::floor(y));
    float fx = x - ix, fy = y - iy;
    fx = fx * fx * (3 - 2 * fx);
    fy = fy * fy * (3 - 2 * fy);
    const float a = hash(ix, iy), b = hash(ix + 1, iy), c = hash(ix, iy + 1), d = hash(ix + 1, iy + 1);
    return (a + (b - a) * fx) * (1 - fy) + (c + (d - c) * fx) * fy;
}

// Detailed synthetic photo: textured "foliage" and "wall", coloured objects
// with hard edges, thin lines and a zone plate for resolution checks.
Scene detailScene(int width, int height)
{
    Scene scene;
    scene.width = width;
    scene.height = height;
    scene.rgb.resize(std::size_t(width) * height * 3);
    const float scale = width / 1024.0f;
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const float u = x / scale, v = y / scale;
            float texture = 0, amplitude = 0.5f, frequency = 1.0f / 64;
            for (int octave = 0; octave < 6; ++octave) {
                texture += amplitude * valueNoise(u * frequency, v * frequency, 7 + octave);
                amplitude *= 0.55f;
                frequency *= 2.1f;
            }
            float r = 0.10f + 0.25f * texture, g = 0.18f + 0.35f * texture, b = 0.06f + 0.12f * texture;
            if (v < 260) { // wall with brick lines
                const bool mortar = std::fmod(v, 40.0f) < 3 || std::fmod(u + (int(v / 40) % 2) * 45, 90.0f) < 3;
                const float brick = 0.35f + 0.25f * texture;
                r = mortar ? 0.55f : brick * 1.2f;
                g = mortar ? 0.52f : brick * 0.65f;
                b = mortar ? 0.48f : brick * 0.45f;
            }
            const float dx = u - 760, dy = v - 470;
            if (dx * dx + dy * dy < 90 * 90) { r = 0.70f; g = 0.12f; b = 0.08f; }      // red ball
            if (u > 120 && u < 330 && v > 520 && v < 700) { r = 0.08f; g = 0.15f; b = 0.55f; } // blue box
            if (u > 400 && u < 620 && v > 300 && v < 520) { // zone plate
                const float zx = u - 510, zy = v - 410;
                const float zone = 0.5f + 0.5f * std::cos((zx * zx + zy * zy) * 0.0016f * 3.14159f);
                r = g = b = 0.05f + 0.6f * zone;
            }
            if (std::abs(u - 900) < 1.0f || std::abs(v - 720) < 0.8f) { r = g = b = 0.9f; } // thin lines
            float *p = &scene.rgb[(std::size_t(y) * width + x) * 3];
            p[0] = r; p[1] = g; p[2] = b;
        }
    }
    return scene;
}

// High dynamic range test scene: bright sky with a sun-lit cloud gradient
// above a dark textured foreground, plus saturated colour patches.
Scene hdrScene(int width, int height)
{
    Scene scene;
    scene.width = width;
    scene.height = height;
    scene.rgb.resize(std::size_t(width) * height * 3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            float r, g, b;
            const float u = float(x) / width, v = float(y) / height;
            if (v < 0.45f) {
                // Sky: blue gradient with bright clouds, 3 to 8x brighter than
                // the foreground mid tones.
                const float cloud = 0.5f + 0.5f * std::sin(u * 23.0f + std::sin(v * 17.0f) * 3.0f);
                r = 0.35f + 0.55f * cloud;
                g = 0.55f + 0.40f * cloud;
                b = 0.95f + 0.05f * cloud;
                const float scale = 4.0f;
                r *= scale; g *= scale; b *= scale;
            } else {
                // Foreground: fine texture in deep shadow, brighter towards the right.
                const float texture = 0.5f + 0.5f * std::sin(x * 0.9f) * std::sin(y * 0.7f);
                const float light = 0.02f + 0.25f * u;
                r = light * (0.6f + 0.4f * texture);
                g = light * (0.5f + 0.5f * texture);
                b = light * (0.4f + 0.3f * texture);
                if (v > 0.8f && u > 0.1f && u < 0.3f) { r = 0.6f; g = 0.05f; b = 0.05f; }
                if (v > 0.8f && u > 0.4f && u < 0.6f) { r = 0.05f; g = 0.5f; b = 0.08f; }
            }
            float *p = &scene.rgb[(std::size_t(y) * width + x) * 3];
            p[0] = r; p[1] = g; p[2] = b;
        }
    }
    return scene;
}

// Mosaic `scene` shifted by (shiftX, shiftY) mosaic pixels, scaled by
// `exposure` (scene 1.0 maps to the white level when exposure is 1), with
// shot + read noise (variance = s * x + o in normalised units).
BayerFrame mosaicFrame(const Scene &scene, int cfa, int shiftX, int shiftY, double exposure,
                       double s, double o, unsigned seed,
                       const std::array<double, 3> &cameraResponse = {{0.5, 1.0, 0.7}})
{
    BayerFrame frame;
    frame.width = scene.width;
    frame.height = scene.height;
    frame.cfa = cfa;
    frame.white = 1023;
    frame.black = {{64, 64, 64, 64}};
    frame.pixels.resize(std::size_t(frame.width) * frame.height);
    std::mt19937 random(seed);
    std::normal_distribution<double> normal(0.0, 1.0);
    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const int phase = (y & 1) * 2 + (x & 1);
            const int channel = phaseChannel(cfa, phase);
            double value = scene.at(x - shiftX, y - shiftY, channel) * exposure * cameraResponse[channel];
            value = std::min(1.0, value);
            const double sigma = std::sqrt(std::max(0.0, s * value + o));
            value += sigma * normal(random);
            const double dn = 64 + value * (1023 - 64);
            frame.pixels[std::size_t(y) * frame.width + x] = uint16_t(std::max(0.0, std::min(1023.0, std::round(dn))));
        }
    }
    return frame;
}

// Sensor frame integrating a finely rendered scene (`factor` scene pixels per
// sensor pixel), so shifts can be fractional like real hand shake.
BayerFrame mosaicFromFine(const Scene &fine, int factor, double shiftX, double shiftY, double exposure,
                          double s, double o, unsigned seed,
                          const std::array<double, 3> &cameraResponse = {{0.5, 1.0, 0.7}})
{
    BayerFrame frame;
    frame.width = fine.width / factor;
    frame.height = fine.height / factor;
    frame.cfa = 0;
    frame.white = 1023;
    frame.black = {{64, 64, 64, 64}};
    frame.pixels.resize(std::size_t(frame.width) * frame.height);
    const int qx = int(std::lround(shiftX * factor)), qy = int(std::lround(shiftY * factor));
    std::mt19937 random(seed);
    std::normal_distribution<double> normal(0.0, 1.0);
    for (int y = 0; y < frame.height; ++y) {
        for (int x = 0; x < frame.width; ++x) {
            const int channel = phaseChannel(0, (y & 1) * 2 + (x & 1));
            double sum = 0;
            for (int j = 0; j < factor; ++j)
                for (int i = 0; i < factor; ++i) sum += fine.at(factor * x - qx + i, factor * y - qy + j, channel);
            double value = std::min(1.0, sum / (factor * factor) * exposure * cameraResponse[channel]);
            value += std::sqrt(std::max(0.0, s * value + o)) * normal(random);
            frame.pixels[std::size_t(y) * frame.width + x] =
                    uint16_t(std::max(0.0, std::min(1023.0, std::round(64 + value * 959))));
        }
    }
    return frame;
}

// Lens blur of a fine scene (Gaussian, sigma in scene pixels).
Scene blurred(const Scene &scene, double sigma)
{
    const int radius = int(std::ceil(3 * sigma));
    std::vector<double> kernel(2 * radius + 1);
    double total = 0;
    for (int i = -radius; i <= radius; ++i) total += kernel[i + radius] = std::exp(-0.5 * i * i / (sigma * sigma));
    for (double &k : kernel) k /= total;
    Scene temp = scene, out = scene;
    for (int y = 0; y < scene.height; ++y)
        for (int x = 0; x < scene.width; ++x)
            for (int c = 0; c < 3; ++c) {
                double v = 0;
                for (int i = -radius; i <= radius; ++i) v += kernel[i + radius] * scene.at(x + i, y, c);
                temp.rgb[(std::size_t(y) * scene.width + x) * 3 + c] = float(v);
            }
    for (int y = 0; y < scene.height; ++y)
        for (int x = 0; x < scene.width; ++x)
            for (int c = 0; c < 3; ++c) {
                double v = 0;
                for (int i = -radius; i <= radius; ++i) v += kernel[i + radius] * temp.at(x, y + i, c);
                out.rgb[(std::size_t(y) * scene.width + x) * 3 + c] = float(v);
            }
    return out;
}

FinishOptions finishOptions(int cfa)
{
    FinishOptions options;
    options.cfa = cfa;
    // Undo the synthetic camera response {0.5, 1.0, 0.7}.
    options.wbGains = {{2.0, 1.0, 1.0, 1.0 / 0.7}};
    return options;
}

double rmsError(const Planes &a, const Planes &b, int margin)
{
    double sum = 0;
    long count = 0;
    for (int p = 0; p < 4; ++p) {
        for (int y = margin; y < a.height - margin; ++y) {
            for (int x = margin; x < a.width - margin; ++x) {
                const std::size_t i = std::size_t(y) * a.width + x;
                const double d = a.phase[p][i] - b.phase[p][i];
                sum += d * d;
                ++count;
            }
        }
    }
    return std::sqrt(sum / std::max(1L, count));
}

void dump(const RgbImage &image, const char *name)
{
    const QByteArray dir = qgetenv("RAWPIPELINE_DUMP_DIR");
    if (dir.isEmpty()) return;
    QImage out(image.rgb.data(), image.width, image.height, image.width * 3, QImage::Format_RGB888);
    out.save(QString::fromLocal8Bit(dir) + QLatin1Char('/') + QLatin1String(name) + QLatin1String(".png"));
}

} // namespace

class RawPipelineTest : public QObject {
    Q_OBJECT
private slots:
    // The photo's shape: "4:3" keeps the frame, "16:9" and the "Full"
    // viewfinder's own shape ("20:9" on a 2400x1080 screen) crop it, in the
    // frame's orientation, the same in the viewfinder and the renderer.
    void photoAspectCrop()
    {
        QCOMPARE(PhotoAspect::fromSize(1080, 2400), QStringLiteral("20:9"));
        QCOMPARE(PhotoAspect::fromSize(2520, 1080), QStringLiteral("7:3"));
        QVERIFY(PhotoAspect::fromSize(0, 100).isEmpty());
        // The chip's name for the screen's shape.
        QCOMPARE(PhotoAspect::name(1080, 2400), QStringLiteral("20:9"));
        QCOMPARE(PhotoAspect::name(1032, 2272), QStringLiteral("20:9")); // the Jolla Phone's 284:129
        QCOMPARE(PhotoAspect::name(1080, 2340), QStringLiteral("19.5:9"));
        QCOMPARE(PhotoAspect::name(2560, 1080), QStringLiteral("21.5:9"));
        QCOMPARE(PhotoAspect::name(1080, 1920), QStringLiteral("16:9"));
        QCOMPARE(PhotoAspect::name(3000, 4000), QStringLiteral("4:3"));
        QVERIFY(PhotoAspect::name(0, 100).isEmpty());
        QCOMPARE(PhotoAspect::ratio(QStringLiteral("4:3")), 0.0);
        QCOMPARE(PhotoAspect::ratio(QStringLiteral("nonsense")), 0.0);
        QCOMPARE(PhotoAspect::ratio(QStringLiteral("9:16")), 16.0 / 9.0);

        const QSize frame(4000, 3000);
        QCOMPARE(PhotoAspect::pixelRect(frame, QStringLiteral("4:3")), QRect(0, 0, 4000, 3000));
        QCOMPARE(PhotoAspect::pixelRect(frame, QString()), QRect(0, 0, 4000, 3000));
        QCOMPARE(PhotoAspect::pixelRect(frame, QStringLiteral("16:9")), QRect(0, 374, 4000, 2250));
        // Full on a 20:9 screen: the short side down to 9/20 of the long one.
        QCOMPARE(PhotoAspect::pixelRect(frame, QStringLiteral("20:9")), QRect(0, 600, 4000, 1800));
        // Either way round, and on a portrait frame.
        QCOMPARE(PhotoAspect::pixelRect(frame, QStringLiteral("9:20")), QRect(0, 600, 4000, 1800));
        QCOMPARE(PhotoAspect::pixelRect(QSize(3000, 4000), QStringLiteral("20:9")),
                 QRect(600, 0, 1800, 4000));
        // A screen narrower than the frame crops the long side.
        QCOMPARE(PhotoAspect::pixelRect(QSize(3840, 2160), QStringLiteral("4:3.5")),
                 QRect(686, 0, 2468, 2160));
        QCOMPARE(PhotoAspect::keptShortSide(4000, 3000, QStringLiteral("20:9")), 0.6);
        QCOMPARE(PhotoAspect::keptShortSide(4000, 3000, QStringLiteral("4:3")), 1.0);
        QCOMPARE(PhotoAspect::keptShortSide(3840, 2160, QStringLiteral("4:3.5")), 1.0);
        // The viewfinder's float crop matches.
        const QRectF shown = PhotoAspect::rect(QSizeF(3000, 4000), QStringLiteral("20:9"));
        QCOMPARE(shown, QRectF(600, 0, 1800, 4000));
    }

    void fftRoundTrip()
    {
        float re[256], im[256], original[256];
        std::mt19937 random(1);
        for (int i = 0; i < 256; ++i) {
            original[i] = re[i] = float(random() % 1000) / 1000.0f;
            im[i] = 0;
        }
        fft16x16(re, im, false);
        // DC term is the sum of all samples.
        double sum = 0;
        for (float v : original) sum += v;
        QVERIFY(std::abs(re[0] - sum) < 1e-3);
        fft16x16(re, im, true);
        for (int i = 0; i < 256; ++i) QVERIFY(std::abs(re[i] / 256 - original[i]) < 1e-5);
    }

    void fftFourAtATime()
    {
        std::mt19937 random(2);
        std::normal_distribution<float> normal;
        float re[256], im[256], re4[256], im4[256];
        for (int i = 0; i < 256; ++i) {
            re[i] = re4[i] = normal(random);
            im[i] = im4[i] = normal(random);
        }
        fft16x16(re, im, false);
        fft16x16Forward(re4, im4);
        // Equal but for rounding (where multiply and add are fused).
        for (int i = 0; i < 256; ++i) {
            QVERIFY(std::abs(re[i] - re4[i]) < 2e-5f);
            QVERIFY(std::abs(im[i] - im4[i]) < 2e-5f);
        }
    }

    void demosaicFlatAndGradient()
    {
        for (int cfa = 0; cfa < 4; ++cfa) {
            const int w = 32, h = 24;
            std::vector<float> mosaic(w * h);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    const int channel = phaseChannel(cfa, (y & 1) * 2 + (x & 1));
                    // Smooth per-channel ramps: MHC must reproduce them exactly in the interior.
                    mosaic[y * w + x] = 0.2f + 0.1f * channel + 0.005f * x + 0.003f * y;
                }
            }
            const std::vector<float> rgb = demosaic(mosaic, w, h, cfa);
            for (int y = 3; y < h - 3; ++y) {
                for (int x = 3; x < w - 3; ++x) {
                    for (int c = 0; c < 3; ++c) {
                        const float expected = 0.2f + 0.1f * c + 0.005f * x + 0.003f * y;
                        QVERIFY2(std::abs(rgb[(y * w + x) * 3 + c] - expected) < 1e-4,
                                 qPrintable(QStringLiteral("cfa %1 at %2,%3 c%4").arg(cfa).arg(x).arg(y).arg(c)));
                    }
                }
            }
        }
    }

    void alignmentRecoversShift()
    {
        const Scene scene = detailScene(512, 384);
        QVERIFY(scene.width);
        const BayerFrame ref = mosaicFrame(scene, 0, 0, 0, 1.0, 2e-4, 1e-5, 1);
        // Shifts are in mosaic pixels; alignment works in plane pixels (half).
        const int shifts[][2] = {{6, -4}, {-38, 22}, {-56, 40}};
        for (const auto &shift : shifts) {
            const BayerFrame alt = mosaicFrame(scene, 0, shift[0], shift[1], 1.0, 2e-4, 1e-5, 2);
            const Planes rp = toPlanes(ref, 1.0), ap = toPlanes(alt, 1.0);
            const Alignment alignment = align(grayImage(rp), grayImage(ap), rp.width, rp.height);
            int correct = 0, interior = 0;
            for (int ty = 4; ty < alignment.tilesY - 4; ++ty) {
                for (int tx = 4; tx < alignment.tilesX - 4; ++tx) {
                    const int px = tx * MergeTileStride, py = ty * MergeTileStride;
                    // Skip tiles whose shifted source falls outside the frame.
                    if (px + shift[0] / 2 < 8 || py + shift[1] / 2 < 8
                            || px + shift[0] / 2 > rp.width - 8 || py + shift[1] / 2 > rp.height - 8) continue;
                    // Flat tiles (inside the ball, the box) match at any offset.
                    double sum = 0, sum2 = 0;
                    const std::vector<float> gray = grayImage(rp);
                    for (int y = py - 8; y < py + 8; ++y)
                        for (int x = px - 8; x < px + 8; ++x) {
                            const double v = gray[std::size_t(y) * rp.width + x];
                            sum += v; sum2 += v * v;
                        }
                    if (sum2 / 256 - (sum / 256) * (sum / 256) < 1e-4) continue;
                    ++interior;
                    const TileOffset o = alignment.at(tx, ty);
                    if (o.dx == shift[0] / 2 && o.dy == shift[1] / 2) ++correct;
                }
            }
            QVERIFY(interior > 50);
            QVERIFY2(correct >= interior * 9 / 10,
                     qPrintable(QStringLiteral("shift %1,%2: %3/%4 tiles").arg(shift[0]).arg(shift[1]).arg(correct).arg(interior)));
        }
    }

    void subpixelAlignment()
    {
        // Lens blur of ~0.6 sensor pixels, as real optics have.
        const Scene fine = blurred(detailScene(2048, 1536), 2.5);
        const std::array<double, 3> response{{0.5, 1.0, 0.7}};
        const BayerFrame ref = mosaicFromFine(fine, 4, 0, 0, 1.0, 1e-4, 1e-6, 1, response);
        const double shifts[][2] = {{0.5, 0.25}, {1.25, -0.75}, {-2.5, 1.5}};
        for (const auto &shift : shifts) {
            const BayerFrame alt = mosaicFromFine(fine, 4, shift[0], shift[1], 1.0, 1e-4, 1e-6, 2, response);
            const std::vector<float> rg = greenImage(ref, 1.0), ag = greenImage(alt, 1.0);
            const Alignment alignment = align(rg, ag, ref.width / 2, ref.height / 2);
            std::vector<double> errors;
            for (int ty = 4; ty < alignment.tilesY - 4; ++ty) {
                for (int tx = 4; tx < alignment.tilesX - 4; ++tx) {
                    const int px = tx * MergeTileStride, py = ty * MergeTileStride;
                    double sum = 0, sum2 = 0;
                    for (int y = py - 8; y < py + 8; ++y)
                        for (int x = px - 8; x < px + 8; ++x) {
                            const double v = rg[std::size_t(y) * (ref.width / 2) + x];
                            sum += v; sum2 += v * v;
                        }
                    // Only textured tiles: without texture there is nothing to
                    // align on, and misalignment there costs no detail either.
                    if (sum2 / 256 - (sum / 256) * (sum / 256) < 4e-4) continue;
                    const TileOffset o = alignment.at(tx, ty);
                    // Plane pixels are two sensor pixels.
                    errors.push_back(std::hypot(2 * (o.dx + o.fx) - shift[0], 2 * (o.dy + o.fy) - shift[1]));
                }
            }
            std::sort(errors.begin(), errors.end());
            const double median = errors[errors.size() / 2];
            qInfo("shift %.2f,%.2f: median error %.3f sensor px over %zu tiles", shift[0], shift[1], median, errors.size());
            QVERIFY2(median < 0.2, qPrintable(QStringLiteral("median error %1").arg(median)));
        }
    }

    void superResolutionAddsDetail()
    {
        // Lens-blurred fine scene, six frames shifted by fractions of a pixel.
        const int factor = 4;
        const Scene fine = blurred(detailScene(2048, 1536), 2.5);
        // Daylight burst: noise of the IMX766 at ISO 100 (measured from a
        // device capture), captured ~1.7 EV under the metered exposure.
        const double exposure = 0.3, s = 6.5e-5, o = 3e-7;
        const double shifts[][2] = {{0, 0}, {0.5, 0.25}, {1.25, -0.5}, {-0.75, 0.75}, {0.25, -1.25}, {1.5, 1.0}};
        std::vector<BayerFrame> frames;
        for (int i = 0; i < 6; ++i)
            frames.push_back(mosaicFromFine(fine, factor, shifts[i][0], shifts[i][1], exposure, s, o, 500 + i));
        const int width = frames[0].width, height = frames[0].height;
        // Truth: the scene's green at every sensor pixel, which no mosaic has.
        std::vector<float> truth(std::size_t(width) * height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                double sum = 0;
                for (int j = 0; j < factor; ++j)
                    for (int i = 0; i < factor; ++i) sum += fine.at(factor * x + i, factor * y + j, 1);
                truth[std::size_t(y) * width + x] = float(std::min(1.0, sum / (factor * factor) * exposure));
            }
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(6, 1.0);
        const std::vector<float> reference = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < 6; ++i) alignments.push_back(align(reference, greenImage(frames[i], 1.0), width / 2, height / 2));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        // Current path: demosaic the merged planes.
        std::vector<float> mosaic(std::size_t(width) * height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                mosaic[std::size_t(y) * width + x] = merged.phase[(y & 1) * 2 + (x & 1)][std::size_t(y / 2) * merged.width + x / 2];
        const std::vector<float> rgb = demosaic(mosaic, width, height, 0);
        QElapsedTimer timer;
        timer.start();
        const std::vector<float> green = superResolveGreen(pointers, gains, alignments, merged, noise);
        const qint64 srMs = timer.elapsed();
        auto rms = [&](auto value) {
            double sum = 0; long n = 0;
            for (int y = 24; y < height - 24; ++y)
                for (int x = 24; x < width - 24; ++x) {
                    const double d = value(x, y) - truth[std::size_t(y) * width + x];
                    if (std::isfinite(d)) { sum += d * d; ++n; }
                }
            return std::sqrt(sum / std::max(1L, n));
        };
        const double demosaicError = rms([&](int x, int y) { return rgb[(std::size_t(y) * width + x) * 3 + 1]; });
        const double srError = rms([&](int x, int y) { return green[std::size_t(y) * width + x]; });
        int holes = 0;
        for (float v : green) holes += !std::isfinite(v);
        // What finish() does: coarse structure from the merge, fine detail
        // from the super-resolved green.
        std::vector<float> demosaicked(std::size_t(width) * height), srFilled(green);
        for (std::size_t i = 0; i < demosaicked.size(); ++i) {
            demosaicked[i] = rgb[i * 3 + 1];
            if (!std::isfinite(srFilled[i])) srFilled[i] = demosaicked[i];
        }
        auto lowpass = [&](const std::vector<float> &v) {
            // 5-tap binomial (sigma ~1) separable blur.
            std::vector<float> t(v.size()), out(v.size());
            const float k[5] = {1.0f / 16, 4.0f / 16, 6.0f / 16, 4.0f / 16, 1.0f / 16};
            for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                float a = 0; for (int i = -2; i <= 2; ++i) a += k[i + 2] * v[std::size_t(y) * width + std::max(0, std::min(width - 1, x + i))];
                t[std::size_t(y) * width + x] = a; }
            for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
                float a = 0; for (int i = -2; i <= 2; ++i) a += k[i + 2] * t[std::size_t(std::max(0, std::min(height - 1, y + i))) * width + x];
                out[std::size_t(y) * width + x] = a; }
            return out;
        };
        const std::vector<float> srLow = lowpass(srFilled), dmLow = lowpass(demosaicked);
        const double combinedError = rms([&](int x, int y) {
            const std::size_t i = std::size_t(y) * width + x;
            return demosaicked[i] + (srFilled[i] - srLow[i]) - (demosaicked[i] - dmLow[i]);
        });
        qInfo("green error vs truth: demosaicked merge %.5f, super-resolved %.5f, combined %.5f (%lld ms, %d holes)",
              demosaicError, srError, combinedError, srMs, holes);
        QVERIFY2(combinedError < demosaicError * 0.80, "super-resolved detail should bring the result closer to the scene");

        if (!qgetenv("RAWPIPELINE_DUMP_DIR").isEmpty()) {
            FinishOptions plain = finishOptions(0);
            plain.targetGain = 1.0 / exposure;
            dump(finish(merged, plain, nullptr), "superres_off");
            FinishOptions with = plain;
            std::vector<float> detail = green;
            with.detailGreen = &detail;
            dump(finish(merged, with, nullptr), "superres_on");
        }

        // A bright square only in the alternate frames must not ghost in.
        std::vector<BayerFrame> moving = frames;
        for (int i = 1; i < 6; ++i)
            for (int y = 150; y < 200; ++y)
                for (int x = 200 + 10 * i; x < 250 + 10 * i; ++x) moving[i].pixels[std::size_t(y) * width + x] = 1000;
        pointers.clear();
        for (const BayerFrame &f : moving) pointers.push_back(&f);
        const std::vector<float> robust = superResolveGreen(pointers, gains, alignments, merged, noise);
        double ghost = 0;
        for (int y = 160; y < 190; ++y)
            for (int x = 262; x < 300; ++x)
                if (std::isfinite(robust[std::size_t(y) * width + x]))
                    ghost = std::max(ghost, double(robust[std::size_t(y) * width + x] - truth[std::size_t(y) * width + x]));
        qInfo("moving square: largest excess %.3f", ghost);
        QVERIFY2(ghost < 0.15, qPrintable(QStringLiteral("ghost %1").arg(ghost)));
    }

    void noiseEstimate()
    {
        const Scene scene = hdrScene(512, 384);
        const double s = 4e-4, o = 2e-5;
        const BayerFrame frame = mosaicFrame(scene, 0, 0, 0, 0.2, s, o, 3);
        const NoiseModel model = estimateNoise(toPlanes(frame, 1.0));
        // Quantisation (1/959 per step) adds ~9e-8 variance; ignore it.
        for (int p = 0; p < 4; ++p) {
            const double expected = s * 0.1 + o, estimated = model.variance(p, 0.1);
            QVERIFY2(estimated > expected * 0.7 && estimated < expected * 1.4,
                     qPrintable(QStringLiteral("phase %1: %2 vs %3").arg(p).arg(estimated).arg(expected)));
        }
        NoiseModel profile;
        QVERIFY(noiseFromProfile({s, o}, &profile));
        QCOMPARE(profile.variance(2, 0.5), s * 0.5 + o);
        QVERIFY(!noiseFromProfile({-1, 0}, &profile));
        QVERIFY(!noiseFromProfile({}, &profile));
    }

    void mergeReducesNoiseAndRejectsMotion()
    {
        const Scene scene = detailScene(512, 384);
        QVERIFY(scene.width);
        const double s = 1e-3, o = 4e-5, exposure = 0.5;
        const Planes clean = toPlanes(mosaicFrame(scene, 0, 0, 0, exposure, 0, 0, 9), 1.0);
        std::vector<Planes> frames;
        std::vector<Alignment> alignments;
        const int count = 8;
        for (int i = 0; i < count; ++i) {
            const int sx = (i % 3) * 4 - 4, sy = (i % 2) * 6 - 2;
            frames.push_back(toPlanes(mosaicFrame(scene, 0, i ? sx : 0, i ? sy : 0, exposure, s, o, 100 + i), 1.0));
        }
        const std::vector<float> refGray = grayImage(frames[0]);
        for (int i = 1; i < count; ++i)
            alignments.push_back(align(refGray, grayImage(frames[i]), frames[0].width, frames[0].height));
        std::vector<const Planes *> pointers;
        for (const Planes &f : frames) pointers.push_back(&f);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        MergeOptions options;
        options.spatialStrength = 0;
        MergeStats stats;
        QElapsedTimer timer;
        timer.start();
        const Planes merged = merge(pointers, alignments, noise, options, &stats);
        const qint64 mergeMs = timer.elapsed();
        const double single = rmsError(frames[0], clean, 16), burst = rmsError(merged, clean, 16);
        qInfo("merge %d frames 256x192 planes: %lld ms, rms single %.5f burst %.5f, rejection %.3f",
              count, mergeMs, single, burst, stats.rejection);
        // Ideal averaging gives sqrt(8) = 2.83; robustness costs a little.
        QVERIFY2(burst < single / 2.0, qPrintable(QStringLiteral("%1 vs %2").arg(burst).arg(single)));

        // A bright square present only in the alternates must not ghost into the result.
        std::vector<Planes> moving = frames;
        for (int i = 1; i < count; ++i) {
            for (int p = 0; p < 4; ++p) {
                for (int y = 80; y < 120; ++y)
                    for (int x = 100 + 4 * i; x < 140 + 4 * i; ++x)
                        moving[i].phase[p][std::size_t(y) * moving[i].width + x] = 0.95f;
            }
        }
        pointers.clear();
        for (const Planes &f : moving) pointers.push_back(&f);
        const Planes deghosted = merge(pointers, alignments, noise, options, nullptr);
        double ghost = 0;
        for (int y = 90; y < 110; ++y)
            for (int x = 150; x < 160; ++x)
                ghost = std::max(ghost, double(deghosted.phase[1][std::size_t(y) * deghosted.width + x]
                                               - clean.phase[1][std::size_t(y) * clean.width + x]));
        QVERIFY2(ghost < 0.12, qPrintable(QStringLiteral("ghost %1").arg(ghost)));
    }

    void shakenFramesCountLess()
    {
        // Eight noisy frames of fine detail, four of them shaken (6 plane
        // pixels sideways). The merge cannot tell that much blur from the
        // noise of one frame and averages the shaken frames in, which
        // softens the picture. Told how far each frame moved
        // (MergeOptions::frameBlur), it takes the fine detail from the
        // steady frames and still uses the shaken ones where there is only
        // noise to reduce.
        const Scene scene = detailScene(512, 384);
        QVERIFY(scene.width);
        const int count = 8, shift = 6;
        const Planes clean = toPlanes(mosaicFrame(scene, 0, 0, 0, 0.5, 0, 0, 9), 1.0);
        Planes cleanShaken = clean;
        for (int p = 0; p < 4; ++p) {
            for (int y = 0; y < clean.height; ++y) {
                for (int x = 0; x < clean.width; ++x) {
                    double sum = 0;
                    for (int k = 0; k < shift; ++k)
                        sum += clean.phase[p][std::size_t(y) * clean.width + std::min(clean.width - 1, x + k)];
                    cleanShaken.phase[p][std::size_t(y) * clean.width + x] = float(sum / shift);
                }
            }
        }
        std::vector<float> blur;
        for (int i = 1; i < count; ++i) blur.push_back(i >= 4 ? float(shift) : 0.0f);
        const std::vector<Alignment> alignments(count - 1);
        Planes evenLow;
        MergeStats evenLowStats;
        // From clean daylight to a dark room: noise per pixel of 1%, 3% and
        // 6% of the range.
        const double levels[3][2] = {{2e-4, 1e-5}, {1.5e-3, 1e-4}, {6e-3, 4e-4}};
        for (int level = 0; level < 3; ++level) {
            const double s = levels[level][0], o = levels[level][1];
            std::mt19937 random(5 + level);
            std::vector<Planes> frames;
            for (int i = 0; i < count; ++i) {
                Planes frame = i >= 4 ? cleanShaken : clean;
                for (int p = 0; p < 4; ++p) {
                    for (float &v : frame.phase[p]) {
                        std::normal_distribution<double> noise(0.0, std::sqrt(s * v + o));
                        v = float(v + noise(random));
                    }
                }
                frames.push_back(frame);
            }
            std::vector<const Planes *> pointers;
            for (const Planes &f : frames) pointers.push_back(&f);
            NoiseModel noise;
            QVERIFY(noiseFromProfile({s, o}, &noise));
            MergeOptions options;
            options.spatialStrength = 0;
            MergeStats evenStats, weightedStats;
            const Planes even = merge(pointers, alignments, noise, options, &evenStats);
            options.frameBlur = &blur;
            const Planes weighted = merge(pointers, alignments, noise, options, &weightedStats);
            options.frameBlur = nullptr;
            const Planes steadyOnly = merge({pointers[0], pointers[1], pointers[2], pointers[3]},
                                            std::vector<Alignment>(3), noise, options, nullptr);
            const double evenError = rmsError(even, clean, 16), weightedError = rmsError(weighted, clean, 16);
            const double steadyError = rmsError(steadyOnly, clean, 16);
            // At edges (where the shake shows) and on even areas.
            auto partError = [&clean](const Planes &merged, bool edges) {
                double sum = 0;
                long n = 0;
                for (int p = 0; p < 4; ++p) {
                    for (int y = 16; y < clean.height - 16; ++y) {
                        for (int x = 16; x < clean.width - 16; ++x) {
                            const std::size_t i = std::size_t(y) * clean.width + x;
                            const bool edge = std::abs(clean.phase[p][i + 2] - clean.phase[p][i - 2]) > 0.04f;
                            if (edge != edges) continue;
                            const double d = merged.phase[p][i] - clean.phase[p][i];
                            sum += d * d;
                            ++n;
                        }
                    }
                }
                return std::sqrt(sum / std::max(1L, n));
            };
            qInfo("shaken frames, noise level %d: rms even %.5f, weighted %.5f, the four steady alone %.5f; "
                  "frames %.1f of %d, rejection %.3f", level, evenError, weightedError, steadyError,
                  weightedStats.weightedFrames, count, evenStats.rejection);
            qInfo("   at edges: even %.5f, weighted %.5f, steady %.5f; even areas: even %.5f, weighted %.5f, steady %.5f",
                  partError(even, true), partError(weighted, true), partError(steadyOnly, true),
                  partError(even, false), partError(weighted, false), partError(steadyOnly, false));
            // Overall as good as averaging all eight (within 3% in the
            // darkest case) and better than dropping the shaken four. At
            // edges, where the shake shows,
            // as good as the steady four alone and clearly better than all
            // eight (while one frame's noise still lets the detail
            // through); on even areas nearly the noise of all eight.
            QVERIFY2(weightedError < 1.03 * evenError, qPrintable(QStringLiteral("%1 vs %2").arg(weightedError).arg(evenError)));
            QVERIFY2(weightedError < 1.01 * steadyError,
                     qPrintable(QStringLiteral("%1 vs %2").arg(weightedError).arg(steadyError)));
            QVERIFY(partError(weighted, true) < 1.02 * partError(steadyOnly, true));
            if (level < 2) QVERIFY(partError(weighted, true) < 0.9 * partError(even, true));
            QVERIFY(partError(weighted, false) < 1.04 * partError(even, false));
            QCOMPARE(evenStats.weightedFrames, double(count));
            QVERIFY(weightedStats.weightedFrames > 4.0 && weightedStats.weightedFrames < 8.0);
            // The tile map still counts between one frame and all of them.
            for (float frames : weightedStats.tileFrames) QVERIFY(frames >= 0.99f && frames <= count + 0.01f);
            // No frame beyond the reference's blur: exactly the plain merge.
            const std::vector<float> none(count - 1, 0.1f);
            options.frameBlur = &none;
            const Planes same = merge(pointers, alignments, noise, options, nullptr);
            for (int p = 0; p < 4; ++p) QVERIFY(same.phase[p] == even.phase[p]);
        }
        // Blur per frame from the gyroscope (sensor pixels, the reference
        // first) as that excess in plane pixels; none when a frame has no
        // reading.
        const std::vector<float> excess = shakeBlurExcess({3.0, 3.0, 5.0, 1.0});
        QCOMPARE(int(excess.size()), 3);
        QCOMPARE(excess[0], 0.0f);
        QVERIFY(std::abs(excess[1] - 2.0f) < 1e-5f);
        QCOMPARE(excess[2], 0.0f);
        QVERIFY(shakeBlurExcess({3.0, -1.0, 2.0}).empty());
        QVERIFY(shakeAllowsReference(1.4, 1.0) && !shakeAllowsReference(1.6, 1.0));
        QVERIFY(shakeAllowsReference(9.9, 8.0) && !shakeAllowsReference(10.1, 8.0));
    }

    void gyroShake()
    {
        // Turning at 0.01 rad/s about x for 100 ms with a focal length of
        // 3000 px: the picture travels 3 px.
        GyroTrace::Trace trace;
        const int64_t ms = 1000000;
        for (int i = 0; i <= 40; ++i) trace.add({1000 * ms + i * 10 * ms, 0.01, 0.0, 0.0});
        GyroTrace::Shake shake = trace.shake(1100 * ms, 1200 * ms, 3000, 1400);
        QVERIFY(std::abs(shake.blurPx - 3.0) < 1e-6);
        QVERIFY(std::abs(shake.shiftY - 3.0) < 1e-6 && std::abs(shake.shiftX) < 1e-9);
        QCOMPARE(shake.samples, 9);
        // Between readings too (speeds in a straight line between them).
        shake = trace.shake(1103 * ms, 1118 * ms, 3000, 1400);
        QVERIFY(std::abs(shake.blurPx - 0.45) < 1e-6);
        // Not covered by readings: no answer.
        QVERIFY(trace.shake(900 * ms, 1100 * ms, 3000, 1400).blurPx < 0);
        QVERIFY(trace.shake(1350 * ms, 1450 * ms, 3000, 1400).blurPx < 0);
        // There and back: the blur is the path's extent, not where it ends.
        GyroTrace::Trace swing;
        for (int i = 0; i <= 20; ++i) swing.add({i * 10 * ms, 0.0, i < 10 ? 0.02 : -0.02, 0.0});
        shake = swing.shake(0, 200 * ms, 3000, 1400);
        QVERIFY(shake.blurPx > 5.0 && shake.blurPx < 6.1);
        QVERIFY(std::abs(shake.shiftX) < 0.7);
        // Turning about the lens axis counts at the given radius.
        GyroTrace::Trace roll;
        for (int i = 0; i <= 20; ++i) roll.add({i * 10 * ms, 0.0, 0.0, 0.01});
        QVERIFY(std::abs(roll.shake(50 * ms, 150 * ms, 3000, 1400).blurPx - 1.4) < 1e-6);
        // A pause in the readings, or a clock that went back: no answer.
        GyroTrace::Trace gap;
        gap.add({0, 0.01, 0, 0});
        gap.add({10 * ms, 0.01, 0, 0});
        gap.add({200 * ms, 0.01, 0, 0});
        QVERIFY(gap.shake(5 * ms, 150 * ms, 3000, 1400).blurPx < 0);
        gap.add({100 * ms, 0.01, 0, 0});
        QCOMPARE(int(gap.size()), 1);
        // Stamps on either clock land on CLOCK_BOOTTIME; others are refused.
        char base = 0;
        const int64_t boot = 500000 * ms, mono = 400000 * ms, age = 1000 * ms;
        QCOMPARE(GyroTrace::boottimeFromStamp(boot - 20 * ms, boot, mono, age, &base), boot - 20 * ms);
        QCOMPARE(base, 'b');
        QCOMPARE(GyroTrace::boottimeFromStamp(mono - 20 * ms, boot, mono, age, &base), boot - 20 * ms);
        QCOMPARE(base, 'm');
        QVERIFY(GyroTrace::boottimeFromStamp(1234, boot, mono, age, &base) < 0);
        QCOMPARE(base, char(0));
        QVERIFY(GyroTrace::clockNs(CLOCK_BOOTTIME) > 0);
    }

    void mosaicMergeMatchesPlanes()
    {
        const Scene scene = detailScene(256, 192);
        std::vector<BayerFrame> mosaics;
        for (int i = 0; i < 3; ++i) mosaics.push_back(mosaicFrame(scene, 2, 2 * i, -2 * i, 0.5, 1e-3, 4e-5, 40 + i));
        const std::vector<double> gains{1.0, 1.0, 1.0};
        std::vector<Planes> planes;
        for (const BayerFrame &m : mosaics) planes.push_back(toPlanes(m, 1.0));
        const std::vector<float> gray = grayImage(planes[0]), mosaicGray = grayImage(mosaics[0], 1.0);
        for (std::size_t i = 0; i < gray.size(); ++i) QVERIFY(std::abs(gray[i] - mosaicGray[i]) < 1e-6);
        std::vector<Alignment> alignments;
        for (int i = 1; i < 3; ++i) alignments.push_back(align(gray, grayImage(planes[i]), planes[0].width, planes[0].height));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({1e-3, 4e-5}, &noise));
        const Planes a = merge({&planes[0], &planes[1], &planes[2]}, alignments, noise, MergeOptions(), nullptr);
        const Planes b = merge({&mosaics[0], &mosaics[1], &mosaics[2]}, gains, alignments, noise, MergeOptions(), nullptr);
        QVERIFY(rmsError(a, b, 0) < 1e-6);
    }

    void renderBurstFromFiles()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const Scene scene = detailScene(320, 240);
        QStringList paths;
        for (int i = 0; i < 4; ++i) {
            const bool packed = i == 3; // RAW10 frames are accepted too
            const BayerFrame frame = mosaicFrame(scene, 3, 2 * i, -2 * i, 0.4, 1e-3, 4e-5, 70 + i);
            const QString raw = dir.path() + QStringLiteral("/frame%1.raw").arg(i);
            QFile file(raw);
            QVERIFY(file.open(QIODevice::WriteOnly));
            QByteArray bytes;
            for (int y = 0; y < frame.height; ++y) {
                if (packed) {
                    for (int x = 0; x < frame.width; x += 4) {
                        unsigned char low = 0;
                        for (int k = 0; k < 4; ++k) {
                            const uint16_t v = frame.pixels[std::size_t(y) * frame.width + x + k];
                            bytes.append(char(v >> 2));
                            low |= (v & 3) << (k * 2);
                        }
                        bytes.append(char(low));
                    }
                } else {
                    for (int x = 0; x < frame.width; ++x) {
                        const uint16_t v = frame.pixels[std::size_t(y) * frame.width + x];
                        bytes.append(char(v & 255));
                        bytes.append(char(v >> 8));
                    }
                }
            }
            file.write(bytes);
            file.close();
            QJsonArray matrix;
            for (int k = 0; k < 9; ++k) matrix.append(QJsonArray{k % 4 == 0 ? 1 : 0, 1});
            const QJsonObject m{{"camera_id", "0"}, {"width", frame.width}, {"height", frame.height},
                                {"format", packed ? "RAW10" : "RAW16"}, {"bits_per_sample", packed ? 10 : 16},
                                {"row_stride", packed ? frame.width * 5 / 4 : frame.width * 2}, {"cfa", "BGGR"},
                                {"white_level", 1023}, {"black_level_pattern", QJsonArray{64, 64, 64, 64}},
                                {"raw_path", raw}, {"iso", 400}, {"exposure_time_ns", 10000000},
                                {"color_correction_gains", QJsonArray{2.0, 1.0, 1.0, 1.43}},
                                {"capture_color_transform", matrix}, {"noise_profile", QJsonArray{1e-3, 4e-5}},
                                {"bracket_rotation", 90}};
            QFile metadata(dir.path() + QStringLiteral("/frame%1.json").arg(i));
            QVERIFY(metadata.open(QIODevice::WriteOnly));
            metadata.write(QJsonDocument(m).toJson());
            paths << metadata.fileName();
        }
        RenderSettings settings;
        settings.targetGain = 2.5;
        QString error;
        const QString target = dir.path() + QStringLiteral("/merged.jpg");
        QVERIFY2(renderBurst(target, paths, 95, settings, &error), qPrintable(error));
        const QImage image(target);
        QCOMPARE(image.size(), QSize(240, 320)); // rotated
        QFile sidecar(dir.path() + QStringLiteral("/merged.json"));
        QVERIFY(sidecar.open(QIODevice::ReadOnly));
        const QJsonObject m = QJsonDocument::fromJson(sidecar.readAll()).object();
        QCOMPARE(m.value("bracket_count").toInt(), 4);
        const QJsonObject info = m.value("raw_pipeline").toObject();
        QCOMPARE(info.value("frames").toInt(), 4);
        QCOMPARE(info.value("noise_model_source").toString(), QStringLiteral("profile"));
        QVERIFY(!m.contains("raw_path"));

        // "Mirror selfies": bracket_mirror flips the upright photo
        // left-right and changes nothing else.
        {
            QStringList mirrored;
            for (int i = 0; i < paths.size(); ++i) {
                QFile in(paths[i]);
                QVERIFY(in.open(QIODevice::ReadOnly));
                QJsonObject frame = QJsonDocument::fromJson(in.readAll()).object();
                frame.insert("bracket_mirror", true);
                QFile out(dir.path() + QStringLiteral("/mirror%1.json").arg(i));
                QVERIFY(out.open(QIODevice::WriteOnly));
                out.write(QJsonDocument(frame).toJson());
                mirrored << out.fileName();
            }
            const QString mirrorTarget = dir.path() + QStringLiteral("/merged-mirror.jpg");
            QVERIFY2(renderBurst(mirrorTarget, mirrored, 95, settings, &error), qPrintable(error));
            const QImage flipped = QImage(mirrorTarget).convertToFormat(QImage::Format_RGB888);
            const QImage normal = image.convertToFormat(QImage::Format_RGB888);
            QCOMPARE(flipped.size(), normal.size());
            auto meanDifference = [](const QImage &a, const QImage &b) {
                double sum = 0;
                for (int y = 0; y < a.height(); ++y) {
                    const uchar *pa = a.constScanLine(y), *pb = b.constScanLine(y);
                    for (int x = 0; x < a.width() * 3; ++x) sum += std::abs(int(pa[x]) - int(pb[x]));
                }
                return sum / (a.width() * a.height() * 3.0);
            };
            const double asMirror = meanDifference(flipped, normal.mirrored(true, false));
            const double asNormal = meanDifference(flipped, normal);
            QVERIFY2(asMirror < 2.0 && asNormal > 4.0 * asMirror,
                     qPrintable(QStringLiteral("mirror %1 normal %2").arg(asMirror).arg(asNormal)));
        }

        // Single frame through the same entry point.
        QImage single;
        QJsonObject singleInfo;
        QVERIFY2(renderImage({paths[0]}, RenderSettings(), &single, &singleInfo, &error), qPrintable(error));
        QCOMPARE(single.size(), QSize(320, 240));

        // A frame still at the preview's exposure (camera applied the burst
        // exposure late) is dropped; frames matching the request are kept,
        // and so are all frames when none matches it.
        auto rewrite = [&](int index, const QString &name, qint64 exposure, qint64 requested) {
            QFile in(paths[index]);
            if (!in.open(QIODevice::ReadOnly)) return QString();
            QJsonObject m = QJsonDocument::fromJson(in.readAll()).object();
            m.insert("exposure_time_ns", double(exposure));
            if (requested > 0) {
                m.insert("exposure_time_requested_ns", double(requested));
                m.insert("sensor_sensitivity_requested", 400);
            }
            QFile out(dir.path() + "/" + name);
            if (!out.open(QIODevice::WriteOnly)) return QString();
            out.write(QJsonDocument(m).toJson());
            return out.fileName();
        };
        const qint64 nominal = 10000000, late = 40000000;
        for (const qint64 requested : {nominal, qint64(0)}) {
            QStringList burst;
            for (int i = 0; i < 4; ++i)
                burst << rewrite(i, QStringLiteral("late%1_%2.json").arg(requested).arg(i),
                                 i == 1 ? late : nominal + 7000 * i, requested);
            QImage merged;
            QJsonObject mergedInfo;
            QVERIFY2(renderImage(burst, settings, &merged, &mergedInfo, &error), qPrintable(error));
            QCOMPARE(mergedInfo.value("frames").toInt(), 3);
            QCOMPARE(mergedInfo.value("exposure_outliers").toInt(), 1);
        }
        QStringList ignored;
        for (int i = 0; i < 3; ++i)
            ignored << rewrite(i, QStringLiteral("ignored%1.json").arg(i), late, nominal);
        QImage kept;
        QJsonObject keptInfo;
        QVERIFY2(renderImage(ignored, settings, &kept, &keptInfo, &error), qPrintable(error));
        QCOMPARE(keptInfo.value("frames").toInt(), 3);
        QVERIFY(!keptInfo.contains("exposure_outliers"));

        // Mismatched geometry is rejected without output.
        QFile other(paths[1]);
        QVERIFY(other.open(QIODevice::ReadOnly));
        QJsonObject bad = QJsonDocument::fromJson(other.readAll()).object();
        other.close();
        bad.insert("camera_id", "1");
        QFile badFile(dir.path() + "/bad.json");
        QVERIFY(badFile.open(QIODevice::WriteOnly));
        badFile.write(QJsonDocument(bad).toJson());
        badFile.close();
        QVERIFY(!renderBurst(dir.path() + "/bad.jpg", {paths[0], badFile.fileName()}, 90, settings, &error));
        QVERIFY(!QFile::exists(dir.path() + "/bad.jpg"));

        // Partly written frames (the Xperia 10 III's RAW: data in the first
        // quarter of the buffer, the rest never written) are left out; when
        // all are, the error says the camera's RAW output is damaged.
        auto damaged = [&](int index) {
            QFile in(paths[index]);
            if (!in.open(QIODevice::ReadOnly)) return QString();
            QJsonObject m = QJsonDocument::fromJson(in.readAll()).object();
            QFile source(m.value("raw_path").toString());
            if (!source.open(QIODevice::ReadOnly)) return QString();
            QByteArray bytes = source.readAll();
            const int stride = m.value("row_stride").toInt(), height = m.value("height").toInt();
            std::fill(bytes.begin() + qint64(stride) * (height / 4), bytes.end(), char(0));
            QFile raw(dir.path() + QStringLiteral("/damaged%1.raw").arg(index));
            if (!raw.open(QIODevice::WriteOnly)) return QString();
            raw.write(bytes);
            m.insert("raw_path", raw.fileName());
            QFile out(dir.path() + QStringLiteral("/damaged%1.json").arg(index));
            if (!out.open(QIODevice::WriteOnly)) return QString();
            out.write(QJsonDocument(m).toJson());
            return out.fileName();
        };
        QImage partly;
        QJsonObject partlyInfo;
        QVERIFY2(renderImage({paths[0], damaged(1), paths[2]}, settings, &partly, &partlyInfo, &error),
                 qPrintable(error));
        QCOMPARE(partlyInfo.value("frames").toInt(), 2);
        QCOMPARE(partlyInfo.value("damaged_frames").toInt(), 1);
        QVERIFY(!renderBurst(dir.path() + "/damaged.jpg", {damaged(0), damaged(1), damaged(2)}, 90, settings, &error));
        QVERIFY2(isRawFramesDamagedError(error), qPrintable(error));
        QVERIFY(!QFile::exists(dir.path() + "/damaged.jpg"));
        QVERIFY(!renderImage({damaged(0)}, settings, &partly, &partlyInfo, &error));
        QVERIFY2(isRawFramesDamagedError(error), qPrintable(error));
    }

    void damagedFrameCheck()
    {
        const int width = 64, height = 48;
        const double black[4] = {64, 64, 64, 64};
        std::vector<uint16_t> pixels(std::size_t(width) * height);
        // A dark frame: noise around the black level, some below it.
        unsigned seed = 1;
        for (uint16_t &v : pixels) {
            seed = seed * 1103515245u + 12345u;
            v = uint16_t(60 + (seed >> 16) % 9);
        }
        QVERIFY(rawFrameDamage(pixels.data(), width, height, black).isEmpty());
        // A few unwritten rows (under an eighth) are tolerated...
        std::fill(pixels.end() - 5 * width, pixels.end(), uint16_t(0));
        QVERIFY(rawFrameDamage(pixels.data(), width, height, black).isEmpty());
        // ...an eighth is not, nor three quarters.
        std::fill(pixels.end() - 6 * width, pixels.end(), uint16_t(0));
        QCOMPARE(rawFrameDamage(pixels.data(), width, height, black), QStringLiteral("6 of 48 rows unwritten"));
        std::fill(pixels.begin() + 12 * width, pixels.end(), uint16_t(0));
        QVERIFY(!rawFrameDamage(pixels.data(), width, height, black).isEmpty());
        // A row with one written pixel is written.
        for (int y = 12; y < height; ++y) pixels[std::size_t(y) * width + width - 1] = 64;
        QVERIFY(rawFrameDamage(pixels.data(), width, height, black).isEmpty());
        // A camera reporting black 0 is not judged: its dark rows can be 0.
        std::fill(pixels.begin(), pixels.end(), uint16_t(0));
        const double zero[4] = {0, 0, 0, 0};
        QVERIFY(rawFrameDamage(pixels.data(), width, height, zero).isEmpty());
        QVERIFY(!rawFrameDamage(pixels.data(), width, height, black).isEmpty());
    }

    void hotPixelsRemoved()
    {
        // A dark, noisy scene on a tripod with a small light and an edge;
        // hot pixels of several strengths, one next to the edge, two side by
        // side and one that blinks.
        Scene scene;
        scene.width = 256;
        scene.height = 192;
        const auto fill = [&](double level) { scene.rgb.assign(std::size_t(scene.width) * scene.height * 3, float(level)); };
        fill(0.03);
        for (int y = 0; y < scene.height; ++y)
            for (int x = 200; x < scene.width; ++x)
                for (int c = 0; c < 3; ++c) scene.rgb[(std::size_t(y) * scene.width + x) * 3 + c] = 0.3f;
        // A distant lamp: a point as the lens draws it.
        for (int y = 96; y <= 104; ++y)
            for (int x = 96; x <= 104; ++x)
                for (int c = 0; c < 3; ++c)
                    scene.rgb[(std::size_t(y) * scene.width + x) * 3 + c]
                            += float(0.8 * std::exp(-0.5 * (std::pow(x - 100, 2) + std::pow(y - 100, 2)) / (0.7 * 0.7)));
        const std::vector<std::array<int, 3>> hot{{{40, 40, 30}}, {{71, 50, 100}}, {{120, 33, 900}}, {{197, 60, 60}},
                                                 {{150, 120, 700}}, {{152, 120, 650}}, {{60, 140, 380}}};
        for (const bool handheld : {false, true}) {
            std::vector<BayerFrame> frames, clean;
            for (int i = 0; i < 8; ++i) {
                const int shift = handheld ? 2 * (i % 3) : 0;
                clean.push_back(mosaicFrame(scene, 0, shift, shift, 1.0, 3e-4, 1e-5, 300 + i));
                frames.push_back(clean.back());
                for (const auto &h : hot) {
                    // The last one blinks.
                    if (h == hot.back() && i % 4 == 1) continue;
                    uint16_t &p = frames.back().pixels[std::size_t(h[1]) * scene.width + h[0]];
                    p = uint16_t(std::min(1023, p + h[2]));
                }
            }
            std::vector<BayerFrame *> pointers, cleanPointers;
            for (int i = 0; i < 8; ++i) {
                pointers.push_back(&frames[i]);
                cleanPointers.push_back(&clean[i]);
            }
            const std::vector<BayerFrame> untouched = clean;
            QCOMPARE(repairHotPixels(cleanPointers), 0);
            QCOMPARE(repairHotPixels({pointers[0], pointers[1], pointers[2]}), 0);
            QCOMPARE(repairHotPixels(pointers), int(hot.size()));
            for (int i = 0; i < 8; ++i) {
                QVERIFY(clean[i].pixels == untouched[i].pixels);
                for (std::size_t p = 0; p < clean[i].pixels.size(); ++p) {
                    bool isHot = false;
                    for (const auto &h : hot) isHot = isHot || p == std::size_t(h[1]) * scene.width + h[0];
                    if (isHot) QVERIFY(std::abs(int(frames[i].pixels[p]) - int(clean[i].pixels[p])) < 40);
                    else QCOMPARE(frames[i].pixels[p], clean[i].pixels[p]);
                }
            }
        }
    }

    void renderCapturedFile()
    {
        // RAWPIPELINE_RENDER=<sidecar.json>[,<sidecar.json>...] (a burst,
        // reference first) [RAWPIPELINE_OUT=<file.jpg>]
        // [RAWPIPELINE_CALIBRATION=<dir> RAWPIPELINE_MODEL=<model>]
        // [RAWPIPELINE_LEARNED=1 [RAWPIPELINE_GRAIN=<share>]]
        // [RAWPIPELINE_PLAIN_MERGE=1] [RAWPIPELINE_LEARNED_FROM=<severity>]
        // [RAWPIPELINE_KEEP_HOT=1] [RAWPIPELINE_NO_SR=1]
        // [RAWPIPELINE_NO_LENS_SHARPNESS=1] [RAWPIPELINE_NO_NOISE_CALIBRATION=1] [RAWPIPELINE_TARGET_GAIN=<the photo's
        // target_gain>] [RAWPIPELINE_NO_LIFT=1] [RAWPIPELINE_NO_CAST=1]:
        // render a device capture on the host (not run by default).
        const QString metadata = qEnvironmentVariable("RAWPIPELINE_RENDER");
        if (metadata.isEmpty()) QSKIP("set RAWPIPELINE_RENDER=<sidecar.json> to run");
        RenderSettings settings;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_CALIBRATION"))
            settings.calibrationDirs << qEnvironmentVariable("RAWPIPELINE_CALIBRATION");
        settings.deviceModel = qEnvironmentVariable("RAWPIPELINE_MODEL");
        if (qEnvironmentVariableIsSet("RAWPIPELINE_SPATIAL"))
            settings.spatialDenoise = qEnvironmentVariable("RAWPIPELINE_SPATIAL").toDouble();
        if (qEnvironmentVariableIsSet("RAWPIPELINE_FLOOR"))
            settings.spatialFloor = qEnvironmentVariable("RAWPIPELINE_FLOOR").toDouble();
        if (qEnvironmentVariableIsSet("RAWPIPELINE_PILOT"))
            settings.spatialPilot = qEnvironmentVariable("RAWPIPELINE_PILOT").toDouble();
        if (qEnvironmentVariableIsSet("RAWPIPELINE_TARGET_GAIN"))
            settings.targetGain = qEnvironmentVariable("RAWPIPELINE_TARGET_GAIN").toDouble();
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_SR"))
            settings.superResolution = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_TONE"))
            settings.toneRefinements = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_LIFT"))
            settings.exposureCorrection = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_CAST"))
            settings.castCorrection = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_SHAKE"))
            settings.shakeWeights = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_NOISE_CALIBRATION"))
            settings.noiseCalibration = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_NO_LENS_SHARPNESS"))
            settings.lensSharpness = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_KEEP_HOT"))
            settings.hotPixelRepair = false;
        // As on the phone for noisy bursts (needs a GPU here too).
        if (qEnvironmentVariableIsSet("RAWPIPELINE_LEARNED"))
            settings.learnedDenoise = true;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_LEARNED_FROM"))
            settings.learnedMinSeverity = qEnvironmentVariable("RAWPIPELINE_LEARNED_FROM").toDouble();
        if (qEnvironmentVariableIsSet("RAWPIPELINE_PLAIN_MERGE"))
            settings.steadyMerge = false;
        if (qEnvironmentVariableIsSet("RAWPIPELINE_GRAIN"))
            settings.learnedGrain = qEnvironmentVariable("RAWPIPELINE_GRAIN").toDouble();
        QImage image;
        QJsonObject info;
        QString error;
        QElapsedTimer timer;
        timer.start();
        QVERIFY2(renderImage(metadata.split(QLatin1Char(',')), settings, &image, &info, &error),
                 qPrintable(error));
        qInfo("rendered in %lld ms: %s", timer.elapsed(), QJsonDocument(info).toJson(QJsonDocument::Compact).constData());
        const QString out = qEnvironmentVariable("RAWPIPELINE_OUT", QStringLiteral("rendered.jpg"));
        QVERIFY(image.save(out, nullptr, 92));
    }

    void denoiseStages()
    {
        // RAWPIPELINE_STAGES=<sidecar.json>: noise left after the spatial
        // denoise in the flattest dark patch of a device capture (diagnostic).
        const QString metadata = qEnvironmentVariable("RAWPIPELINE_STAGES");
        if (metadata.isEmpty()) QSKIP("set RAWPIPELINE_STAGES=<sidecar.json> to run");
        QFile file(metadata);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QJsonObject m = QJsonDocument::fromJson(file.readAll()).object();
        BayerFrame frame;
        frame.width = m.value("width").toInt();
        frame.height = m.value("height").toInt();
        frame.white = m.value("white_level").toDouble();
        frame.cfa = 3;
        for (int k = 0; k < 4; ++k) frame.black[k] = m.value("black_level_pattern").toArray()[k].toDouble();
        QFile raw(m.value("raw_path").toString());
        QVERIFY(raw.open(QIODevice::ReadOnly));
        frame.pixels.resize(std::size_t(frame.width) * frame.height);
        raw.read(reinterpret_cast<char *>(frame.pixels.data()), qint64(frame.pixels.size() * 2));
        const Planes planes = toPlanes(frame, 1.0);
        const NoiseModel noise = estimateNoise(planes);
        // Flattest 64x64 block of the green plane among dark ones.
        auto residualVar = [&](const Planes &p, int bx, int by) {
            double sum2 = 0;
            for (int y = by + 1; y < by + 63; ++y)
                for (int x = bx + 1; x < bx + 63; ++x) {
                    const std::vector<float> &g = p.phase[1];
                    const std::size_t i = std::size_t(y) * p.width + x;
                    const double r = g[i] - 0.25 * (g[i - 1] + g[i + 1] + g[i - p.width] + g[i + p.width]);
                    sum2 += r * r;
                }
            return sum2 / (62 * 62);
        };
        int bestX = 0, bestY = 0;
        double best = 1e9;
        for (int by = 64; by < planes.height - 128; by += 64)
            for (int bx = 64; bx < planes.width - 128; bx += 64) {
                double mean = 0;
                for (int y = by; y < by + 64; ++y) for (int x = bx; x < bx + 64; ++x) mean += planes.phase[1][std::size_t(y) * planes.width + x];
                mean /= 4096;
                const double v = residualVar(planes, bx, by);
                if (mean < 0.02 && v < best) { best = v; bestX = bx; bestY = by; }
            }
        qInfo("patch %d,%d raw residual var %.3e", bestX, bestY, best);
        const char *names[] = {"ratio k1", "ratio k4 floor.5", "pilot 2, k2 floor.5", "pilot 3, k3 floor.5"};
        const double strengths[] = {1, 4, 2, 3};
        const double floors[] = {0, 0.5, 0.5, 0.5};
        const double pilots[] = {0, 0, 2, 3};
        for (int c = 0; c < 4; ++c) {
            MergeOptions options;
            options.spatialStrength = strengths[c];
            options.spatialFloor = floors[c];
            options.spatialPilot = pilots[c];
            const Planes out = merge({&planes}, {}, noise, options, nullptr);
            qInfo("%-22s residual var %.3e (%.1fx lower noise)", names[c], residualVar(out, bestX, bestY),
                  std::sqrt(best / residualVar(out, bestX, bestY)));
        }
    }

    void fullSizeBenchmark()
    {
        // RAWPIPELINE_BENCH=<frames>: time a full 4096x3072 burst (not run by default).
        const int count = qEnvironmentVariableIntValue("RAWPIPELINE_BENCH");
        if (count <= 0) QSKIP("set RAWPIPELINE_BENCH=<frames> to run");
        const Scene scene = detailScene(4096, 3072);
        std::vector<BayerFrame> frames;
        for (int i = 0; i < count; ++i) frames.push_back(mosaicFrame(scene, 3, 4 * i, -2 * i, 0.3, 2e-3, 1e-4, 300 + i));
        QElapsedTimer timer;
        timer.start();
        std::vector<const BayerFrame *> pointers;
        std::vector<double> gains(count, 1.0);
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<float> ref = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i) alignments.push_back(align(ref, greenImage(frames[i], 1.0), 2048, 1536));
        const qint64 alignMs = timer.restart();
        NoiseModel noise;
        QVERIFY(noiseFromProfile({2e-3, 1e-4}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        const qint64 mergeMs = timer.restart();
        std::vector<float> detail = superResolveGreen(pointers, gains, alignments, merged, noise);
        const qint64 srMs = timer.restart();
        FinishOptions options = finishOptions(3);
        options.targetGain = 3.3;
        options.detailGreen = &detail;
        const RgbImage image = finish(merged, options, nullptr);
        qInfo("4096x3072 x%d on %u threads: align %lld ms, merge %lld ms, super-resolution %lld ms, finish %lld ms",
              count, std::thread::hardware_concurrency(), alignMs, mergeMs, srMs, timer.elapsed());
        QCOMPARE(image.width, 4096);
    }

    void noiseCalibration()
    {
        NoiseCalibration jolla;
        jolla.width = 4096;
        jolla.height = 3072;
        jolla.scalePerIso = 3.1e-7;
        jolla.maxIso = 12400;
        jolla.offset = {{1.9e-7, 3.9e-10, 2.0e-13}};
        QVERIFY(!jolla.valid()); // no modes
        jolla.modes = {{2, 0, 205, 0, 340}, {1, 205, 1e9, 0, 340}, {2, 0, 1e9, 600, 1e9}};
        QVERIFY(jolla.valid());
        NoiseModel low, high, tripod, top, beyond;
        QVERIFY(jolla.model(200, 10, &low) && jolla.model(400, 10, &high));
        QCOMPARE(low.scale[0], high.scale[0]); // twice the gain up to ISO 200
        QVERIFY(jolla.model(400, 660, &tripod));
        QVERIFY(std::abs(tripod.scale[3] / high.scale[3] - 2) < 1e-9 && tripod.offset[0] > high.offset[0]);
        QVERIFY(jolla.model(12800, 66, &top) && jolla.model(19200, 66, &beyond));
        QCOMPARE(top.meanVariance(0.1), beyond.meanVariance(0.1));
        // Exposure times nobody measured, and nonsense.
        QVERIFY(!jolla.model(400, 450, &high) && !jolla.model(0, 10, &high) && !jolla.model(400, 0, &high));
        // Texture reads as noise; the calibration stands. A frame quieter
        // than it can be is from another sensor mode.
        NoiseModel textured = low, quiet = low;
        for (int p = 0; p < 4; ++p) {
            textured.scale[p] *= 5;
            quiet.scale[p] *= 0.5;
            quiet.offset[p] *= 0.5;
        }
        QVERIFY(noiseCalibrationFits(low, low, 0.1) && noiseCalibrationFits(low, textured, 0.1));
        QVERIFY(!noiseCalibrationFits(low, quiet, 0.1));
        QVERIFY(noiseCalibrationFits(low, quiet, -1)); // nothing measured
    }

    void burstPlanning()
    {
        const int64_t minT = 10000, maxT = 2000000000;
        // Bright, heavily clipped daylight: deep underexposure at base ISO.
        // A camera that meters beyond its manual range (ISO 15537 at 60 ms
        // against ISO 2400 and 100 ms at most): the frames at the metered
        // exposure by its own exposure control, when that may take them.
        {
            BurstScene own;
            own.autoExposure = true;
            const BurstPlan clamped = planBurst(60000000, 15537, 0.0, 100000, 100000000, 100, 2400, 16, true, true);
            QVERIFY(!clamped.autoExposure);
            QCOMPARE(clamped.iso, 2400);
            QVERIFY(clamped.underexposureEv > 1.9);
            const BurstPlan automatic = planBurst(60000000, 15537, 0.0, 100000, 100000000, 100, 2400, 16, true, true, own);
            QVERIFY(automatic.autoExposure);
            QCOMPARE(automatic.iso, 15537);
            QCOMPARE(automatic.exposureNs, int64_t(60000000));
            QCOMPARE(automatic.frames, 16);
            QVERIFY(std::abs(automatic.underexposureEv) < 1e-9);
            QCOMPARE(automatic.targetGain, 1.0);
            // Within the manual range nothing changes.
            const BurstPlan inside = planBurst(60000000, 1200, 0.0, 100000, 100000000, 100, 2400, 8, true, false, own);
            QVERIFY(!inside.autoExposure);
            const BurstPlan manual = planBurst(60000000, 1200, 0.0, 100000, 100000000, 100, 2400, 8, true, false);
            QCOMPARE(inside.iso, manual.iso);
            QCOMPARE(inside.exposureNs, manual.exposureNs);
        }
        BurstPlan day = planBurst(4000000, 50, 0.15, minT, maxT, 50, 6400, 8);
        QCOMPARE(day.iso, 50);
        QVERIFY(day.exposureNs < 4000000 / 4);
        QVERIFY(std::abs(day.targetGain - std::pow(2.0, 2.5)) < 0.1);
        QVERIFY(day.frames >= 6 && day.frames <= 8);
        // Unclipped daylight: mild underexposure, fewer frames.
        BurstPlan soft = planBurst(4000000, 50, 0.0, minT, maxT, 50, 6400, 8);
        QVERIFY(std::abs(soft.underexposureEv - 0.5) < 0.05);
        QVERIFY(soft.frames < day.frames);
        // Night: metered at 1/15 s ISO 3200 -> the handheld limit applies and
        // the gain covers the rest, with the maximum frame count.
        BurstPlan night = planBurst(66666666, 3200, 0.001, minT, maxT, 50, 6400, 8);
        QVERIFY(night.exposureNs <= 66666667);
        QVERIFY(night.iso <= 3200);
        QCOMPARE(night.frames, 8);
        QVERIFY(std::abs(night.underexposureEv - 0.5) < 0.05);
        // Never beyond the sensor ranges; invalid input yields no plan.
        // Overcast handheld (preview 1/30 s ISO 213): short frames at a
        // higher gain rather than shake-prone 1/30 s ones.
        BurstPlan overcast = planBurst(33333333, 213, 0.0, minT, maxT, 50, 6400, 8);
        QVERIFY(overcast.exposureNs <= 16666667);
        QVERIFY(overcast.iso <= 800);
        // Dim room (preview 1/15 s ISO 584): 1/30 s, not 1/15 s.
        BurstPlan room = planBurst(66666666, 584, 0.0, minT, maxT, 50, 6400, 8);
        QVERIFY(room.exposureNs <= 33333334 && room.exposureNs > 16666667);
        QVERIFY(room.iso <= 3200);
        // Darker room (preview 1/20 s ISO 3262, a real capture that came
        // out shaken at 1/15 s): still 1/30 s.
        BurstPlan evening = planBurst(49992000, 3262, 0.01, minT, maxT, 100, 19200, 8);
        QVERIFY(evening.exposureNs <= 33333334);
        QVERIFY(evening.iso <= 3200);
        // Night mode in the dark room (preview 70 ms ISO 17912, AE at its
        // limit): every frame, longer than handheld (up to 1/5 s), more
        // light than metered, brought back down by a target gain below 1.
        BurstPlan nightRoom = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 8, false, true);
        QCOMPARE(nightRoom.frames, 8);
        QVERIFY(nightRoom.exposureNs > 70000000 && nightRoom.exposureNs <= 200000000);
        QVERIFY(nightRoom.targetGain < 1.0);
        // 16 frames when the app asks for them (night mode), still at most 1/5 s each.
        BurstPlan night16 = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true);
        QCOMPARE(night16.frames, 16);
        QVERIFY(night16.exposureNs <= 200000000);
        // Measured motion replaces the fixed steps: a steady hand gets longer,
        // cleaner frames, a shaky one shorter frames at a higher gain.
        BurstScene steady, shaky, subjects;
        steady.motion = 0.002;   // ~8 px/s at 4096 px
        shaky.motion = 0.03;     // ~120 px/s
        subjects.motion = 0.002;
        subjects.subjectMotion = 0.2;
        BurstPlan roomSteady = planBurst(66666666, 584, 0.0, minT, maxT, 50, 6400, 8, false, false, steady);
        BurstPlan roomShaky = planBurst(66666666, 584, 0.0, minT, maxT, 50, 6400, 8, false, false, shaky);
        BurstPlan roomSubjects = planBurst(66666666, 584, 0.0, minT, maxT, 50, 6400, 8, false, false, subjects);
        // Not longer than 1/30 s by hand while there is gain to spare, however
        // steady it looks (real photos were blurred by 2 pixels at 1/15 s);
        // resting on something, the longer frames stay.
        QVERIFY(roomSteady.exposureNs <= 33333334 && roomSteady.exposureNs > 33000000);
        QVERIFY(roomSteady.iso <= 1600);
        QCOMPARE(roomSteady.frames, 8);
        BurstScene resting = steady;
        resting.stillSeconds = 1.5;
        BurstPlan roomResting = planBurst(66666666, 584, 0.0, minT, maxT, 50, 6400, 8, false, false, resting);
        QVERIFY(roomResting.exposureNs > 60000000 && roomResting.iso < roomSteady.iso);
        // The ultra-wide's YUV frames are planned as before.
        QVERIFY(planBurst(66666666, 584, 0.0, minT, maxT, 100, 2400, 8, true, false, steady).exposureNs > 60000000);
        // From bright to dark: the same light in all, the time and the gain
        // rising without a jump, 1/30 s up to ISO 1600, then ISO 1600 until
        // the frames are as long as a steady hand is trusted with.
        BurstPlan before;
        for (int iso = 60; iso <= 12800; iso = int(iso * 1.05) + 1) {
            const BurstPlan by = planBurst(66666667, iso, 0.0, minT, maxT, 50, 19200, 16, false, false, steady);
            const BurstPlan rest = planBurst(66666667, iso, 0.0, minT, maxT, 50, 19200, 16, false, false, resting);
            const QByteArray what = QStringLiteral("metered ISO %1: %2 ms ISO %3 x%4").arg(iso)
                    .arg(by.exposureNs / 1e6).arg(by.iso).arg(by.frames).toUtf8();
            QVERIFY2(std::abs(by.underexposureEv - rest.underexposureEv) < 0.02, what);
            QVERIFY2(by.exposureNs <= 33333334 || by.iso >= 1599, what);
            if (by.iso > 1601) { // dark: as before
                QCOMPARE(by.exposureNs, rest.exposureNs);
                QCOMPARE(by.frames, rest.frames);
            }
            QVERIFY2(by.frames >= rest.frames && by.frames <= 16, what);
            if (before.iso) {
                QVERIFY2(by.exposureNs >= before.exposureNs - 1 && by.exposureNs < 1.12 * before.exposureNs, what);
                QVERIFY2(by.iso >= before.iso - 1 && by.iso < 1.12 * before.iso + 2, what);
            }
            before = by;
        }
        QVERIFY(roomShaky.exposureNs < room.exposureNs && roomShaky.exposureNs >= 4000000);
        QVERIFY(roomSubjects.exposureNs <= 16666667);
        // Night on a steady surface: up to 1/3 s; handheld night stays shorter.
        BurstPlan nightSteady = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, steady);
        BurstScene still = steady;
        still.motion = 0.0;
        BurstPlan nightStill = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, still);
        BurstPlan nightShaky = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, shaky);
        QVERIFY(nightStill.exposureNs > 200000000 && nightStill.exposureNs <= 333333334);
        QVERIFY(nightSteady.exposureNs >= nightShaky.exposureNs);
        QVERIFY(nightShaky.exposureNs >= 66666666);
        QVERIFY(!nightStill.tripod && !nightShaky.tripod);
        // The gyroscope takes over in night mode: a steady hand by the
        // gyroscope gets longer frames even when the dark viewfinder's
        // shift estimate reads shaky (noise), and the reverse.
        BurstScene gyroSteady = shaky;
        gyroSteady.gyroMotion = 0.002;
        BurstScene gyroShaky = steady;
        gyroShaky.gyroMotion = 0.03;
        BurstPlan nightGyroSteady = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, gyroSteady);
        BurstPlan nightGyroShaky = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, gyroShaky);
        QCOMPARE(nightGyroSteady.exposureNs, nightSteady.exposureNs);
        QCOMPARE(nightGyroShaky.exposureNs, nightShaky.exposureNs);
        // Outside night mode the viewfinder still decides.
        QCOMPARE(planBurst(10000000, 3200, 0.0, minT, maxT, 50, 6400, 8, false, false, gyroSteady).exposureNs,
                 roomShaky.exposureNs);
        // On a tripod (still for a second by the gyroscope): frames of up
        // to 1 s, about 10 s in all, at a lower ISO for the same light.
        BurstScene tripod;
        tripod.motion = 0.01;      // dark viewfinder, noisy shift estimate
        tripod.gyroMotion = 0.001;
        tripod.stillSeconds = 1.5;
        BurstPlan nightTripod = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, tripod);
        qInfo("night tripod: %d frames of %.0f ms at ISO %d (handheld: %d of %.0f ms at ISO %d)", nightTripod.frames,
              nightTripod.exposureNs / 1e6, nightTripod.iso, nightShaky.frames, nightShaky.exposureNs / 1e6,
              nightShaky.iso);
        QVERIFY(nightTripod.tripod);
        QVERIFY(nightTripod.exposureNs > 333333334 && nightTripod.exposureNs <= 1000000000);
        QVERIFY(nightTripod.iso < nightStill.iso);
        QVERIFY(nightTripod.frames >= 4 && nightTripod.frames <= 16);
        QVERIFY(nightTripod.frames * nightTripod.exposureNs / 1e9 <= 10.5);
        // Not yet still long enough, a subject moving, or not night mode: no
        // tripod schedule.
        BurstScene settling = tripod;
        settling.stillSeconds = 0.5;
        BurstScene moving = tripod;
        moving.subjectMotion = 0.2;
        QVERIFY(!planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, settling).tripod);
        BurstPlan nightMoving = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, moving);
        QVERIFY(!nightMoving.tripod && nightMoving.exposureNs <= 66666667);
        QVERIFY(!planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, false, tripod).tripod);
        // A camera whose longest exposure is shorter keeps to it.
        BurstPlan shortSensor = planBurst(70000000, 17912, 0.0, minT, 400000000, 100, 19200, 16, false, true, tripod);
        QVERIFY(shortSensor.tripod && shortSensor.exposureNs <= 400000000 && shortSensor.frames == 16);
        // Jolla Phone 2 main camera (driver limit 0.66 s): 15 frames, about
        // 10 s, at the ISO for the shorter frames.
        BurstPlan jollaTripod = planBurst(70000000, 17912, 0.0, minT, 660000000, 100, 19200, 16, false, true, tripod);
        QVERIFY(jollaTripod.tripod && jollaTripod.exposureNs == 660000000 && jollaTripod.frames == 15);
        QVERIFY(jollaTripod.iso > nightTripod.iso);
        // A face in hard light gets headroom (a front-camera YUV selfie).
        BurstScene blownFace;
        blownFace.faceLuma = 0.9;
        blownFace.faceClipped = 0.1;
        BurstPlan selfie = planBurst(20000000, 200, 0.0, minT, maxT, 50, 6400, 8, true);
        BurstPlan selfieFace = planBurst(20000000, 200, 0.0, minT, maxT, 50, 6400, 8, true, false, blownFace);
        QVERIFY(selfieFace.underexposureEv > selfie.underexposureEv + 1.0);
        // A backlit face (dark in the viewfinder): the YUV burst is exposed
        // brighter than the meter, the bright window may clip.
        BurstScene backlitFace;
        backlitFace.faceLuma = 0.05;
        BurstPlan window = planBurst(1600000, 100, 0.1, minT, maxT, 50, 6400, 8, true);
        BurstPlan windowFace = planBurst(1600000, 100, 0.1, minT, maxT, 50, 6400, 8, true, false, backlitFace);
        QVERIFY(windowFace.underexposureEv <= -1.9 && window.underexposureEv > 1.0);
        // A dark face in a RAW burst raises the exposure gradually as it
        // gets darker (it used to jump by 2 EV, 4 EV in night mode, at 0.25),
        // and in night mode never past the metered exposure while a good
        // part of the frame is clipped.
        for (const bool nightMode : {false, true}) {
            BurstScene street;
            street.rawPeak = street.rawBright = 1.0;
            street.rawClipped = 0.12;
            const double plain = planBurst(20000000, 400, 0.12, minT, maxT, 100, 19200, 16, false, nightMode,
                                           street).underexposureEv;
            double previous = plain, darkest = plain;
            for (int step = 60; step >= 0; --step) {
                street.faceLuma = step / 100.0;
                darkest = planBurst(20000000, 400, 0.12, minT, maxT, 100, 19200, 16, false, nightMode,
                                    street).underexposureEv;
                QVERIFY2(darkest <= previous + 1e-3 && previous - darkest < 0.25,
                         qPrintable(QStringLiteral("face %1: %2 EV after %3 EV").arg(street.faceLuma)
                                    .arg(darkest).arg(previous)));
                if (step >= 30) QVERIFY(std::abs(darkest - plain) < 1e-6);
                previous = darkest;
            }
            qInfo("dark face, 12%% clipped, night=%d: %.2f EV under without it, %.2f with", nightMode, plain, darkest);
            QVERIFY(std::abs(plain - 2.5) < 0.05);
            QVERIFY(std::abs(darkest - 0.5) < 0.05);
        }
        // With nothing clipped, a dark face in night mode gets night mode's light.
        BurstScene dim;
        dim.rawPeak = dim.rawBright = 0.3;
        dim.faceLuma = 0.1;
        QVERIFY(planBurst(20000000, 1600, 0.0, minT, maxT, 100, 19200, 16, false, true, dim).underexposureEv < -1.45);
        BurstPlan limited = planBurst(1000000000, 6400, 0.0, minT, 50000000, 50, 6400, 8);
        QVERIFY(limited.exposureNs <= 50000000 && limited.iso <= 6400);
        QVERIFY(limited.targetGain > 1.0 && limited.targetGain <= 16.0);

        // A RAW frame measured in the viewfinder replaces the viewfinder's
        // guess. Snow at noon (a real scene): the viewfinder's top bin is
        // full, but the sensor is at half its range at the metered exposure.
        // No underexposure then: a little more light than metered instead,
        // by a longer frame at base ISO.
        BurstScene snow;
        snow.rawPeak = 0.48;
        BurstPlan snowGuess = planBurst(7900000, 100, 0.15, minT, maxT, 100, 19200, 16);
        BurstPlan snowMeasured = planBurst(7900000, 100, 0.15, minT, maxT, 100, 19200, 16, false, false, snow);
        qInfo("snow: guessed %.2f EV under (%.1f ms), measured %.2f EV (%.1f ms)", snowGuess.underexposureEv,
              snowGuess.exposureNs / 1e6, snowMeasured.underexposureEv, snowMeasured.exposureNs / 1e6);
        QVERIFY(snowGuess.underexposureEv > 2.4);
        QVERIFY(std::abs(snowMeasured.underexposureEv + RawOverMeteredEv) < 0.05);
        QCOMPARE(snowMeasured.iso, 100);
        QVERIFY(snowMeasured.exposureNs > 7900000 && snowMeasured.targetGain < 1.0);
        QVERIFY(snowMeasured.frames >= 2 && snowMeasured.frames <= 8);
        // Highlights close to the clip level: just enough headroom to bring
        // them to RawPeakTarget.
        BurstScene bright;
        bright.rawPeak = 0.9;
        BurstPlan brightPlan = planBurst(7900000, 100, 0.0, minT, maxT, 100, 19200, 16, false, false, bright);
        QVERIFY(std::abs(brightPlan.underexposureEv - std::log2(0.9 / RawPeakTarget)) < 0.05);
        // Clipped at the metered exposure: more headroom the more is clipped.
        BurstScene lamp = bright, brightWindow = bright;
        lamp.rawPeak = brightWindow.rawPeak = 1.0;
        lamp.rawClipped = 0.002;
        brightWindow.rawClipped = 0.2;
        BurstPlan lampPlan = planBurst(33333333, 400, 0.0, minT, maxT, 100, 19200, 16, false, false, lamp);
        BurstPlan brightWindowPlan = planBurst(33333333, 400, 0.0, minT, maxT, 100, 19200, 16, false, false,
                                               brightWindow);
        QVERIFY(lampPlan.underexposureEv > brightPlan.underexposureEv && lampPlan.underexposureEv < 1.0);
        QVERIFY(std::abs(brightWindowPlan.underexposureEv - 2.5) < 0.05);
        // The reading is taken a moment before the shot and scaled to the
        // exposure metered at the press. Unclipped readings scale; a clipped
        // one stays clipped, so the clipped share decides. A real street at
        // dusk: clipped reading, 2.5% of the pixels clipped, metered 0.89 of
        // the measured exposure. Scaled as it was, it read 0.89 and the
        // burst kept 0.35 EV of headroom; the sky came out blown.
        QVERIFY(std::abs(scaledRawLevel(0.5, 0.89) - 0.445) < 1e-9);
        QVERIFY(std::abs(scaledRawLevel(0.9, 1.2) - 1.08) < 1e-9);
        QCOMPARE(scaledRawLevel(1.0, 0.89), 1.0);
        QCOMPARE(scaledRawLevel(RawClipLevel, 0.75), 1.0);
        QVERIFY(std::abs(scaledRawLevel(1.0, 1.3) - 1.3) < 1e-9);
        BurstScene dusk;
        dusk.rawPeak = dusk.rawBright = scaledRawLevel(1.0, 0.89);
        dusk.rawClipped = 0.0251;
        BurstPlan duskPlan = planBurst(66666667, 3400, 0.021, minT, maxT, 100, 19200, 16, false, false, dusk);
        QVERIFY(std::abs(duskPlan.underexposureEv - 1.7) < 0.05);
        // YUV bursts have no RAW to measure; night mode keeps its plan when
        // the sensor has room (it already collects more than metered).
        BurstPlan yuvSnow = planBurst(7900000, 100, 0.15, minT, maxT, 100, 19200, 8, true, false, snow);
        QCOMPARE(yuvSnow.exposureNs, planBurst(7900000, 100, 0.15, minT, maxT, 100, 19200, 8, true).exposureNs);
        BurstScene darkRoom;
        darkRoom.rawPeak = 0.1;
        BurstPlan nightMeasured = planBurst(70000000, 17912, 0.0, minT, maxT, 100, 19200, 16, false, true, darkRoom);
        QCOMPARE(nightMeasured.exposureNs, night16.exposureNs);
        QCOMPARE(nightMeasured.iso, night16.iso);
        // Night mode in a lit room (a real pair of shots: the normal burst
        // had the brightest 1% at 0.38 of the range at the metered
        // exposure; night mode took 1.5 EV more and clipped 3% of the
        // frame): only as much more as keeps that 1% below the clip level.
        BurstScene litRoom;
        litRoom.gyroMotion = 0.022;
        litRoom.rawPeak = 0.42;
        litRoom.rawBright = 0.38;
        BurstPlan nightLit = planBurst(66666667, 4052, 0.0, minT, 660000000, 100, 19200, 16, false, true, litRoom);
        BurstScene litUnmeasured = litRoom;
        litUnmeasured.rawPeak = litUnmeasured.rawBright = -1;
        BurstPlan nightLitBlind = planBurst(66666667, 4052, 0.0, minT, 660000000, 100, 19200, 16, false, true,
                                            litUnmeasured);
        qInfo("night in a lit room: %.2f EV over metered (unmeasured %.2f), brightest 1%% at %.2f", -nightLit.underexposureEv,
              -nightLitBlind.underexposureEv, 0.38 * std::pow(2.0, -nightLit.underexposureEv));
        QVERIFY(std::abs(nightLitBlind.underexposureEv + 1.5) < 0.05);
        QVERIFY(std::abs(0.38 * std::pow(2.0, -nightLit.underexposureEv) - NightBrightTarget) < 0.03);
        QCOMPARE(nightLit.frames, 16);
        // Lamps in a dark street (clipped, but well under 1% of the frame)
        // change nothing; with 1% and more clipped at the metered exposure
        // night mode takes no more than metered.
        BurstScene street = litRoom;
        street.rawPeak = 1.0;
        street.rawClipped = 0.004;
        street.rawBright = 0.15;
        QVERIFY(std::abs(planBurst(66666667, 4052, 0.0, minT, 660000000, 100, 19200, 16, false, true, street)
                         .underexposureEv + 1.5) < 0.05);
        BurstScene shopWindow = street;
        shopWindow.rawBright = 1.0;
        shopWindow.rawClipped = 0.03;
        const BurstPlan nightWindow = planBurst(66666667, 4052, 0.0, minT, 660000000, 100, 19200, 16, false, true,
                                                shopWindow);
        // As much headroom as a normal photo of the same scene.
        QVERIFY(std::abs(nightWindow.underexposureEv - 1.7) < 0.05);
        QVERIFY(std::abs(planBurst(66666667, 4052, 0.0, minT, 660000000, 100, 19200, 16, false, false, shopWindow)
                         .underexposureEv - nightWindow.underexposureEv) < 0.05);
        // A clipped reading from a longer exposure (a real desk with a
        // lamp: metered at 0.54 of it, was ignored and exposed 0.3 EV over
        // metered) counts from the exposure it was taken at.
        BurstScene desk = litRoom;
        desk.rawPeak = desk.rawBright = -1;
        applyRawReading(&desk, 1.0, 1.0, 0.0308, 0.54, true);
        const BurstPlan nightDesk = planBurst(66666667, 1036, 0.021, minT, 660000000, 100, 19200, 16, false, true, desk);
        QVERIFY(std::abs(nightDesk.underexposureEv - (1.7 + std::log2(0.54))) < 0.05);
        // Not outside night mode, not unclipped, not from much further off;
        // never more than metered with a clipped reading.
        for (int k = 0; k < 4; ++k) {
            BurstScene ignored;
            applyRawReading(&ignored, 1.0, k == 1 ? 0.5 : 1.0, 0.03, k == 2 ? 0.3 : k == 3 ? 1.5 : 0.54, k != 0);
            QVERIFY(ignored.rawPeak < 0 && ignored.rawBright < 0);
        }
        BurstScene edge = litRoom;
        applyRawReading(&edge, 1.0, 1.0, 0.012, 0.36, true);
        QVERIFY(std::abs(planBurst(66666667, 1036, 0.0, minT, 660000000, 100, 19200, 16, false, true, edge)
                         .underexposureEv) < 0.05);
        // A cellar (a real shot: preview 70 ms at ISO 17912, the auto
        // exposure at its limit; the gyroscope read 0.0093 frame widths/s
        // at the press, the frames then moved a third as fast; 16 frames of
        // 1/15 s at the top ISO came out with the sensor's noise as strong
        // as the picture): the frames get as long as the wanted exposure
        // needs at the top ISO, within three times the blur budget, and
        // fewer of them, about 2 s of light.
        BurstScene cellar;
        cellar.motion = 0.0008;
        cellar.gyroMotion = 0.0093;
        BurstPlan nightCellar = planBurst(69993000, 17912, 0.0006, minT, 660000000, 100, 19200, 16, false, true, cellar);
        qInfo("night cellar: %d frames of %.0f ms at ISO %d, gain %.2f", nightCellar.frames, nightCellar.exposureNs / 1e6,
              nightCellar.iso, nightCellar.targetGain);
        QCOMPARE(nightCellar.iso, 19200);
        QVERIFY(nightCellar.exposureNs > 175000000 && nightCellar.exposureNs < 197000000);
        QCOMPARE(nightCellar.frames, 10);
        QVERIFY(!nightCellar.tripod);
        // Never longer than 1/3 s, nor fewer than 8 frames (a camera whose
        // preview meters 100 ms at the top ISO, a steadier hand); a shaky
        // hand (three times its budget is still under 1/15 s) and a moving
        // subject keep 16 frames of 1/15 s.
        BurstScene cellarSteady = cellar;
        cellarSteady.gyroMotion = 0.004;
        BurstPlan nightCellarSteady = planBurst(100000000, 19200, 0.0, minT, 660000000, 100, 19200, 16, false, true,
                                                cellarSteady);
        QVERIFY(nightCellarSteady.exposureNs <= 333333334 && nightCellarSteady.exposureNs > 270000000);
        QCOMPARE(nightCellarSteady.iso, 19200);
        QCOMPARE(nightCellarSteady.frames, 8);
        BurstScene cellarShaky = cellar;
        cellarShaky.gyroMotion = 0.03;
        BurstPlan nightCellarShaky = planBurst(69993000, 17912, 0.0, minT, 660000000, 100, 19200, 16, false, true,
                                               cellarShaky);
        QVERIFY(nightCellarShaky.exposureNs <= 66666667);
        QCOMPARE(nightCellarShaky.frames, 16);
        BurstScene cellarSubject = cellar;
        cellarSubject.subjectMotion = 0.2;
        QVERIFY(planBurst(69993000, 17912, 0.0, minT, 660000000, 100, 19200, 16, false, true, cellarSubject)
                .exposureNs <= 66666667);
        // Where the top ISO does reach the wanted exposure nothing changes:
        // 16 frames within the blur budget.
        BurstPlan nightDim = planBurst(66666667, 2000, 0.0, minT, 660000000, 100, 19200, 16, false, true, cellar);
        QVERIFY(nightDim.exposureNs <= 66666667 && nightDim.iso < 19200);
        QCOMPARE(nightDim.frames, 16);
        // A dim room with the phone moving (a real shot: preview 50 ms at
        // ISO 10468, 0.029 frame widths/s, which planned 12.7 ms at the top
        // ISO and came out 2.15x under): the frame is lengthened until the
        // top ISO covers the metered brightness, and 16 frames are taken.
        BurstScene moving2;
        moving2.motion = 0.0288;
        BurstPlan label = planBurst(49992000, 10468, 0.0, minT, 660000000, 100, 19200, 16, false, false, moving2);
        qInfo("dim and moving: %d frames of %.1f ms at ISO %d, gain %.2f", label.frames, label.exposureNs / 1e6,
              label.iso, label.targetGain);
        QCOMPARE(label.iso, 19200);
        QVERIFY(label.exposureNs > 18000000 && label.exposureNs < 21000000);
        QVERIFY(std::abs(label.targetGain - std::sqrt(2.0)) < 0.05);
        QCOMPARE(label.frames, 16);
        // Never past the handheld limit for it, and 8 frames where the
        // camera takes no more.
        BurstPlan darker = planBurst(100000000, 19200, 0.0, minT, 660000000, 100, 19200, 8, false, false, moving2);
        QVERIFY(darker.exposureNs <= 66666667 && darker.exposureNs > 60000000);
        QCOMPARE(darker.frames, 8);
        // ISO 6400 to 12800: 12 frames; YUV stays at 8.
        BurstScene steadyRoom;
        steadyRoom.motion = 0.004;
        BurstPlan evening12 = planBurst(49992000, 19200, 0.0, minT, maxT, 100, 19200, 16, false, false, steadyRoom);
        QVERIFY(evening12.iso >= 6400 && evening12.iso < 12800);
        QCOMPARE(evening12.frames, 12);
        QCOMPARE(planBurst(49992000, 19200, 0.0, minT, maxT, 100, 19200, 8, true, false, steadyRoom).frames, 8);
        QCOMPARE(planBurst(0, 100, 0, minT, maxT, 50, 6400, 8).frames, 0);
    }

    void clippedHighlightsStayFinite()
    {
        // Partly and fully clipped areas side by side (a bright cloud with a
        // blown core): every output pixel must be finite and the core white,
        // not black or tinted.
        const int w = 512, h = 384;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const float dx = (x - w / 2) / 160.0f, dy = (y - h / 2) / 110.0f;
                const float cloud = std::max(0.0f, 1.0f - (dx * dx + dy * dy)) * 3.0f;
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                p[0] = 0.45f + 0.9f * cloud; p[1] = 0.55f + 0.9f * cloud; p[2] = 0.75f + 0.9f * cloud;
            }
        }
        const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, 1.0, 1e-4, 1e-6, 5), 1.0);
        FinishOptions options = finishOptions(3);
        const RgbImage image = finish(frame, options, nullptr);
        dump(image, "clipped_cloud");
        double core[3] = {0, 0, 0};
        int n = 0;
        for (int y = h / 2 - 10; y < h / 2 + 10; ++y)
            for (int x = w / 2 - 10; x < w / 2 + 10; ++x, ++n)
                for (int c = 0; c < 3; ++c) core[c] += image.rgb[(std::size_t(y) * w + x) * 3 + c];
        for (double &v : core) v /= n;
        qInfo("blown core %.0f %.0f %.0f", core[0], core[1], core[2]);
        QVERIFY2(core[1] > 200, "blown core rendered dark");
        QVERIFY2(std::abs(core[0] - core[1]) < 20 && std::abs(core[2] - core[1]) < 20, "blown core tinted");
    }

    void largeClippedAreaNotBlack()
    {
        // A window onto a bright sky, clipped in every channel over a large
        // area, in a dim room (device capture 2026-10-31 rendered it black:
        // zero chroma noise in that brightness bin gave NaN weights).
        const int w = 512, h = 384;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const bool window = x > 64 && x < 320 && y > 32 && y < 224;
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                p[0] = window ? 6.0f : 0.06f; p[1] = window ? 6.0f : 0.07f; p[2] = window ? 6.0f : 0.08f;
            }
        const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, 1.0, 1e-4, 1e-6, 9), 1.0);
        FinishOptions options = finishOptions(3);
        options.targetGain = 3.26;
        options.relativeNoise = 0.02;
        const RgbImage image = finish(frame, options, nullptr);
        double mean = 0;
        int n = 0;
        for (int y = 80; y < 180; ++y)
            for (int x = 120; x < 260; ++x, ++n)
                for (int c = 0; c < 3; ++c) mean += image.rgb[(std::size_t(y) * w + x) * 3 + c];
        mean /= 3.0 * n;
        qInfo("clipped window level %.0f", mean);
        QVERIFY2(mean > 200, "fully clipped window rendered dark");
    }

    void windowInDimRoom()
    {
        // A blown window in a dim room (device captures 2026-10-31): the
        // underexposed burst must come out as bright as a single frame at
        // the metered exposure, and the wall next to the window must not
        // darken (exposure fusion halo).
        const int w = 768, h = 576;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        auto inWindow = [](int x, int y) { return x > 96 && x < 288 && y > 64 && y < 208; };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                const float wall = 0.05f + 0.01f * std::sin(x * 0.05f);
                for (int c = 0; c < 3; ++c) p[c] = inWindow(x, y) ? 8.0f : wall;
            }
        auto render = [&](double exposure, double targetGain) {
            const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, exposure, 1e-5, 1e-7, 11), 1.0);
            FinishOptions options = finishOptions(3);
            options.targetGain = targetGain;
            options.relativeNoise = 0.02;
            FinishStats stats;
            const RgbImage image = finish(frame, options, &stats);
            qInfo("exposure %.2f: short %.2f long %.2f", exposure, stats.shortGain, stats.longGain);
            return image;
        };
        auto mean = [&](const RgbImage &image, int x0, int y0, int x1, int y1) {
            double sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x)
                    for (int c = 0; c < 3; ++c) sum += image.rgb[(std::size_t(y) * w + x) * 3 + c];
            return sum / (3.0 * (x1 - x0) * (y1 - y0));
        };
        const RgbImage single = render(1.0, 1.0);
        const RgbImage burst = render(1.0 / 3.25, 3.25);
        const double singleFar = mean(single, 500, 350, 740, 550), burstFar = mean(burst, 500, 350, 740, 550);
        const double burstNear = mean(burst, 300, 64, 340, 208);
        qInfo("far wall: single %.1f, burst %.1f; burst wall next to the window %.1f", singleFar, burstFar, burstNear);
        QVERIFY2(burstFar > 0.85 * singleFar, "burst darker than a single frame");
        QVERIFY2(burstNear > 0.8 * burstFar, "dark halo next to the window");
    }

    void noLightHaloAroundDarkObject()
    {
        // A dark tree against a bright overcast sky (device capture
        // 2026-11-10, fog, exposures 3x apart): the sky next to it must be
        // as bright as the sky far away, not lightened by the fusion.
        const int w = 1024, h = 576;
        const double shortGain = 5.66, longGain = 3 * shortGain;
        const float sky = float(srgbDecode(0.65) / shortGain), tree = float(srgbDecode(0.2) / shortGain);
        std::vector<float> luma(std::size_t(w) * h);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                luma[std::size_t(y) * w + x] = x >= 448 && x < 576 && y >= 160 ? tree : sky;
        const std::vector<float> fused = fuseExposures(luma, w, h, shortGain, longGain);
        auto mean = [&](int x0, int x1, int y0, int y1) {
            double sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) sum += fused[std::size_t(y) * w + x];
            return sum / ((x1 - x0) * (y1 - y0));
        };
        const double far = mean(16, 112, 300, 400);
        const double beside = mean(400, 440, 300, 400); // 8-48 px left of the tree
        const double above = mean(480, 544, 100, 150);  // 10-60 px above it
        const double treeLevel = mean(480, 544, 300, 400);
        qInfo("sky far %.3f, beside the tree %.3f, above it %.3f; tree %.3f", far, beside, above, treeLevel);
        QVERIFY2(std::abs(far - 0.65) < 0.02, "flat sky changed");
        QVERIFY2(beside - far < 0.02, "light halo beside a dark object");
        QVERIFY2(above - far < 0.02, "light halo above a dark object");
        QVERIFY2(treeLevel > 0.3, "dark object no longer lifted");
    }

    void tileNoiseFollowsRejection()
    {
        // A static noisy scene with a small light that is on only in some
        // frames: the tiles around it average fewer frames, the rest about
        // as many as robust merging of pure noise does.
        const int w = 256, h = 192, count = 8;
        const double s = 1e-3, o = 4e-5;
        std::mt19937 random(5);
        std::normal_distribution<double> normal(0.0, 1.0);
        std::vector<Planes> frames(count);
        for (int z = 0; z < count; ++z) {
            Planes &f = frames[z];
            f.width = w;
            f.height = h;
            f.clip = 1.0f;
            for (int p = 0; p < 4; ++p) {
                f.phase[p].resize(std::size_t(w) * h);
                for (int y = 0; y < h; ++y)
                    for (int x = 0; x < w; ++x) {
                        const bool lit = z % 2 == 0 && y >= 92 && y < 100 && x >= 124 && x < 132;
                        const double signal = lit ? 0.6 : 0.02 + 0.01 * std::sin(x * 0.2) * std::cos(y * 0.15);
                        f.phase[p][std::size_t(y) * w + x] = float(signal + std::sqrt(s * signal + o) * normal(random));
                    }
            }
        }
        std::vector<const Planes *> pointers;
        for (const Planes &f : frames) pointers.push_back(&f);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        MergeOptions options;
        options.spatialStrength = 0;
        MergeStats stats;
        merge(pointers, std::vector<Alignment>(count - 1), noise, options, &stats);
        QCOMPARE(stats.tilesX, mergeTileCount(w));
        QCOMPARE(stats.tilesY, mergeTileCount(h));
        QCOMPARE(int(stats.tileFrames.size()), stats.tilesX * stats.tilesY);
        std::vector<float> sorted = stats.tileFrames;
        std::sort(sorted.begin(), sorted.end());
        const float median = sorted[sorted.size() / 2];
        // Tile (16, 12) is centred on the light (plane 128, 96).
        const float atLight = stats.tileFrames[std::size_t(12) * stats.tilesX + 16];
        qInfo("tile frames: median %.2f of %d, at the light %.2f", median, count, atLight);
        QVERIFY(median > 0.6 * count && median <= count);
        // Not 1: at frequencies where the square's difference has zeros the
        // frames still merge.
        QVERIFY(atLight < 0.75 * median);
        const std::vector<float> relative = relativeTileNoise(stats);
        QVERIFY(*std::min_element(relative.begin(), relative.end()) >= 1.0f);
        QVERIFY(relative[std::size_t(12) * stats.tilesX + 16] > 1.3f);
        QVERIFY(relative[std::size_t(3) * stats.tilesX + 3] < 1.3f);

        // Per pixel: the windows sum to 1, so a flat map stays flat and one
        // raised tile raises its centre most.
        const std::vector<float> flat = tileMapToPixels(std::vector<float>(relative.size(), 1.5f), w, h);
        for (float v : flat) QVERIFY(std::abs(v - 1.5f) < 1e-5f);
        std::vector<float> one(relative.size(), 1.0f);
        one[std::size_t(12) * stats.tilesX + 16] = 3.0f;
        const std::vector<float> pixels = tileMapToPixels(one, w, h);
        QVERIFY(pixels[std::size_t(96) * w + 128] > 2.9f); // its centre: origin (120, 88) + 8
        QCOMPARE(pixels[std::size_t(88) * w + 100], 1.0f);
        QCOMPARE(pixels[std::size_t(60) * w + 120], 1.0f);
    }

    void shadowCleanupReachesSmallLights()
    {
        // A dark noisy wall with a small bright light: the cleanup must clean
        // the wall right next to it about as well as far from it (a light
        // dominates its tiles' spectra), and leave the light as it was.
        const int w = 256, h = 192;
        const double s = 2e-3, o = 1e-4, dark = 0.01;
        Planes planes;
        planes.width = w;
        planes.height = h;
        planes.clip = 1.0f;
        std::mt19937 random(12);
        std::normal_distribution<double> normal(0.0, 1.0);
        auto lit = [](int x, int y) { return x >= 124 && x < 132 && y >= 92 && y < 100; };
        for (int p = 0; p < 4; ++p) {
            planes.phase[p].resize(std::size_t(w) * h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const double signal = lit(x, y) ? 0.8 : dark;
                    planes.phase[p][std::size_t(y) * w + x] = float(signal + std::sqrt(s * signal + o) * normal(random));
                }
        }
        const Planes before = planes;
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        shadowCleanup(&planes, noise, 0.5, 0.05, 0.2);
        // Grain in a ring 3-11 pixels from the light, and far from it.
        auto spread = [&](const Planes &p, bool nearLight) {
            double sum = 0, sum2 = 0;
            int n = 0;
            for (int y = 16; y < h - 16; ++y)
                for (int x = 16; x < w - 16; ++x) {
                    const int dx = std::max({124 - x, x - 131, 0}), dy = std::max({92 - y, y - 99, 0});
                    const int d = std::max(dx, dy);
                    if (nearLight ? (d < 3 || d > 11) : d < 40) continue;
                    const double v = p.phase[0][std::size_t(y) * w + x];
                    sum += v;
                    sum2 += v * v;
                    ++n;
                }
            return std::sqrt(std::max(0.0, sum2 / n - (sum / n) * (sum / n)));
        };
        const double nearBefore = spread(before, true), nearAfter = spread(planes, true);
        const double farBefore = spread(before, false), farAfter = spread(planes, false);
        qInfo("cleanup next to a small light: grain %.5f -> %.5f, far %.5f -> %.5f", nearBefore, nearAfter,
              farBefore, farAfter);
        QVERIFY(farAfter < 0.75 * farBefore);
        QVERIFY2(nearAfter < 1.15 * farAfter, "the wall next to the light keeps its grain");
        for (int p = 0; p < 4; ++p)
            for (int y = 92; y < 100; ++y)
                for (int x = 124; x < 132; ++x) {
                    const std::size_t i = std::size_t(y) * w + x;
                    QCOMPARE(planes.phase[p][i], before.phase[p][i]);
                }
    }

    void spatialDenoiseSingleFrame()
    {
        const Scene scene = detailScene(512, 384);
        const double s = 2e-3, o = 1e-4;
        const Planes clean = toPlanes(mosaicFrame(scene, 0, 0, 0, 0.5, 0, 0, 5), 1.0);
        const Planes noisy = toPlanes(mosaicFrame(scene, 0, 0, 0, 0.5, s, o, 6), 1.0);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes denoised = merge({&noisy}, {}, noise, MergeOptions(), nullptr);
        const double before = rmsError(noisy, clean, 16), after = rmsError(denoised, clean, 16);
        // The two-step setting used for high-ISO single frames.
        MergeOptions strong;
        strong.spatialStrength = 2.5;
        strong.spatialFloor = 0.5;
        strong.spatialPilot = 2.5;
        const double pilot = rmsError(merge({&noisy}, {}, noise, strong, nullptr), clean, 16);
        qInfo("single-frame spatial denoise rms %.5f -> %.5f (two-step %.5f)", before, after, pilot);
        QVERIFY(after < before * 0.8);
        QVERIFY2(pilot < after * 0.9, "two-step Wiener should beat the light single pass");
    }

    // A still scene for the alignment tests: flat grey with a band of
    // irregular texture across the middle, plus noise.
    static Planes stillScene(int w, int h, double level, double sigma, unsigned seed, int shiftX = 0)
    {
        // The same texture in every frame, two pixels coarse.
        const int margin = 32, tw = w / 2 + margin, th = h / 2;
        std::vector<float> texture(std::size_t(tw) * th);
        std::mt19937 fixed(99);
        std::uniform_real_distribution<double> uniform(-1.0, 1.0);
        for (float &v : texture) v = float(uniform(fixed));
        Planes planes;
        planes.width = w;
        planes.height = h;
        std::mt19937 random(seed);
        std::normal_distribution<double> normal(0.0, sigma);
        for (int p = 0; p < 4; ++p) {
            planes.phase[p].resize(std::size_t(w) * h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const bool textured = y >= h / 2 - 24 && y < h / 2 + 24;
                    const int sx = (x - shiftX + 2 * margin) / 2;
                    const double detail = textured ? 0.5 * level * texture[std::size_t(y / 2) * tw + sx] : 0.0;
                    planes.phase[p][std::size_t(y) * w + x] = float(level + detail + normal(random));
                }
        }
        return planes;
    }

    void steadyAlignmentIgnoresNoise()
    {
        // Two frames of a still scene: align() scatters the flat tiles'
        // offsets after the noise; steadyAlignment() puts them back on the
        // motion of the textured band (none), keeps that band, and reports
        // a frame that did not move.
        const int w = 384, h = 256;
        const double level = 0.2, sigma = 0.02;
        const Planes a = stillScene(w, h, level, sigma, 1), b = stillScene(w, h, level, sigma, 2);
        Alignment alignment = align(grayImage(a), grayImage(b), w, h);
        auto scatter = [&](const Alignment &al, bool band) {
            double sum = 0;
            int n = 0;
            for (int ty = 2; ty < al.tilesY - 2; ++ty) {
                const int y = ty * MergeTileStride;
                const bool inBand = y >= h / 2 - 8 && y < h / 2 + 8;
                if (inBand != band) continue;
                for (int tx = 2; tx < al.tilesX - 2; ++tx, ++n)
                    sum += std::abs(al.at(tx, ty).dx) + std::abs(al.at(tx, ty).dy);
            }
            return sum / std::max(1, n);
        };
        const double flatBefore = scatter(alignment, false);
        NoiseModel noise;
        noise.offset.fill(sigma * sigma);
        // grayImage: the mean of four planes, half the green image's noise
        // variance; the test's tiles are far from the margin either way.
        const std::vector<float> variance = greenTileVariance(tileLevels(grayImage(a), w, h), noise, 0);
        AlignmentSupport support;
        steadyAlignment(&alignment, variance, &support);
        qInfo("steady alignment: flat tiles' mean |offset| %.2f -> %.2f, band %.2f, %d structured, %d fitted, %d replaced, shift %.3f",
              flatBefore, scatter(alignment, false), scatter(alignment, true), support.structured, support.fitted,
              support.replaced, support.shift);
        QVERIFY(flatBefore > 0.5);
        QCOMPARE(scatter(alignment, false), 0.0);
        QCOMPARE(scatter(alignment, true), 0.0);
        QVERIFY(support.structured >= 100);
        QVERIFY(support.shift >= 0 && support.shift < 0.1);
        QVERIFY(alignment.hasModel);
        const std::vector<float> strength = steadyStrength({support});
        QCOMPARE(strength[0], SteadyBoost);
        // A frame shifted by three pixels: found, and not steady.
        const Planes c = stillScene(w, h, level, sigma, 3, 3);
        Alignment shifted = align(grayImage(a), grayImage(c), w, h);
        AlignmentSupport shiftedSupport;
        steadyAlignment(&shifted, variance, &shiftedSupport);
        qInfo("shifted frame: shift %.3f, flat tile offset %d", shiftedSupport.shift, shifted.at(10, 4).dx);
        QVERIFY(std::abs(shiftedSupport.shift - 3.0) < 0.2);
        QCOMPARE(shifted.at(10, 4).dx, 3);
        QCOMPARE(steadyStrength({shiftedSupport})[0], 1.0f);
        // Nothing to go by: left alone.
        Alignment blank = align(grayImage(a), grayImage(b), w, h);
        const Alignment before = blank;
        const std::vector<float> loud(variance.size(), 100.0f);
        AlignmentSupport none;
        steadyAlignment(&blank, loud, &none);
        QCOMPARE(none.structured, 0);
        QVERIFY(none.shift < 0);
        for (std::size_t i = 0; i < blank.offsets.size(); ++i) QCOMPARE(blank.offsets[i].dx, before.offsets[i].dx);
    }

    void steadyFramesAverageFurther()
    {
        // Eight frames of a still scene: the plain merge is worth about
        // five, with the steady strength nearly all eight. A patch that
        // changes in the alternates (something moved) stays the reference's
        // either way.
        const int w = 256, h = 192, count = 8;
        const double level = 0.2, sigma = 0.02;
        std::vector<Planes> frames;
        for (int i = 0; i < count; ++i) {
            frames.push_back(stillScene(w, h, level, sigma, 10 + i));
            if (i > 0)
                for (int p = 0; p < 4; ++p)
                    for (int y = 16; y < 48; ++y)
                        for (int x = 16; x < 48; ++x) frames[i].phase[p][std::size_t(y) * w + x] += float(8 * sigma);
        }
        std::vector<const Planes *> pointers;
        for (const Planes &f : frames) pointers.push_back(&f);
        const std::vector<Alignment> alignments(count - 1, Alignment());
        NoiseModel noise;
        noise.offset.fill(sigma * sigma);
        MergeOptions options;
        options.spatialStrength = 0;
        MergeStats plainStats, steadyStats;
        const Planes plain = merge(pointers, alignments, noise, options, &plainStats);
        const std::vector<float> strength(count - 1, SteadyBoost);
        options.steadyStrength = &strength;
        const Planes steady = merge(pointers, alignments, noise, options, &steadyStats);
        auto variance = [&](const Planes &p, int x0, int y0, int x1, int y1, double *mean) {
            double sum = 0, sum2 = 0;
            int n = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x, ++n) {
                    const double v = p.phase[0][std::size_t(y) * w + x];
                    sum += v;
                    sum2 += v * v;
                }
            *mean = sum / n;
            return sum2 / n - (sum / n) * (sum / n);
        };
        double mean = 0;
        const double plainFrames = sigma * sigma / variance(plain, 96, 8, 240, 64, &mean);
        const double steadyFrames = sigma * sigma / variance(steady, 96, 8, 240, 64, &mean);
        double patchPlain = 0, patchSteady = 0;
        variance(plain, 24, 24, 40, 40, &patchPlain);
        variance(steady, 24, 24, 40, 40, &patchSteady);
        qInfo("steady merge: flat area worth %.2f -> %.2f frames of %d; changed patch at %.3f / %.3f of the change",
              plainFrames, steadyFrames, count, (patchPlain - level) / (8 * sigma), (patchSteady - level) / (8 * sigma));
        QVERIFY(plainFrames > 4.0 && plainFrames < 6.0);
        QVERIFY(steadyFrames > 7.0);
        // The reference's patch has not changed: the alternates' may not show.
        QVERIFY(std::abs(patchPlain - level) < 0.1 * 8 * sigma);
        QVERIFY(std::abs(patchSteady - level) < 0.1 * 8 * sigma);
        QVERIFY(steadyStats.rejection < 0.5 * plainStats.rejection);
    }

    void fineGrainIsNeutralAndFine()
    {
        // A flat grey "denoised" picture; what the denoiser removed has a
        // part all four planes share (brightness grain), a part each plane
        // has alone (colour speckle) and a coarse blotch. Only the fine
        // shared part comes back, in the proportions of the white balance.
        const int w = 192, h = 128;
        const std::array<double, 4> gains{{2.0, 1.0, 1.0, 1.6}};
        std::mt19937 random(5);
        std::normal_distribution<double> normal(0.0, 1.0);
        Planes denoised, before;
        denoised.width = before.width = w;
        denoised.height = before.height = h;
        std::vector<float> shared(std::size_t(w) * h);
        for (float &v : shared) v = float(0.01 * normal(random));
        for (int p = 0; p < 4; ++p) {
            denoised.phase[p].assign(std::size_t(w) * h, float(0.2 / gains[p]));
            before.phase[p] = denoised.phase[p];
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const std::size_t i = std::size_t(y) * w + x;
                    const double blotch = 0.02 * std::sin(x * 0.05) * std::sin(y * 0.05);
                    before.phase[p][i] += float((shared[i] + 0.01 * normal(random) + blotch) / gains[p]);
                }
        }
        Planes out = denoised;
        restoreFineGrain(&out, before, gains, 0.0);
        for (int p = 0; p < 4; ++p) QCOMPARE(out.phase[p], denoised.phase[p]);
        restoreFineGrain(&out, before, gains, 0.2);
        double sum2 = 0, cross = 0, blotchCross = 0, colour = 0;
        int n = 0;
        for (int y = 8; y < h - 8; ++y)
            for (int x = 8; x < w - 8; ++x) {
                const std::size_t i = std::size_t(y) * w + x;
                const double g = (out.phase[1][i] - denoised.phase[1][i]) * gains[1];
                sum2 += g * g;
                cross += g * shared[i];
                blotchCross += g * std::sin(x * 0.05) * std::sin(y * 0.05);
                // The same grain in every plane once white balanced.
                for (int p = 0; p < 4; ++p)
                    colour = std::max(colour, std::abs((out.phase[p][i] - denoised.phase[p][i]) * gains[p] - g));
                ++n;
            }
        const double back = cross / n / 1e-4, coarse = blotchCross / n / 0.25 / 0.02;
        qInfo("fine grain: std %.5f, %.3f of the shared grain, %.4f of the blotch, colour %.2g",
              std::sqrt(sum2 / n), back, coarse, colour);
        QVERIFY(colour < 1e-6);
        // 0.2 of the shared grain less its coarse part (a Gaussian of one
        // pixel has 0.16 of its weight on the pixel itself).
        QVERIFY(back > 0.16 && back < 0.18);
        QVERIFY(std::abs(coarse) < 0.002);
        // The planes' own speckle averages down to a quarter in power.
        QVERIFY(std::sqrt(sum2 / n) < 0.2 * 0.01 * 1.15);
        // Faded out in the dark: nothing below fullBelow.
        Planes dark = denoised;
        restoreFineGrain(&dark, before, gains, 0.2, 1.0, 2.0);
        for (int p = 0; p < 4; ++p) QCOMPARE(dark.phase[p], denoised.phase[p]);
    }

    void shadowCleanupOnlyInShadows()
    {
        // Left half a dark wall, right half a bright one, both with grain;
        // the cleanup removes most of it on the left and leaves the right
        // half exactly as it was.
        const int w = 256, h = 128;
        const double s = 2e-3, o = 1e-4, dark = 0.01, bright = 0.4;
        Planes planes;
        planes.width = w;
        planes.height = h;
        planes.clip = 1.0f;
        std::mt19937 random(11);
        std::normal_distribution<double> normal(0.0, 1.0);
        for (int p = 0; p < 4; ++p) {
            planes.phase[p].resize(std::size_t(w) * h);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const double signal = x < w / 2 ? dark : bright;
                    planes.phase[p][std::size_t(y) * w + x] = float(signal + std::sqrt(s * signal + o) * normal(random));
                }
        }
        const Planes before = planes;
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        shadowCleanup(&planes, noise, 0.5, 0.05, 0.2);
        auto spread = [&](const Planes &p, int x0, int x1) {
            double sum = 0, sum2 = 0;
            int n = 0;
            for (int y = 16; y < h - 16; ++y)
                for (int x = x0; x < x1; ++x) {
                    const double v = p.phase[0][std::size_t(y) * w + x];
                    sum += v;
                    sum2 += v * v;
                    ++n;
                }
            return std::sqrt(std::max(0.0, sum2 / n - (sum / n) * (sum / n)));
        };
        const double darkBefore = spread(before, 16, w / 2 - 16), darkAfter = spread(planes, 16, w / 2 - 16);
        qInfo("shadow cleanup: dark grain %.5f -> %.5f", darkBefore, darkAfter);
        // A light pass: on grain exactly as strong as the noise model it
        // takes about 40% off (after the learned denoiser, whose output has
        // far less grain than the model, about two thirds).
        QVERIFY(darkAfter < 0.75 * darkBefore);
        for (int p = 0; p < 4; ++p)
            for (int y = 0; y < h; ++y)
                for (int x = w / 2 + 16; x < w; ++x) {
                    const std::size_t i = std::size_t(y) * w + x;
                    QCOMPARE(planes.phase[p][i], before.phase[p][i]);
                }
    }

    void finishKeepsHighlightsAndLiftsShadows()
    {
        const int w = 768, h = 512;
        const Scene scene = hdrScene(w, h);
        // Metered exposure puts the foreground mid tones at ~0.2; the sky (4x)
        // clips. The burst is captured 2 EV under so the sky survives.
        const double metered = 1.0, under = 0.25, s = 5e-4, o = 2e-5;
        const BayerFrame normal = mosaicFrame(scene, 0, 0, 0, metered, s, o, 11);
        const BayerFrame burst = mosaicFrame(scene, 0, 0, 0, metered * under, s, o, 12);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));

        FinishOptions options = finishOptions(0);
        options.targetGain = 1.0 / under;
        FinishStats stats;
        const Planes burstPlanes = toPlanes(burst, 1.0);
        const RgbImage hdr = finish(merge({&burstPlanes}, {}, noise, MergeOptions(), nullptr), options, &stats);
        dump(hdr, "hdr_scene_tonemapped");
        qInfo("hdr: short gain %.2f long gain %.2f highlight %.3f key %.4f",
              stats.shortGain, stats.longGain, stats.highlightLevel, stats.keyLevel);

        FinishOptions flat = finishOptions(0);
        flat.localToneMapping = 0;
        const RgbImage clipped = finish(toPlanes(normal, 1.0), flat, nullptr);
        dump(clipped, "hdr_scene_metered_single");

        auto meanRegion = [](const RgbImage &image, int x0, int y0, int x1, int y1, int c) {
            double sum = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) sum += image.rgb[(std::size_t(y) * image.width + x) * 3 + c];
            return sum / ((x1 - x0) * (y1 - y0));
        };
        auto stddevRegion = [](const RgbImage &image, int x0, int y0, int x1, int y1) {
            double sum = 0, sum2 = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x) {
                    const double v = image.rgb[(std::size_t(y) * image.width + x) * 3 + 1];
                    sum += v; sum2 += v * v;
                }
            const double n = (x1 - x0) * (y1 - y0);
            return std::sqrt(std::max(0.0, sum2 / n - (sum / n) * (sum / n)));
        };
        // Sky: the metered single frame is a flat white wall; the tone-mapped
        // burst keeps cloud structure below white.
        QVERIFY(meanRegion(clipped, 0, 0, w, h / 3, 1) > 240);
        QVERIFY(meanRegion(hdr, 0, 0, w, h / 3, 1) < 245);
        QVERIFY2(stddevRegion(hdr, 0, 0, w, h / 3) > 4 * stddevRegion(clipped, 0, 0, w, h / 3) + 4,
                 qPrintable(QStringLiteral("%1 vs %2").arg(stddevRegion(hdr, 0, 0, w, h / 3)).arg(stddevRegion(clipped, 0, 0, w, h / 3))));
        // Deep shadow at the left of the foreground is visible, not black.
        QVERIFY(meanRegion(hdr, 0, h * 6 / 10, w / 10, h * 7 / 10, 1) > 30);
        // Clipped sky renders neutral, not magenta.
        const double r = meanRegion(clipped, 0, 0, w, h / 3, 0), g = meanRegion(clipped, 0, 0, w, h / 3, 1),
                b = meanRegion(clipped, 0, 0, w, h / 3, 2);
        QVERIFY2(std::abs(r - g) < 8 && std::abs(b - g) < 8, qPrintable(QStringLiteral("%1 %2 %3").arg(r).arg(g).arg(b)));
    }

    void nightLiftFollowsLight()
    {
        // The cap itself: full 8x with enough light, about 4x at a
        // signal-to-noise of 1, never below 1.25x; unknown noise keeps 8x.
        QCOMPARE(nightLiftCap(-1), 8.0);
        QCOMPARE(nightLiftCap(8), 8.0);
        QCOMPARE(nightLiftCap(4), 8.0);
        QCOMPARE(nightLiftCap(1), 4.0);
        QCOMPARE(nightLiftCap(0.25), 2.0);
        QCOMPARE(nightLiftCap(0), 1.25);

        // A room with the lights off (key about 0.002, as in a real 16-frame
        // ISO 19200 night burst), once with clean merged frames and once
        // with that burst's measured noise (per frame 3.8e-3 * signal +
        // 3.7e-5, about 13 frames' worth merged): the noisy one is lifted
        // less, the clean one keeps night mode's full lift.
        const Scene scene = detailScene(384, 256);
        const Planes planes = toPlanes(mosaicFrame(scene, 0, 0, 0, 0.005, 0, 0, 3), 1.0);
        FinishOptions options = finishOptions(0);
        options.night = true;
        FinishStats clean, noisy;
        QVERIFY(noiseFromProfile({1e-6, 1e-9}, &options.mergedNoise));
        finish(planes, options, &clean);
        QVERIFY(noiseFromProfile({3.8e-3 / 13, 3.7e-5 / 13}, &options.mergedNoise));
        finish(planes, options, &noisy);
        qInfo("night lift: key %.4f, clean snr %.1f cap %.2f long gain %.2f, noisy snr %.2f cap %.2f long gain %.2f",
              clean.keyLevel, clean.keySnr, clean.nightLiftCap, clean.longGain, noisy.keySnr, noisy.nightLiftCap,
              noisy.longGain);
        QCOMPARE(clean.nightLiftCap, 8.0);
        QVERIFY(noisy.keySnr > 0 && noisy.keySnr < 4);
        QVERIFY(noisy.nightLiftCap < 8.0);
        QVERIFY(noisy.longGain < 0.8 * clean.longGain);
    }

    void raisrBeatsBilinear()
    {
        // Filters trained on one synthetic scene restore another (different
        // seed and size) better than bilinear upscaling.
        auto tone = [](const Scene &scene) {
            Raisr::Image image;
            image.width = scene.width;
            image.height = scene.height;
            image.data.resize(std::size_t(scene.width) * scene.height);
            for (int y = 0; y < scene.height; ++y)
                for (int x = 0; x < scene.width; ++x)
                    image.data[std::size_t(y) * scene.width + x] = std::sqrt(std::max(0.0f, scene.at(x, y, 1)));
            return image;
        };
        Raisr::Trainer trainer(2.0);
        const Raisr::Image train = tone(blurred(detailScene(1024, 768), 1.0));
        trainer.calibrate({train});
        trainer.add(train, 1);
        const Raisr::Filters filters = trainer.solve();
        QVERIFY(filters.valid());
        QTemporaryDir dir;
        std::string error;
        const std::string path = QFile::encodeName(dir.filePath("raisr.bin")).toStdString();
        QVERIFY(Raisr::save(path, filters, &error));
        Raisr::Filters loaded;
        QVERIFY2(Raisr::load(path, &loaded, &error), error.c_str());
        QCOMPARE(loaded.weights, filters.weights);

        const Raisr::Image truth = tone(blurred(detailScene(800, 600), 1.0));
        const Raisr::Image low = Raisr::resize(truth, 400, 300);
        auto rms = [&](const Raisr::Image &image) {
            double sum = 0; long n = 0;
            for (int y = 8; y < truth.height - 8; ++y)
                for (int x = 8; x < truth.width - 8; ++x) {
                    const double d = image.data[std::size_t(y) * truth.width + x] - truth.data[std::size_t(y) * truth.width + x];
                    sum += d * d; ++n;
                }
            return std::sqrt(sum / n);
        };
        const double bilinear = rms(Raisr::resize(low, 800, 600));
        const double learned = rms(Raisr::upscale(low, 800, 600, loaded));
        qInfo("2x upscale error: bilinear %.5f, RAISR %.5f", bilinear, learned);
        QVERIFY(learned < 0.9 * bilinear);
    }

    void superResolutionZoom()
    {
        // 2x zoom: the centre half of the frame on a grid twice as fine.
        // Burst samples land between the sensor pixels, so the result is
        // closer to the scene than an upscaled crop.
        const int factor = 4;
        const Scene fine = blurred(detailScene(2048, 1536), 1.5);
        const double exposure = 0.3, s = 6.5e-5, o = 3e-7;
        const double shifts[][2] = {{0, 0}, {0.5, 0.25}, {1.25, -0.5}, {-0.75, 0.75}, {0.25, -1.25}, {1.5, 1.0},
                                    {-0.5, -0.75}, {0.75, 1.5}};
        const int count = 8;
        std::vector<BayerFrame> frames;
        for (int i = 0; i < count; ++i)
            frames.push_back(mosaicFromFine(fine, factor, shifts[i][0], shifts[i][1], exposure, s, o, 700 + i));
        const int width = frames[0].width, height = frames[0].height;
        ZoomRegion zoom;
        zoom.width = width / 2;
        zoom.height = height / 2;
        zoom.x = width / 4 & ~1;
        zoom.y = height / 4 & ~1;
        zoom.scale = 2.0;
        const int outWidth = zoom.outputWidth(), outHeight = zoom.outputHeight();
        // Truth: scene green over each output pixel (half a sensor pixel).
        std::vector<float> truth(std::size_t(outWidth) * outHeight);
        const int step = factor / 2;
        for (int y = 0; y < outHeight; ++y)
            for (int x = 0; x < outWidth; ++x) {
                double sum = 0;
                for (int j = 0; j < step; ++j)
                    for (int i = 0; i < step; ++i)
                        sum += fine.at(factor * zoom.x + step * x + i, factor * zoom.y + step * y + j, 1);
                truth[std::size_t(y) * outWidth + x] = float(sum / (step * step) * exposure);
            }
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(count, 1.0);
        const std::vector<float> reference = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i) alignments.push_back(align(reference, greenImage(frames[i], 1.0), width / 2, height / 2));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        std::vector<float> mosaic(std::size_t(width) * height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                mosaic[std::size_t(y) * width + x] = merged.phase[(y & 1) * 2 + (x & 1)][std::size_t(y / 2) * merged.width + x / 2];
        const std::vector<float> rgb = demosaic(mosaic, width, height, 0);
        Raisr::Image crop;
        crop.width = zoom.width;
        crop.height = zoom.height;
        for (int y = 0; y < zoom.height; ++y)
            for (int x = 0; x < zoom.width; ++x)
                crop.data.push_back(rgb[(std::size_t(zoom.y + y) * width + zoom.x + x) * 3 + 1]);
        const Raisr::Image upscaled = Raisr::resize(crop, outWidth, outHeight);
        const std::vector<float> green = superResolveGreen(pointers, gains, alignments, merged, noise, &zoom);
        QCOMPARE(int(green.size()), outWidth * outHeight);
        auto rms = [&](auto value) {
            double sum = 0; long n = 0;
            for (int y = 16; y < outHeight - 16; ++y)
                for (int x = 16; x < outWidth - 16; ++x) {
                    const double d = value(std::size_t(y) * outWidth + x) - truth[std::size_t(y) * outWidth + x];
                    if (std::isfinite(d)) { sum += d * d; ++n; }
                }
            return std::sqrt(sum / std::max(1L, n));
        };
        int holes = 0;
        for (float v : green) holes += !std::isfinite(v);
        const double upscaledError = rms([&](std::size_t i) { return upscaled.data[i]; });
        const double srError = rms([&](std::size_t i) { return std::isfinite(green[i]) ? green[i] : upscaled.data[i]; });
        qInfo("2x zoom green error vs truth: upscaled crop %.5f, super-resolved %.5f (%d holes of %d)",
              upscaledError, srError, holes, outWidth * outHeight);
        QVERIFY(srError < 0.55 * upscaledError);
        QVERIFY(holes < outWidth * outHeight / 50);

        // finish() renders just the zoomed crop at the output size.
        FinishOptions options = finishOptions(0);
        options.targetGain = 1.0 / exposure;
        options.zoom = zoom;
        std::vector<float> detail = green;
        options.detailGreen = &detail;
        const RgbImage image = finish(merged, options, nullptr);
        QCOMPARE(image.width, outWidth);
        QCOMPARE(image.height, outHeight);
        QCOMPARE(image.rgb.size(), std::size_t(outWidth) * outHeight * 3);
        double mean = 0;
        for (uint8_t v : image.rgb) mean += v;
        mean /= image.rgb.size();
        QVERIFY(mean > 40 && mean < 220);
    }

    // A camera that adds a constant to its tone-mapped luma when the exposure
    // rises (the Xperia 10 III's +0.155 for 2.3x): the curve recovers it, and
    // a frame covering too little of the range gives none.
    void yuvCameraCurve()
    {
        const int width = 640, height = 480;
        YuvFrame captured, metered, flat;
        captured.width = metered.width = flat.width = width;
        captured.height = metered.height = flat.height = height;
        const std::size_t size = std::size_t(width) * height * 3 / 2;
        captured.data.assign(size, 128);
        metered.data.assign(size, 128);
        flat.data.assign(size, 128);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const float v = 0.05f + 0.75f * float(x) / width;
                captured.data[std::size_t(y) * width + x] = uint8_t(v * 255 + 0.5f);
                metered.data[std::size_t(y) * width + x] = uint8_t(std::min(1.0f, v + 0.155f) * 255 + 0.5f);
                flat.data[std::size_t(y) * width + x] = 140;
            }
        const std::vector<float> curve = measureCameraCurve(captured, metered);
        QCOMPARE(int(curve.size()), 257);
        for (float x : {0.2f, 0.4f, 0.6f})
            QVERIFY2(std::abs(curve[int(x * 256)] - (x + 0.155f)) < 0.02f, qPrintable(QString::number(curve[int(x * 256)])));
        for (int i = 1; i <= 256; ++i) QVERIFY(curve[i] >= curve[i - 1]);
        QVERIFY(measureCameraCurve(flat, metered).empty());
    }

    void yuvToneRefinements()
    {
        // Front / ultra-wide: a hazy YUV burst (no real blacks) gets the same
        // black point as RAW, while its mid-tones keep their brightness.
        const int width = 640, height = 480;
        std::vector<YuvFrame> frames(4);
        for (int f = 0; f < 4; ++f) {
            std::mt19937 rng(50 + f);
            std::normal_distribution<double> noise(0.0, 1.5);
            YuvFrame &frame = frames[f];
            frame.width = width;
            frame.height = height;
            frame.data.assign(std::size_t(width) * height + 2 * std::size_t(width / 2) * (height / 2), 128);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    const double v = 60 + 120.0 * x / width + 25 * ((x / 16 + y / 16) % 2) + noise(rng);
                    frame.data[std::size_t(y) * width + x] = uint8_t(std::max(0.0, std::min(255.0, v)));
                }
        }
        std::vector<const YuvFrame *> pointers;
        for (const YuvFrame &f : frames) pointers.push_back(&f);
        auto lumaStats = [&](const RgbImage &image, double fraction) {
            std::vector<float> l;
            for (std::size_t i = 0; i < image.rgb.size(); i += 3)
                l.push_back(0.299f * image.rgb[i] + 0.587f * image.rgb[i + 1] + 0.114f * image.rgb[i + 2]);
            const std::size_t k = std::min(l.size() - 1, std::size_t(fraction * l.size()));
            std::nth_element(l.begin(), l.begin() + k, l.end());
            return double(l[k]);
        };
        YuvOptions plain;
        YuvOptions refined;
        refined.blackPoint = refined.whitePoint = true;
        refined.clarity = 0.4;
        refined.saturation = 1.05;
        YuvStats stats;
        const RgbImage before = renderYuvBurst(pointers, plain, nullptr);
        const RgbImage after = renderYuvBurst(pointers, refined, &stats);
        qInfo("yuv tone: p0.5 %.0f -> %.0f, median %.0f -> %.0f, black point %.3f",
              lumaStats(before, 0.005), lumaStats(after, 0.005), lumaStats(before, 0.5), lumaStats(after, 0.5),
              stats.blackPoint);
        QVERIFY(stats.blackPoint > 0);
        QVERIFY(lumaStats(after, 0.005) < lumaStats(before, 0.005) - 20);
        QVERIFY(std::abs(lumaStats(after, 0.5) - lumaStats(before, 0.5)) < 0.08 * lumaStats(before, 0.5));
    }

    void yuvSkinKeepsSoftTexture()
    {
        // A selfie: two identical patches of textured skin, one of them a
        // detected face. Clarity and sharpening boost the face's texture
        // less; the other patch is rendered as without a face.
        const int width = 640, height = 480;
        auto inPatch = [](int x, int y) { return y >= 140 && y < 340 && ((x >= 80 && x < 240) || (x >= 400 && x < 560)); };
        std::mt19937 textureRng(7);
        std::normal_distribution<double> textureNoise(0.0, 9.0);
        std::vector<double> texture(std::size_t(width / 2) * (height / 2));
        for (double &t : texture) t = textureNoise(textureRng);
        std::vector<YuvFrame> frames(4);
        for (int f = 0; f < 4; ++f) {
            std::mt19937 rng(80 + f);
            std::normal_distribution<double> noise(0.0, 1.0);
            YuvFrame &frame = frames[f];
            frame.width = width;
            frame.height = height;
            frame.data.assign(std::size_t(width) * height + 2 * std::size_t(width / 2) * (height / 2), 128);
            uint8_t *u = &frame.data[std::size_t(width) * height];
            uint8_t *v = u + std::size_t(width / 2) * (height / 2);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    // The same texture in both patches (pores, stubble).
                    const int tx = (x >= 400 ? x - 320 : x) / 6, ty = y / 6;
                    const double base = inPatch(x, y) ? 150 + texture[std::size_t(ty) * (width / 2) + tx] : 90;
                    frame.data[std::size_t(y) * width + x] = uint8_t(std::max(0.0, std::min(255.0, base + noise(rng))));
                    if (inPatch(x, y) && x % 2 == 0 && y % 2 == 0) {
                        u[std::size_t(y / 2) * (width / 2) + x / 2] = 112; // skin: Cb < 0, Cr > 0
                        v[std::size_t(y / 2) * (width / 2) + x / 2] = 150;
                    }
                }
        }
        std::vector<const YuvFrame *> pointers;
        for (const YuvFrame &f : frames) pointers.push_back(&f);
        YuvOptions options;
        options.clarity = 0.4;
        const RgbImage plain = renderYuvBurst(pointers, options, nullptr);
        options.faces.push_back({{80.0f / width, 140.0f / height, 240.0f / width, 340.0f / height}});
        const RgbImage withFace = renderYuvBurst(pointers, options, nullptr);
        // Green channel's deviation from its 9x9 mean inside a patch.
        auto textureOf = [&](const RgbImage &image, int x0) {
            auto g = [&](int xx, int yy) { return double(image.rgb[(std::size_t(yy) * width + xx) * 3 + 1]); };
            double sum = 0;
            int n = 0;
            for (int y = 170; y < 310; ++y)
                for (int x = x0 + 30; x < x0 + 130; ++x, ++n) {
                    double mean = 0;
                    for (int dy = -4; dy <= 4; ++dy)
                        for (int dx = -4; dx <= 4; ++dx) mean += g(x + dx, y + dy);
                    const double d = g(x, y) - mean / 81;
                    sum += d * d;
                }
            return std::sqrt(sum / n);
        };
        const double facePlain = textureOf(plain, 80), faceSoft = textureOf(withFace, 80);
        const double otherPlain = textureOf(plain, 400), otherWithFace = textureOf(withFace, 400);
        qInfo("skin texture: face %.2f -> %.2f, other patch %.2f -> %.2f", facePlain, faceSoft, otherPlain, otherWithFace);
        QVERIFY(faceSoft < 0.9 * facePlain);
        QVERIFY(std::abs(otherWithFace - otherPlain) < 0.03 * otherPlain);
    }

    void yuvBurstReducesNoise()
    {
        // Front / ultra-wide cameras: display-referred 8-bit YUV frames with
        // the ISP's denoising off, shifted by hand shake. The merged render
        // must be much closer to the clean frame than one noisy frame.
        const int factor = 2;
        const Scene fine = blurred(detailScene(2048, 1536), 1.5);
        const int width = fine.width / factor, height = fine.height / factor;
        auto encode = [](double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055; };
        auto makeFrame = [&](double shiftX, double shiftY, double lumaSigma, double chromaSigma, unsigned seed) {
            std::mt19937 rng(seed);
            std::normal_distribution<double> gauss(0.0, 1.0);
            std::vector<float> yPlane(std::size_t(width) * height), uFull(yPlane.size()), vFull(yPlane.size());
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    double rgb[3] = {0, 0, 0};
                    for (int c = 0; c < 3; ++c) {
                        for (int j = 0; j < factor; ++j)
                            for (int i = 0; i < factor; ++i)
                                rgb[c] += fine.at(int(std::lround(factor * (x + shiftX))) + i,
                                                  int(std::lround(factor * (y + shiftY))) + j, c);
                        rgb[c] = encode(std::min(1.0, rgb[c] / (factor * factor) * 1.6));
                    }
                    const double luma = 0.299 * rgb[0] + 0.587 * rgb[1] + 0.114 * rgb[2];
                    const std::size_t i = std::size_t(y) * width + x;
                    yPlane[i] = float(luma + lumaSigma * gauss(rng));
                    uFull[i] = float((rgb[2] - luma) / 1.772 + chromaSigma * gauss(rng));
                    vFull[i] = float((rgb[0] - luma) / 1.402 + chromaSigma * gauss(rng));
                }
            YuvFrame frame;
            frame.width = width;
            frame.height = height;
            const int cw = width / 2, ch = height / 2;
            frame.data.resize(std::size_t(width) * height + 2 * std::size_t(cw) * ch);
            auto quantise = [](double v) { return uint8_t(std::max(0, std::min(255, int(std::lround(v * 255))))); };
            for (std::size_t i = 0; i < yPlane.size(); ++i) frame.data[i] = quantise(yPlane[i]);
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    double us = 0, vs = 0;
                    for (int j = 0; j < 2; ++j)
                        for (int i = 0; i < 2; ++i) {
                            us += uFull[std::size_t(2 * y + j) * width + 2 * x + i];
                            vs += vFull[std::size_t(2 * y + j) * width + 2 * x + i];
                        }
                    frame.data[std::size_t(width) * height + std::size_t(y) * cw + x] = quantise(us / 4 + 0.5);
                    frame.data[std::size_t(width) * height + std::size_t(cw) * ch + std::size_t(y) * cw + x] = quantise(vs / 4 + 0.5);
                }
            return frame;
        };
        const double shifts[][2] = {{0, 0}, {0.5, 0.5}, {1.5, -1.0}, {-1.0, 1.5}, {2.0, 0.5}, {-0.5, -1.5}};
        std::vector<YuvFrame> frames;
        for (int k = 0; k < 6; ++k) frames.push_back(makeFrame(shifts[k][0], shifts[k][1], 0.025, 0.015, 900 + k));
        const YuvFrame clean = makeFrame(0, 0, 0, 0, 1);
        YuvOptions options;
        options.sharpening = 0;
        auto render = [&](const std::vector<const YuvFrame *> &input) {
            YuvStats stats;
            const RgbImage image = renderYuvBurst(input, options, &stats);
            qInfo("yuv x%d: luma noise %.4f chroma noise %.4f severity %.2f rejection %.2f, %.0f/%.0f/%.0f ms",
                  int(input.size()), stats.lumaNoise, stats.chromaNoise, stats.severity, stats.rejection,
                  stats.stageMs[0], stats.stageMs[1], stats.stageMs[2]);
            return image;
        };
        const RgbImage truth = render({&clean});
        std::vector<const YuvFrame *> all;
        for (const YuvFrame &f : frames) all.push_back(&f);
        options.spatialDenoise = 0; // the single noisy frame as delivered
        const RgbImage single = render({&frames[0]});
        options.spatialDenoise = 1;
        const RgbImage merged = render(all);
        QCOMPARE(merged.width, width);
        QCOMPARE(merged.height, height);
        auto rms = [&](const RgbImage &image) {
            double sum = 0; long n = 0;
            for (int y = 24; y < height - 24; ++y)
                for (int x = 24; x < width - 24; ++x)
                    for (int c = 0; c < 3; ++c) {
                        const double d = double(image.rgb[(std::size_t(y) * width + x) * 3 + c])
                                - truth.rgb[(std::size_t(y) * width + x) * 3 + c];
                        sum += d * d; ++n;
                    }
            return std::sqrt(sum / n);
        };
        const double singleError = rms(single), mergedError = rms(merged);
        // The red ball keeps its colour.
        double ball[3] = {0, 0, 0}, ballTruth[3] = {0, 0, 0};
        int n = 0;
        for (int y = 460; y < 480; ++y)
            for (int x = 750; x < 770; ++x, ++n)
                for (int c = 0; c < 3; ++c) {
                    ball[c] += merged.rgb[(std::size_t(y) * width + x) * 3 + c];
                    ballTruth[c] += truth.rgb[(std::size_t(y) * width + x) * 3 + c];
                }
        qInfo("rgb error vs clean frame: single %.2f, merged %.2f; ball %.0f %.0f %.0f (clean %.0f %.0f %.0f)",
              singleError, mergedError, ball[0] / n, ball[1] / n, ball[2] / n,
              ballTruth[0] / n, ballTruth[1] / n, ballTruth[2] / n);
        QVERIFY2(mergedError < 0.6 * singleError, "merged YUV burst should remove most of the noise");
        for (int c = 0; c < 3; ++c) QVERIFY(std::abs(ball[c] - ballTruth[c]) / n < 8);
    }

    void burstNoiseSpectrum()
    {
        // What a burst shows of its own noise: here stronger in the dark half
        // and blotchy (a 3x3 box over white noise), on a scene with a
        // brightness ramp, a clipped strip and a part full of detail that
        // the alternates see half a pixel off.
        const int width = 512, height = 384, count = 4;
        auto level = [&](int x) { return 0.15 + 0.7 * x / (width - 1); };
        auto sigma = [&](double l) { return 0.03 * (1.2 - l); };
        auto makeFrame = [&](unsigned seed, bool blotchy, double shift) {
            std::mt19937 rng(seed);
            std::normal_distribution<float> gauss(0.0f, 1.0f);
            Planes planes;
            planes.width = width;
            planes.height = height;
            std::vector<float> white(std::size_t(width + 2) * (height + 2));
            for (int p = 0; p < 4; ++p) {
                for (float &v : white) v = gauss(rng);
                planes.phase[p].resize(std::size_t(width) * height);
                for (int y = 0; y < height; ++y)
                    for (int x = 0; x < width; ++x) {
                        double noise = 0;
                        if (blotchy) {
                            for (int j = 0; j < 3; ++j)
                                for (int i = 0; i < 3; ++i) noise += white[std::size_t(y + j) * (width + 2) + x + i];
                            noise /= 3; // unit variance
                        } else {
                            noise = white[std::size_t(y + 1) * (width + 2) + x + 1];
                        }
                        double value = level(x) + sigma(level(x)) * noise;
                        // Detail: fine stripes, far above the noise.
                        if (y >= 256) value = level(x) + 0.12 * std::sin(1.9 * (x + shift) + 0.7 * y) + sigma(level(x)) * noise;
                        // Clipped: no noise at all.
                        if (y < 48 && x >= 448) value = 0.97;
                        planes.phase[p][std::size_t(y) * width + x] = float(value);
                    }
            }
            return planes;
        };
        Alignment still;
        still.tilesX = mergeTileCount(width);
        still.tilesY = mergeTileCount(height);
        still.offsets.assign(std::size_t(still.tilesX) * still.tilesY, TileOffset());
        const std::vector<Alignment> alignments(count - 1, still);
        for (int pass = 0; pass < 2; ++pass) {
            const bool blotchy = pass == 1;
            std::vector<Planes> frames;
            for (int i = 0; i < count; ++i) frames.push_back(makeFrame(700 + 10 * pass + i, blotchy, i ? 0.5 : 0.0));
            std::vector<const Planes *> pointers;
            for (const Planes &f : frames) pointers.push_back(&f);
            const std::vector<float> levels = tileLevels(grayImage(frames[0]), width, height);
            QCOMPARE(int(levels.size()), still.tilesX * still.tilesY);
            const NoiseSpectrum spectrum = measureNoiseSpectrum(pointers, alignments, levels);
            QVERIFY(spectrum.valid);
            // A 3x3 box of unit variance has 9x the power at DC, 7.7x in the
            // lowest band (a little less as measured: the tile's edges
            // spread it) and next to nothing in the highest; white noise has
            // the same in all.
            for (double l : {0.3, 0.5, 0.7}) {
                const double variance = sigma(l) * sigma(l);
                for (int p = 0; p < 4; ++p) {
                    const double low = spectrum.at(p, float(l), 0), high = spectrum.at(p, float(l), NoiseSpectrum::Bands - 1);
                    const double expectedLow = blotchy ? 7.7 * variance : variance;
                    QVERIFY2(low > 0.7 * expectedLow && low < 1.2 * expectedLow,
                             qPrintable(QStringLiteral("pass %1 level %2 phase %3: low band %4 vs %5")
                                        .arg(pass).arg(l).arg(p).arg(low).arg(expectedLow)));
                    if (blotchy)
                        QVERIFY2(high < 0.03 * low, qPrintable(QStringLiteral("high band %1 vs %2").arg(high).arg(low)));
                    else
                        QVERIFY2(high > 0.8 * variance && high < 1.25 * variance,
                                 qPrintable(QStringLiteral("level %1 phase %2: high band %3 vs %4")
                                            .arg(l).arg(p).arg(high).arg(variance)));
                }
                if (!blotchy) {
                    const double total = spectrum.variance(l);
                    QVERIFY2(total > 0.85 * variance && total < 1.2 * variance,
                             qPrintable(QStringLiteral("level %1: %2 vs %3").arg(l).arg(total).arg(variance)));
                }
            }
            // The clipped strip does not pull its level's noise to nothing.
            QVERIFY(spectrum.at(0, 0.95f, 5) > 0.5 * spectrum.at(0, 0.8f, 5));

            // The merge takes it in place of the model: four frames of
            // nothing but noise average to about half of one frame's.
            NoiseModel model;
            MergeOptions options;
            options.spatialStrength = 0;
            options.spectrum = &spectrum;
            options.tileLevel = &levels;
            MergeStats stats;
            const Planes merged = merge(pointers, alignments, model, options, &stats);
            double single2 = 0, merged2 = 0;
            for (int y = 64; y < 240; ++y)
                for (int x = 16; x < 432; ++x) {
                    const std::size_t i = std::size_t(y) * width + x;
                    single2 += std::pow(frames[0].phase[0][i] - level(x), 2.0);
                    merged2 += std::pow(merged.phase[0][i] - level(x), 2.0);
                }
            qInfo("%s noise: one frame %.4f, merged %.4f, rejection %.3f", blotchy ? "blotchy" : "white",
                  std::sqrt(single2 / (176 * 416)), std::sqrt(merged2 / (176 * 416)), stats.rejection);
            QVERIFY2(merged2 < 0.36 * single2, qPrintable(QStringLiteral("%1 vs %2").arg(merged2).arg(single2)));
        }
        // One frame, or a scene that is detail everywhere: no spectrum.
        {
            const Planes one = makeFrame(1, false, 0);
            const std::vector<float> levels = tileLevels(grayImage(one), width, height);
            QVERIFY(!measureNoiseSpectrum({&one}, {}, levels).valid);
            std::vector<Planes> frames;
            for (int i = 0; i < 3; ++i) {
                Planes planes = makeFrame(40 + i, false, 0);
                std::mt19937 rng(77); // the same in every frame: texture
                std::normal_distribution<float> gauss(0.0f, 0.1f);
                for (int p = 0; p < 4; ++p)
                    for (float &v : planes.phase[p]) v += gauss(rng);
                frames.push_back(planes);
            }
            const NoiseSpectrum spectrum = measureNoiseSpectrum({&frames[0], &frames[1], &frames[2]},
                                                                {still, still}, levels);
            QVERIFY(!spectrum.valid);
        }
    }

    void yuvBurstRemovesBlotchyColourNoise()
    {
        // Ultrawide and front cameras deliver processed frames: their colour
        // noise comes in blotches several pixels wide and grows towards the
        // shadows. A plain wall must come out with far less of it than the
        // average of the frames has.
        const int width = 640, height = 480, count = 6;
        const int cw = width / 2, ch = height / 2;
        auto makeFrame = [&](unsigned seed, bool noisy) {
            std::mt19937 rng(seed);
            std::normal_distribution<float> gauss(0.0f, 1.0f);
            YuvFrame frame;
            frame.width = width;
            frame.height = height;
            frame.data.resize(std::size_t(width) * height + 2 * std::size_t(cw) * ch);
            auto quantise = [](double v) { return uint8_t(std::max(0, std::min(255, int(std::lround(v * 255))))); };
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    const double luma = 0.3 + 0.3 * x / width;
                    frame.data[std::size_t(y) * width + x] = quantise(luma + (noisy ? 0.03 * (1.0 - luma) * gauss(rng) : 0.0));
                }
            const int radius = 1, size = 2 * radius + 1;
            std::vector<float> white(std::size_t(cw + size) * (ch + size));
            for (int plane = 0; plane < 2; ++plane) {
                for (float &v : white) v = gauss(rng);
                for (int y = 0; y < ch; ++y)
                    for (int x = 0; x < cw; ++x) {
                        double noise = 0;
                        for (int j = 0; j < size; ++j)
                            for (int i = 0; i < size; ++i) noise += white[std::size_t(y + j) * (cw + size) + x + i];
                        noise /= size; // unit variance, in blotches
                        const double luma = 0.3 + 0.3 * (2 * x) / width;
                        frame.data[std::size_t(width) * height + std::size_t(plane) * cw * ch + std::size_t(y) * cw + x]
                                = quantise(0.5 + (plane ? 0.03 : -0.02) + (noisy ? 0.02 * (1.0 - luma) * noise : 0.0));
                    }
            }
            return frame;
        };
        std::vector<YuvFrame> frames;
        for (int k = 0; k < count; ++k) frames.push_back(makeFrame(300 + k, true));
        std::vector<const YuvFrame *> pointers;
        for (const YuvFrame &f : frames) pointers.push_back(&f);
        YuvOptions options;
        YuvStats stats;
        const RgbImage merged = renderYuvBurst(pointers, options, &stats);
        QCOMPARE(merged.width, width);
        // The plain average of the frames' chroma, and the render's colour:
        // how much 3x3 block means of them vary, block against the next
        // (so the ramp does not count).
        auto blotches = [&](const std::vector<double> &plane, int w, int h) {
            const int block = 3, perRow = (w - 8) / block, rows = (h - 8) / block;
            std::vector<double> means;
            for (int j = 0; j < rows; ++j)
                for (int i = 0; i < perRow; ++i) {
                    double sum = 0;
                    for (int y = 4 + j * block; y < 4 + (j + 1) * block; ++y)
                        for (int x = 4 + i * block; x < 4 + (i + 1) * block; ++x) sum += plane[std::size_t(y) * w + x];
                    means.push_back(sum / (block * block));
                }
            double sum2 = 0;
            long n = 0;
            for (int j = 0; j < rows; ++j)
                for (int i = 0; i + 1 < perRow; ++i) {
                    const double d = means[std::size_t(j) * perRow + i + 1] - means[std::size_t(j) * perRow + i];
                    sum2 += d * d;
                    ++n;
                }
            return std::sqrt(sum2 / std::max(1L, n) / 2);
        };
        std::vector<double> averageV(std::size_t(cw) * ch, 0.0), renderV(std::size_t(width) * height);
        for (const YuvFrame &f : frames)
            for (std::size_t i = 0; i < averageV.size(); ++i)
                averageV[i] += f.data[std::size_t(width) * height + averageV.size() + i] / double(count);
        for (std::size_t i = 0; i < renderV.size(); ++i) {
            const uint8_t *p = &merged.rgb[i * 3];
            renderV[i] = (p[0] - (0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2])) / 1.402;
        }
        // Like for like: the render's colour brought to chroma size.
        std::vector<double> renderSmall(std::size_t(cw) * ch);
        for (int y = 0; y < ch; ++y)
            for (int x = 0; x < cw; ++x)
                renderSmall[std::size_t(y) * cw + x] = 0.25 * (renderV[std::size_t(2 * y) * width + 2 * x]
                        + renderV[std::size_t(2 * y) * width + 2 * x + 1] + renderV[std::size_t(2 * y + 1) * width + 2 * x]
                        + renderV[std::size_t(2 * y + 1) * width + 2 * x + 1]);
        const double before = blotches(averageV, cw, ch), after = blotches(renderSmall, cw, ch);
        qInfo("blotchy colour noise: plain average %.2f, render %.2f (of 255); chroma noise %.4f luma noise %.4f severity %.2f",
              before, after, stats.chromaNoise, stats.lumaNoise, stats.severity);
        // One frame's chroma noise is 0.02 * 0.55 on average: measured, not
        // the third of it that neighbouring pixels show.
        QVERIFY2(stats.chromaNoise > 0.008 && stats.chromaNoise < 0.014, qPrintable(QString::number(stats.chromaNoise)));
        QVERIFY2(after < 0.5 * before, qPrintable(QStringLiteral("%1 vs %2").arg(after).arg(before)));
        // And the wall keeps its colour.
        double mean[3] = {0, 0, 0}, truth[3] = {0, 0, 0};
        const YuvFrame flat = makeFrame(1, false);
        const RgbImage reference = renderYuvBurst({&flat}, options, nullptr);
        for (std::size_t i = 0; i < std::size_t(width) * height; ++i)
            for (int c = 0; c < 3; ++c) {
                mean[c] += merged.rgb[i * 3 + c];
                truth[c] += reference.rgb[i * 3 + c];
            }
        for (int c = 0; c < 3; ++c)
            QVERIFY2(std::abs(mean[c] - truth[c]) / (width * height) < 4,
                     qPrintable(QStringLiteral("channel %1: %2 vs %3").arg(c).arg(mean[c] / (width * height))
                                .arg(truth[c] / (width * height))));
    }

    void yuvBurstFromFiles()
    {
        // The bridge's I420 frames + sidecars through renderBurst(): YUV path,
        // rotation applied, sidecar records the input.
        QTemporaryDir dir;
        const int width = 640, height = 480;
        QStringList sidecars;
        for (int k = 0; k < 3; ++k) {
            std::mt19937 rng(40 + k);
            std::normal_distribution<double> gauss(0.0, 6.0);
            QByteArray data(width * height + 2 * (width / 2) * (height / 2), Qt::Uninitialized);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x)
                    data[y * width + x] = char(std::max(0, std::min(255, int(40 + x / 4 + gauss(rng)))));
            for (int i = width * height; i < data.size(); ++i) data[i] = char(128 + (i % 7) - 3);
            const QString yuvPath = dir.filePath(QStringLiteral("f%1.warm.raw16").arg(k));
            QFile yuv(yuvPath);
            QVERIFY(yuv.open(QIODevice::WriteOnly));
            yuv.write(data);
            yuv.close();
            QJsonObject m;
            m.insert("format", "I420");
            m.insert("width", width);
            m.insert("height", height);
            m.insert("raw_path", yuvPath);
            m.insert("camera_id", "1");
            m.insert("bracket_rotation", 90);
            const QString sidecar = dir.filePath(QStringLiteral("f%1.warm.json").arg(k));
            QFile json(sidecar);
            QVERIFY(json.open(QIODevice::WriteOnly));
            json.write(QJsonDocument(m).toJson());
            json.close();
            sidecars << sidecar;
        }
        const QString target = dir.filePath("out.jpg");
        QString error;
        QVERIFY2(renderBurst(target, sidecars, 90, RenderSettings(), &error), qPrintable(error));
        const QImage image(target);
        QCOMPARE(image.width(), height); // rotated by 90
        QCOMPARE(image.height(), width);
        QFile json(dir.filePath("out.json"));
        QVERIFY(json.open(QIODevice::ReadOnly));
        const QJsonObject info = QJsonDocument::fromJson(json.readAll()).object().value("raw_pipeline").toObject();
        QCOMPARE(info.value("input").toString(), QStringLiteral("yuv"));
        QCOMPARE(info.value("frames").toInt(), 3);
    }

    void jpegBurstFromFiles()
    {
        // Fallback burst frames as JPEG (format "JPEG") take the YUV merge.
        QTemporaryDir dir;
        const int width = 640, height = 480;
        QStringList sidecars;
        for (int k = 0; k < 3; ++k) {
            std::mt19937 rng(70 + k);
            std::normal_distribution<double> gauss(0.0, 6.0);
            QImage image(width, height, QImage::Format_RGB888);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    const int n = int(gauss(rng));
                    image.setPixel(x, y, qRgb(qBound(0, 200 + n, 255), qBound(0, 40 + x / 8 + n, 255), qBound(0, 60 + n, 255)));
                }
            const QString path = dir.filePath(QStringLiteral("f%1.warm.raw16").arg(k));
            QVERIFY(image.save(path, "JPG", 100));
            QJsonObject m;
            m.insert("format", "JPEG");
            m.insert("width", width);
            m.insert("height", height);
            m.insert("raw_path", path);
            m.insert("camera_id", "2");
            const QString sidecar = dir.filePath(QStringLiteral("f%1.warm.json").arg(k));
            QFile json(sidecar);
            QVERIFY(json.open(QIODevice::WriteOnly));
            json.write(QJsonDocument(m).toJson());
            json.close();
            sidecars << sidecar;
        }
        const QString target = dir.filePath("out.jpg");
        QString error;
        // Without the tone refinements: the scene has no blacks, and its
        // black point (which moves with how much noise is left: 0.343 to
        // 0.347 with the measured noise) would darken the centre by 10 to 12.
        RenderSettings settings;
        settings.toneRefinements = false;
        QVERIFY2(renderBurst(target, sidecars, 95, settings, &error), qPrintable(error));
        const QImage image(target);
        QCOMPARE(image.size(), QSize(width, height));
        // Colour survives the JPEG -> YUV -> RGB round trip.
        const QRgb centre = image.pixel(width / 2, height / 2);
        QVERIFY2(qAbs(qRed(centre) - 200) < 12 && qAbs(qBlue(centre) - 60) < 12, "colour changed");
        QFile json(dir.filePath("out.json"));
        QVERIFY(json.open(QIODevice::ReadOnly));
        const QJsonObject info = QJsonDocument::fromJson(json.readAll()).object().value("raw_pipeline").toObject();
        QCOMPARE(info.value("input").toString(), QStringLiteral("jpeg"));
    }

    void yuvUnderexposedBurstKeepsHighlights()
    {
        // A lit face that clips at the metered exposure (selfie, device
        // 2026-10-31): the burst is captured 1.2 EV darker and fused back.
        // The face keeps its texture, the room its metered brightness.
        const int width = 512, height = 384;
        const Scene scene = blurred(detailScene(width, height), 0.7);
        auto encode = [](double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(std::max(0.0, v), 1 / 2.4) - 0.055; };
        auto linearAt = [&](int x, int y) {
            const double dx = x - 300, dy = y - 170;
            const double base = 0.6 * scene.at(x, y, 1);
            // Face: bright, gently textured skin.
            return dx * dx + dy * dy < 70 * 70 ? 1.3 + 0.5 * scene.at(x, y, 1) : base;
        };
        auto makeFrame = [&](double exposure, unsigned seed) {
            std::mt19937 rng(seed);
            std::normal_distribution<double> gauss(0.0, 0.01);
            YuvFrame frame;
            frame.width = width;
            frame.height = height;
            frame.data.assign(std::size_t(width) * height * 3 / 2, 128);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    const double v = encode(std::min(1.0, linearAt(x, y) * exposure)) + gauss(rng);
                    frame.data[std::size_t(y) * width + x] = uint8_t(std::max(0, std::min(255, int(std::lround(v * 255)))));
                }
            return frame;
        };
        const double gain = std::pow(2.0, 1.2);
        std::vector<YuvFrame> frames;
        for (int k = 0; k < 4; ++k) frames.push_back(makeFrame(1.0 / gain, 300 + k));
        const YuvFrame metered = makeFrame(1.0, 400);
        YuvOptions options;
        options.sharpening = 0;
        const RgbImage single = renderYuvBurst({&metered}, options, nullptr);
        options.brightness = gain;
        std::vector<const YuvFrame *> pointers;
        for (const YuvFrame &f : frames) pointers.push_back(&f);
        const RgbImage fused = renderYuvBurst(pointers, options, nullptr);
        auto stats = [&](const RgbImage &image, int x0, int y0, int x1, int y1, double *stddev) {
            double sum = 0, sum2 = 0; long n = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x, ++n) {
                    const double v = image.rgb[(std::size_t(y) * width + x) * 3 + 1];
                    sum += v; sum2 += v * v;
                }
            const double mean = sum / n;
            if (stddev) *stddev = std::sqrt(std::max(0.0, sum2 / n - mean * mean));
            return mean;
        };
        double singleFaceSd = 0, fusedFaceSd = 0;
        const double singleFace = stats(single, 270, 140, 330, 200, &singleFaceSd);
        const double fusedFace = stats(fused, 270, 140, 330, 200, &fusedFaceSd);
        const double singleRoom = stats(single, 20, 300, 200, 370, nullptr);
        const double fusedRoom = stats(fused, 20, 300, 200, 370, nullptr);
        qInfo("face: metered %.0f (sd %.1f), fused %.0f (sd %.1f); room: metered %.0f, fused %.0f",
              singleFace, singleFaceSd, fusedFace, fusedFaceSd, singleRoom, fusedRoom);
        QVERIFY2(fusedFace < 245, "face still blown");
        QVERIFY2(fusedFaceSd > 2 * singleFaceSd + 1, "face texture not recovered");
        QVERIFY2(std::abs(fusedRoom - singleRoom) < 0.15 * singleRoom, "room brightness changed");
    }

    void yuvWarmCastAndDarkShadows()
    {
        // Device selfies 2026-10-31: under warm lamps the ISP left a strong
        // orange cast, and darker-captured bursts had crushed shadows.
        const int width = 512, height = 384;
        const Scene scene = blurred(detailScene(width, height), 0.7);
        auto encode = [](double v) { return v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(std::max(0.0, v), 1 / 2.4) - 0.055; };
        auto makeFrame = [&](double level, const double tint[3], double exposure, unsigned seed) {
            std::mt19937 rng(seed);
            std::normal_distribution<double> gauss(0.0, 0.006);
            YuvFrame frame;
            frame.width = width;
            frame.height = height;
            frame.data.resize(std::size_t(width) * height * 3 / 2);
            std::vector<double> cbs(std::size_t(width) * height), crs(cbs.size());
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x) {
                    // Neutral (grey) surfaces with texture, lit by the tint.
                    const double v = level * (0.3 + 0.7 * scene.at(x, y, 1) / 0.6);
                    double rgb[3];
                    for (int k = 0; k < 3; ++k) rgb[k] = encode(std::min(1.0, v * tint[k] * exposure));
                    const double luma = 0.299 * rgb[0] + 0.587 * rgb[1] + 0.114 * rgb[2];
                    const std::size_t i = std::size_t(y) * width + x;
                    frame.data[i] = uint8_t(std::max(0, std::min(255, int(std::lround((luma + gauss(rng)) * 255)))));
                    cbs[i] = (rgb[2] - luma) / 1.772;
                    crs[i] = (rgb[0] - luma) / 1.402;
                }
            const int cw = width / 2, ch = height / 2;
            for (int y = 0; y < ch; ++y)
                for (int x = 0; x < cw; ++x) {
                    const std::size_t i = std::size_t(2 * y) * width + 2 * x;
                    frame.data[std::size_t(width) * height + std::size_t(y) * cw + x] = uint8_t(std::lround(128 + 255 * cbs[i]));
                    frame.data[std::size_t(width) * height + std::size_t(cw) * ch + std::size_t(y) * cw + x] = uint8_t(std::lround(128 + 255 * crs[i]));
                }
            return frame;
        };
        auto meanRgb = [&](const RgbImage &image, double out[3]) {
            out[0] = out[1] = out[2] = 0;
            for (std::size_t i = 0; i < image.rgb.size(); i += 3)
                for (int k = 0; k < 3; ++k) out[k] += image.rgb[i + k];
            for (int k = 0; k < 3; ++k) out[k] /= image.rgb.size() / 3;
        };
        // Warm lamps: red x1.9, blue x0.5 in linear light (R/B 3.8).
        const double warm[3] = {1.9, 1.0, 0.5}, neutral[3] = {1.0, 1.0, 1.0};
        const YuvFrame warmFrame = makeFrame(0.25, warm, 1.0, 1);
        YuvOptions options;
        options.sharpening = 0;
        double warmRgb[3];
        meanRgb(renderYuvBurst({&warmFrame}, options, nullptr), warmRgb);
        const double inputRb = 1.9 / 0.5;
        auto linear = [](double v) { v /= 255; return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); };
        const double outputRb = linear(warmRgb[0]) / linear(warmRgb[2]);
        qInfo("warm cast: linear R/B %.2f -> %.2f", inputRb, outputRb);
        QVERIFY2(outputRb < 0.75 * inputRb, "strong warm cast not reduced");
        QVERIFY2(outputRb > 1.5, "the lamp's warmth should partly stay");
        // A normal scene is left alone.
        const YuvFrame neutralFrame = makeFrame(0.25, neutral, 1.0, 2);
        double neutralRgb[3];
        meanRgb(renderYuvBurst({&neutralFrame}, options, nullptr), neutralRgb);
        QVERIFY(std::abs(neutralRgb[0] - neutralRgb[2]) < 3);

        // A dim room captured 1.2 EV darker: shadows come out lifted, not
        // crushed, compared with a frame at the metered exposure.
        const double gain = std::pow(2.0, 1.2);
        std::vector<YuvFrame> dark;
        for (int k = 0; k < 4; ++k) dark.push_back(makeFrame(0.05, neutral, 1.0 / gain, 10 + k));
        const YuvFrame meteredDark = makeFrame(0.05, neutral, 1.0, 20);
        std::vector<const YuvFrame *> pointers;
        for (const YuvFrame &f : dark) pointers.push_back(&f);
        options.brightness = 1.0;
        const RgbImage metered = renderYuvBurst({&meteredDark}, options, nullptr);
        options.brightness = gain;
        const RgbImage lifted = renderYuvBurst(pointers, options, nullptr);
        auto percentile = [](const RgbImage &image, double fraction) {
            std::vector<int> values;
            for (std::size_t i = 1; i < image.rgb.size(); i += 3) values.push_back(image.rgb[i]);
            std::nth_element(values.begin(), values.begin() + std::size_t(fraction * values.size()), values.end());
            return values[std::size_t(fraction * values.size())];
        };
        qInfo("dim room p5/p25/p50: metered %d/%d/%d, burst %d/%d/%d",
              percentile(metered, 0.05), percentile(metered, 0.25), percentile(metered, 0.5),
              percentile(lifted, 0.05), percentile(lifted, 0.25), percentile(lifted, 0.5));
        QVERIFY2(percentile(lifted, 0.25) > percentile(metered, 0.25), "shadows not lifted");
        QVERIFY2(percentile(lifted, 0.05) >= 6, "blacks crushed");
    }

    void detailRetention()
    {
        // RAWPIPELINE_DETAIL=1: share of the scene's fine detail (0.2-0.45
        // cycles/pixel) that survives each stage of a handheld burst
        // (diagnostic, not run by default).
        if (qgetenv("RAWPIPELINE_DETAIL").isEmpty()) QSKIP("set RAWPIPELINE_DETAIL=1 to run");
        const int factor = 4;
        const Scene fine = blurred(detailScene(2048, 1536), 1.2);
        const double exposure = 0.3, s = 6.5e-5, o = 3e-7;
        std::mt19937 rng(5);
        std::uniform_real_distribution<double> shake(-3.0, 3.0);
        std::vector<BayerFrame> frames;
        for (int i = 0; i < 6; ++i)
            frames.push_back(mosaicFromFine(fine, factor, i ? std::round(shake(rng) * 4) / 4 : 0,
                                            i ? std::round(shake(rng) * 4) / 4 : 0, exposure, s, o, 800 + i));
        const int width = frames[0].width, height = frames[0].height;
        std::vector<float> truth(std::size_t(width) * height);
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                double sum = 0;
                for (int j = 0; j < factor; ++j)
                    for (int i = 0; i < factor; ++i) sum += fine.at(factor * x + i, factor * y + j, 1);
                truth[std::size_t(y) * width + x] = float(sum / (factor * factor) * exposure);
            }
        auto band = [&](const std::vector<float> &image) {
            // Fine-band energy of the difference-free image, 256x256 centre tile.
            const int n = 256, x0 = width / 2 - n / 2, y0 = height / 2 - n / 2;
            double energy = 0;
            for (int ky = -n / 2; ky < n / 2; ky += 2)
                for (int kx = -n / 2; kx < n / 2; kx += 2) {
                    const double r = std::sqrt(double(kx * kx + ky * ky)) / n;
                    if (r < 0.2 || r > 0.45) continue;
                    double re = 0, im = 0;
                    for (int y = 0; y < n; y += 2)
                        for (int x = 0; x < n; x += 2) {
                            const double v = image[std::size_t(y0 + y) * width + x0 + x];
                            const double a = -2 * M_PI * (double(kx) * x + double(ky) * y) / n;
                            re += v * std::cos(a);
                            im += v * std::sin(a);
                        }
                    energy += re * re + im * im;
                }
            return energy;
        };
        auto greenOf = [&](const Planes &planes) {
            std::vector<float> mosaic(std::size_t(width) * height);
            for (int y = 0; y < height; ++y)
                for (int x = 0; x < width; ++x)
                    mosaic[std::size_t(y) * width + x] = planes.phase[(y & 1) * 2 + (x & 1)][std::size_t(y / 2) * planes.width + x / 2];
            const std::vector<float> rgb = demosaic(mosaic, width, height, 0);
            std::vector<float> g(mosaic.size());
            for (std::size_t i = 0; i < g.size(); ++i) g[i] = rgb[i * 3 + 1];
            return g;
        };
        const double reference = band(truth);
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(6, 1.0);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes single = toPlanes(frames[0], 1.0);
        const std::vector<float> ref = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < 6; ++i) alignments.push_back(align(ref, greenImage(frames[i], 1.0), width / 2, height / 2));
        MergeOptions noSpatial;
        noSpatial.spatialStrength = 0;
        MergeOptions device; // as rendered on the phone at severity ~0.2
        device.spatialStrength = 1.3;
        device.spatialFloor = 0.1;
        device.spatialPilot = 0.5;
        const Planes mergedOnly = merge(pointers, gains, alignments, noise, noSpatial, nullptr);
        const Planes mergedDevice = merge(pointers, gains, alignments, noise, device, nullptr);
        std::vector<float> coverage;
        const std::vector<float> sr = superResolveGreen(pointers, gains, alignments, mergedDevice, noise, nullptr, &coverage);
        std::vector<float> srFilled = sr, dev = greenOf(mergedDevice);
        for (std::size_t i = 0; i < sr.size(); ++i) if (!std::isfinite(srFilled[i])) srFilled[i] = dev[i];
        double meanCoverage = 0;
        for (float c : coverage) meanCoverage += c;
        qInfo("fine detail kept vs scene: single frame %.2f, merge %.2f, merge+spatial denoise %.2f, super-resolved %.2f"
              " (coverage %.1f of 5 alternate frames)",
              band(greenOf(single)) / reference, band(greenOf(mergedOnly)) / reference,
              band(dev) / reference, band(srFilled) / reference, meanCoverage / coverage.size());
    }

    void noCheckerboardAtHardEdges()
    {
        // Leaves against a bright sky whose green clips, handheld with wind
        // moving the leaves on the right half in alternate frames. Neither the
        // demosaic (single frame) nor the super-resolved detail (burst) may
        // add a pixel-scale checkerboard ("dots" along branches) beyond the
        // scene's own share of that frequency.
        const int factor = 4, fineWidth = 2048, fineHeight = 1536;
        auto leaves = [&](float windShift) {
            Scene scene;
            scene.width = fineWidth;
            scene.height = fineHeight;
            scene.rgb.resize(std::size_t(fineWidth) * fineHeight * 3);
            for (int y = 0; y < fineHeight; ++y)
                for (int x = 0; x < fineWidth; ++x) {
                    const float u = x - (x > fineWidth / 2 ? windShift : 0.0f);
                    const float n = valueNoise(u / 23.0f, y / 23.0f, 3) * 0.6f + valueNoise(u / 9.0f, y / 9.0f, 4) * 0.4f;
                    // Thin diagonal branches plus leaf blobs.
                    const float branch = std::abs(std::fmod(u * 0.7f + y * 0.45f, 160.0f) - 80.0f);
                    const bool dark = n > 0.58f || branch < 5.0f;
                    float *p = &scene.rgb[(std::size_t(y) * fineWidth + x) * 3];
                    const float leaf = 0.04f + 0.08f * n;
                    p[0] = dark ? leaf * 0.9f : 1.25f;
                    p[1] = dark ? leaf * 1.3f : 1.3f;
                    p[2] = dark ? leaf * 0.5f : 1.3f;
                }
            return blurred(scene, 1.2);
        };
        const Scene still = leaves(0), windy = leaves(7);
        const double s = 6.5e-5, o = 3e-7;
        const double shifts[][2] = {{0, 0}, {0.5, 0.25}, {1.25, -0.5}, {-0.75, 0.75}, {0.25, -1.25}, {1.5, 1.0}};
        const int count = 6;
        std::vector<BayerFrame> frames;
        for (int i = 0; i < count; ++i)
            frames.push_back(mosaicFromFine(i % 2 ? windy : still, factor, shifts[i][0], shifts[i][1], 1.0, s, o, 900 + i));
        const int width = frames[0].width, height = frames[0].height;
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(count, 1.0);
        const std::vector<float> reference = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i) alignments.push_back(align(reference, greenImage(frames[i], 1.0), width / 2, height / 2));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        FinishOptions options;
        options.cfa = 0;
        options.wbGains = {{2.0, 1.0, 1.0, 1.0 / 0.7}};
        options.targetGain = 1.0;
        options.relativeNoise = 0.01;
        // Diagonal Nyquist energy of the output luma: (a - b - c + d) / 4
        // over each 2x2 cell, mean absolute value.
        auto checker = [&](const RgbImage &image) {
            double sum = 0;
            long n = 0;
            auto y = [&](int xx, int yy) {
                const uint8_t *p = &image.rgb[(std::size_t(yy) * image.width + xx) * 3];
                return 0.25 * p[0] + 0.6 * p[1] + 0.15 * p[2];
            };
            for (int yy = 16; yy < image.height - 16; ++yy)
                for (int xx = 16; xx < image.width - 16; ++xx, ++n)
                    sum += std::abs(y(xx, yy) - y(xx + 1, yy) - y(xx, yy + 1) + y(xx + 1, yy + 1)) / 4;
            return sum / n;
        };
        // The scene's own share: a clean, noise-free capture of the same
        // view with every channel sampled at every pixel.
        RgbImage ideal;
        ideal.width = width;
        ideal.height = height;
        ideal.rgb.resize(std::size_t(width) * height * 3);
        {
            for (int yy = 0; yy < height; ++yy)
                for (int xx = 0; xx < width; ++xx) {
                    double rgb[3] = {0, 0, 0};
                    for (int c = 0; c < 3; ++c) {
                        for (int j = 0; j < factor; ++j)
                            for (int i = 0; i < factor; ++i) rgb[c] += still.at(factor * xx + i, factor * yy + j, c);
                        rgb[c] /= factor * factor;
                    }
                    uint8_t *p = &ideal.rgb[(std::size_t(yy) * width + xx) * 3];
                    for (int c = 0; c < 3; ++c)
                        p[c] = uint8_t(std::lround(255 * std::pow(std::min(1.0, rgb[c]), 1 / 2.2)));
                }
        }
        const RgbImage single = finish(toPlanes(frames[0], 1.0), options, nullptr);
        const RgbImage plain = finish(merged, options, nullptr);
        std::vector<float> coverage;
        std::vector<float> detail = superResolveGreen(pointers, gains, alignments, merged, noise, nullptr, &coverage);
        FinishOptions withDetail = options;
        withDetail.detailGreen = &detail;
        withDetail.detailStrength = 0.9;
        withDetail.detailCoverage = &coverage;
        const RgbImage superResolved = finish(merged, withDetail, nullptr);
        dump(single, "leaves_single");
        dump(plain, "leaves_merged");
        dump(superResolved, "leaves_super_resolved");
        const double scene = checker(ideal);
        qInfo("checkerboard: ideal %.3f, single frame %.3f, merged %.3f, super-resolved %.3f",
              scene, checker(single), checker(plain), checker(superResolved));
        // Unclamped MHC measured 1.53x the scene here.
        QVERIFY(checker(single) < 1.3 * scene);
        QVERIFY(checker(plain) < 1.3 * scene);
        QVERIFY(checker(superResolved) <= 1.02 * checker(plain));
    }

    void superResolutionStillFrames_data()
    {
        QTest::addColumn<double>("move");
        QTest::newRow("still") << 0.0;
        QTest::newRow("almost still") << 0.12;
        QTest::newRow("handheld") << 1.0;
    }

    void superResolutionStillFrames()
    {
        // Upright and level edges in frames that hardly moved: no green was
        // sampled at the red and blue pixels, and the super-resolved detail
        // may not turn the edges into dotted lines (a wall in daylight).
        QFETCH(double, move);
        const int factor = 4;
        Scene scene;
        scene.width = 2048;
        scene.height = 1536;
        scene.rgb.resize(std::size_t(scene.width) * scene.height * 3);
        for (int y = 0; y < scene.height; ++y)
            for (int x = 0; x < scene.width; ++x) {
                const bool dark = (x / 90 + y / 110) % 2;
                for (int c = 0; c < 3; ++c)
                    scene.rgb[(std::size_t(y) * scene.width + x) * 3 + c] = dark ? 0.08f : 0.62f;
            }
        scene = blurred(scene, 2.0);
        const double s = 6.5e-5, o = 3e-7;
        const double shifts[][2] = {{0, 0}, {0.5, 0.25}, {1.25, -0.5}, {-0.75, 0.75}, {0.25, -1.25}, {1.5, 1.0}};
        const int count = 6;
        std::vector<BayerFrame> frames;
        for (int i = 0; i < count; ++i)
            frames.push_back(mosaicFromFine(scene, factor, move * shifts[i][0], move * shifts[i][1], 1.0, s, o, 40 + i));
        const int width = frames[0].width, height = frames[0].height;
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(count, 1.0);
        const std::vector<float> reference = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i)
            alignments.push_back(align(reference, greenImage(frames[i], 1.0), width / 2, height / 2));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        FinishOptions options;
        options.cfa = 0;
        options.relativeNoise = 0.01;
        // Pixels whose neighbours along the edge both differ the same way.
        auto dots = [&](const RgbImage &image) {
            double sum = 0;
            auto g = [&](int x, int y) { return int(image.rgb[(std::size_t(y) * image.width + x) * 3 + 1]); };
            for (int y = 16; y < image.height - 16; ++y)
                for (int x = 16; x < image.width - 16; ++x) {
                    const int a = 2 * g(x, y) - g(x, y - 1) - g(x, y + 1), b = 2 * g(x, y + 1) - g(x, y) - g(x, y + 2);
                    const int c = 2 * g(x, y) - g(x - 1, y) - g(x + 1, y), d = 2 * g(x + 1, y) - g(x, y) - g(x + 2, y);
                    if (a * b < 0) sum += std::min(std::abs(a), std::abs(b));
                    if (c * d < 0) sum += std::min(std::abs(c), std::abs(d));
                }
            return sum / (double(image.width) * image.height);
        };
        const RgbImage plain = finish(merged, options, nullptr);
        std::vector<float> coverage;
        std::vector<float> detail = superResolveGreen(pointers, gains, alignments, merged, noise, nullptr, &coverage);
        FinishOptions with = options;
        with.detailStrength = 0.95;
        with.detailCoverage = &coverage;
        with.detailGreen = &detail;
        const RgbImage superResolved = finish(merged, with, nullptr);
        // Spreading the samples' values instead gave 7.5 against 6.2 (still).
        qInfo("dotted edges: merged %.3f, super-resolved %.3f", dots(plain), dots(superResolved));
        QVERIFY(dots(superResolved) <= 1.03 * dots(plain));
    }

    void lensSharpnessGrid()
    {
        SharpnessGrid grid;
        QVERIFY(!grid.valid());
        grid.rows = 2;
        grid.cols = 3;
        grid.extra = {0.4f, 0.0f, 0.2f, 0.6f, 0.0f, 0.2f};
        QVERIFY(grid.valid());
        QVERIFY(std::abs(grid.at(0, 0.5) - 0.5f) < 1e-6f);
        QVERIFY(std::abs(grid.at(0.5, 0.3)) < 1e-6f);
        QVERIFY(std::abs(grid.at(2, -1) - 0.2f) < 1e-6f);
        grid.extra[1] = 3;
        QVERIFY(!grid.valid());
    }

    void sharpnessSeesShakeThroughNoise()
    {
        // A noisy, mostly flat frame (a wall) with one detailed area: the
        // shaken copy must score lower, although noise dominates the frame.
        const int width = 1024, height = 768;
        std::mt19937 random(17);
        std::normal_distribution<float> noise(0.0f, 0.03f);
        std::vector<float> sharp(std::size_t(width) * height), shaken(sharp.size());
        auto detail = [](int x, int y) {
            return (x / 3 + y / 5) % 2 ? 0.45f : 0.25f;
        };
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x) {
                const bool inDetail = x >= 400 && x < 600 && y >= 300 && y < 460;
                float blurred = 0;
                for (int k = -3; k <= 3; ++k) blurred += inDetail ? detail(x + k, y) : 0.3f;
                const std::size_t i = std::size_t(y) * width + x;
                sharp[i] = (inDetail ? detail(x, y) : 0.3f) + noise(random);
                shaken[i] = blurred / 7 + noise(random); // 7 px horizontal shake
            }
        const double a = sharpness(sharp, width, height), b = sharpness(shaken, width, height);
        qInfo("sharpness: sharp %.4f, shaken %.4f", a, b);
        QVERIFY(a > 1.1 * b);
    }

    void facesStayInNaturalRange()
    {
        // A face lit by a lamp in a dark room (the lift for the dark room
        // blew it out) and a backlit face against a bright sky (left dark):
        // with the face known, both land in a natural brightness range.
        const int w = 512, h = 384;
        auto render = [&](float background, float face, bool withFace, double targetGain) {
            Scene scene;
            scene.width = w;
            scene.height = h;
            scene.rgb.resize(std::size_t(w) * h * 3);
            for (int y = 0; y < h; ++y)
                for (int x = 0; x < w; ++x) {
                    const bool inFace = x >= 200 && x < 312 && y >= 120 && y < 260;
                    const float v = inFace ? face : background;
                    float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                    p[0] = v * 1.1f; p[1] = v; p[2] = v * 0.85f; // skin-ish warm grey
                }
            const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, 1.0, 2e-5, 1e-7, 21), 1.0);
            FinishOptions options = finishOptions(3);
            options.targetGain = targetGain;
            if (withFace) options.faces.push_back({{200.0f / w, 120.0f / h, 312.0f / w, 260.0f / h}});
            const RgbImage image = finish(frame, options, nullptr);
            double sum = 0;
            int n = 0;
            for (int y = 160; y < 220; ++y)
                for (int x = 230; x < 280; ++x, ++n) sum += image.rgb[(std::size_t(y) * w + x) * 3 + 1];
            return sum / n;
        };
        // The lamp-lit face is the brightest thing in the frame: the
        // highlight protection alone would map it close to white.
        const double lampWithout = render(0.01f, 0.25f, false, 3.2), lampWith = render(0.01f, 0.25f, true, 3.2);
        const double backlitWithout = render(0.8f, 0.012f, false, 1.0), backlitWith = render(0.8f, 0.012f, true, 1.0);
        qInfo("face (8-bit green): lamp-lit %.0f -> %.0f with face, backlit %.0f -> %.0f with face",
              lampWithout, lampWith, backlitWithout, backlitWith);
        QVERIFY(lampWith < lampWithout - 5 && lampWith <= 200);
        QVERIFY(backlitWith > backlitWithout + 10 && backlitWith >= 75); // 3 stops above the sky
    }

    void sunlitFaceKeepsColour()
    {
        // A small face half in sun in a dark forest (the fusion pyramid lets
        // the shadow lift spill onto it): its lit side must not clip, and its
        // skin is boosted less than the same colour elsewhere.
        const int w = 512, h = 384;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        auto inFace = [](int x, int y) { return x >= 230 && x < 290 && y >= 150 && y < 230; };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float v = y < 60 ? 0.3f : 0.012f; // sky, forest
                if (inFace(x, y)) v = x < 260 ? 0.2f : 0.04f;
                if (x >= 60 && x < 120 && y >= 250 && y < 330) v = 0.06f; // skin-coloured patch, no face
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                const bool warm = inFace(x, y) || (x >= 60 && x < 120 && y >= 250);
                p[0] = v * (warm ? 1.5f : 1.0f); p[1] = v; p[2] = v * (warm ? 0.75f : 1.0f);
            }
        const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, 1.0, 2e-5, 1e-7, 23), 1.0);
        auto render = [&](bool withFace, FinishStats *stats, bool fusion = true) {
            FinishOptions options = finishOptions(3);
            options.targetGain = 3.0;
            if (!fusion) options.localToneMapping = 0;
            if (withFace) options.faces.push_back({{230.0f / w, 150.0f / h, 290.0f / w, 230.0f / h}});
            return finish(frame, options, stats);
        };
        FinishStats plainStats, faceStats;
        const RgbImage plain = render(false, &plainStats), withFace = render(true, &faceStats);
        auto mean = [&](const RgbImage &image, int x0, int y0, int x1, int y1, int k) {
            double sum = 0;
            int n = 0;
            for (int y = y0; y < y1; ++y)
                for (int x = x0; x < x1; ++x, ++n) sum += image.rgb[(std::size_t(y) * w + x) * 3 + k];
            return sum / n;
        };
        const double litPlain = mean(plain, 238, 170, 256, 210, 0), litFace = mean(withFace, 238, 170, 256, 210, 0);
        const double shadeFace = mean(withFace, 268, 170, 284, 210, 1);
        // Skin chroma (R - B) in the face's shaded half, at equal brightness
        // (no fusion): the face gets less of the boost than skin hues get
        // elsewhere; the patch outside does not change.
        const RgbImage flatPlain = render(false, nullptr, false), flatFace = render(true, nullptr, false);
        auto chroma = [&](const RgbImage &image, int x0, int y0, int x1, int y1) {
            return mean(image, x0, y0, x1, y1, 0) - mean(image, x0, y0, x1, y1, 2);
        };
        const double skinFace = chroma(flatFace, 268, 170, 284, 210) / chroma(flatPlain, 268, 170, 284, 210);
        const double skinPatch = chroma(flatFace, 70, 260, 110, 320) / chroma(flatPlain, 70, 260, 110, 320);
        qInfo("sunlit face red: %.0f -> %.0f with face (gains %.2f/%.2f -> %.2f/%.2f); shade green %.0f; "
              "skin chroma x%.2f in face, x%.2f outside",
              litPlain, litFace, plainStats.shortGain, plainStats.longGain, faceStats.shortGain, faceStats.longGain,
              shadeFace, skinFace, skinPatch);
        QVERIFY(litPlain >= 250 && litFace < 245);
        QVERIFY(shadeFace > 40);
        QVERIFY(skinFace < 0.98 && std::abs(skinPatch - 1.0) < 0.01);
    }

    void toneEndsAddNoGrain()
    {
        // An indoor wall whose brightest tones stop short: the white-point
        // stretch brightens it, but its noise must not grow with the slope
        // (it moves the smooth layer only).
        const int w = 512, h = 384;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c) scene.rgb[(std::size_t(y) * w + x) * 3 + c] = 0.12f + 0.10f * x / w;
        const Planes frame = toPlanes(mosaicFrame(scene, 3, 0, 0, 1.0, 4e-4, 2e-6, 31), 1.0);
        FinishOptions plain = finishOptions(3);
        plain.targetGain = 2.0;
        plain.localToneMapping = 0;
        plain.sharpening = 0;
        FinishOptions stretched = plain;
        stretched.blackPoint = stretched.whitePoint = true;
        FinishStats stats;
        const RgbImage a = finish(frame, plain, nullptr), b = finish(frame, stretched, &stats);
        auto grain = [&](const RgbImage &image) {
            double sum = 0, sum2 = 0;
            long n = 0;
            for (int y = 16; y < h - 16; ++y)
                for (int x = 16; x < w - 16; ++x, ++n) {
                    auto g = [&](int xx, int yy) { return double(image.rgb[(std::size_t(yy) * w + xx) * 3 + 1]); };
                    const double l = 4 * g(x, y) - g(x - 1, y) - g(x + 1, y) - g(x, y - 1) - g(x, y + 1);
                    sum += l; sum2 += l * l;
                }
            return std::sqrt(sum2 / n - (sum / n) * (sum / n));
        };
        qInfo("tone ends: white scale %.2f, grain %.2f -> %.2f", stats.whiteScale, grain(a), grain(b));
        QVERIFY(stats.whiteScale > 1.05);
        QVERIFY(grain(b) <= 1.1 * grain(a));
    }

    void superResolutionAddsNoGrain()
    {
        // A flat wall in a noisy indoor burst (ISO ~1700 on the phone): the
        // super-resolved estimate has fewer samples per pixel than the merge,
        // so swapping its fine detail in unfiltered roughly doubled the grain
        // on a real capture. The swap may not add noise where there is no
        // detail to gain.
        const int factor = 4;
        Scene wall;
        wall.width = 1024;
        wall.height = 768;
        wall.rgb.assign(std::size_t(wall.width) * wall.height * 3, 0.0f);
        for (std::size_t i = 0; i < wall.rgb.size(); i += 3) {
            wall.rgb[i] = 0.36f; wall.rgb[i + 1] = 0.42f; wall.rgb[i + 2] = 0.40f;
        }
        const double s = 1.2e-3, o = 2e-5;
        const double shifts[][2] = {{0, 0}, {0.5, 0.25}, {1.25, -0.5}, {-0.75, 0.75}, {0.25, -1.25}, {1.5, 1.0},
                                    {-0.5, -0.75}, {0.75, 1.5}};
        const int count = 8;
        std::vector<BayerFrame> frames;
        for (int i = 0; i < count; ++i)
            frames.push_back(mosaicFromFine(wall, factor, shifts[i][0], shifts[i][1], 0.5, s, o, 1100 + i));
        const int width = frames[0].width, height = frames[0].height;
        std::vector<const BayerFrame *> pointers;
        for (const BayerFrame &f : frames) pointers.push_back(&f);
        const std::vector<double> gains(count, 1.0);
        const std::vector<float> reference = greenImage(frames[0], 1.0);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i) alignments.push_back(align(reference, greenImage(frames[i], 1.0), width / 2, height / 2));
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes merged = merge(pointers, gains, alignments, noise, MergeOptions(), nullptr);
        FinishOptions options;
        options.cfa = 0;
        options.wbGains = {{2.0, 1.0, 1.0, 1.0 / 0.7}};
        options.targetGain = 2.0;
        options.relativeNoise = 0.03;
        auto grain = [&](const RgbImage &image) {
            double sum = 0, sum2 = 0;
            long n = 0;
            for (int y = 16; y < image.height - 16; ++y)
                for (int x = 16; x < image.width - 16; ++x, ++n) {
                    auto g = [&](int xx, int yy) { return double(image.rgb[(std::size_t(yy) * image.width + xx) * 3 + 1]); };
                    const double l = 4 * g(x, y) - g(x - 1, y) - g(x + 1, y) - g(x, y - 1) - g(x, y + 1);
                    sum += l;
                    sum2 += l * l;
                }
            return std::sqrt(std::max(0.0, sum2 / n - (sum / n) * (sum / n)));
        };
        const RgbImage plain = finish(merged, options, nullptr);
        std::vector<float> coverage;
        std::vector<float> detail = superResolveGreen(pointers, gains, alignments, merged, noise, nullptr, &coverage);
        FinishOptions withDetail = options;
        withDetail.detailGreen = &detail;
        withDetail.detailCoverage = &coverage;
        withDetail.detailStrength = 0.7;
        const RgbImage superResolved = finish(merged, withDetail, nullptr);
        qInfo("flat wall grain: merged %.2f, super-resolved %.2f", grain(plain), grain(superResolved));
        QVERIFY(grain(superResolved) <= 1.05 * grain(plain));
    }

    // A bright, even scene: light neutral ground with soft texture and a
    // few dark objects, `top` at its brightest (captured, linear).
    static Scene evenScene(int width, int height, float top, float darkest)
    {
        Scene scene = detailScene(width, height);
        float low = 1e9f, high = 0;
        for (std::size_t i = 0; i < scene.rgb.size(); i += 3) {
            low = std::min(low, scene.rgb[i + 1]);
            high = std::max(high, scene.rgb[i + 1]);
        }
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                float *p = &scene.rgb[(std::size_t(y) * width + x) * 3];
                float v = top * (0.65f + 0.35f * (p[1] - low) / std::max(1e-6f, high - low));
                if (x > width / 8 && x < width / 4 && y > height / 2 && y < height * 3 / 4) v = darkest;
                p[0] = p[1] = p[2] = v;
            }
        }
        return scene;
    }

    static int percentileOf(const RgbImage &image, int channel, double fraction)
    {
        std::vector<int> values;
        for (std::size_t i = channel; i < image.rgb.size(); i += 3) values.push_back(image.rgb[i]);
        const std::size_t k = std::min(values.size() - 1, std::size_t(fraction * values.size()));
        std::nth_element(values.begin(), values.begin() + k, values.end());
        return values[k];
    }

    void whitesReachTheCamerasRendering()
    {
        // Snow under an overcast sky as a real burst had it: the brightest
        // part at 0.44 of the sensor's range once the 1.41x underexposure is
        // undone, and a lens shading table that darkens the centre to 0.45
        // (the bundled one). At the camera's own rendering (shading centre
        // 1) that is 0.62 linear: white. Stopping the highlights at
        // targetGain left them at 0.28: grey (185 of 255 with all the tone
        // refinements, as measured on the phone).
        const int w = 512, h = 384;
        const Planes planes = toPlanes(mosaicFrame(evenScene(w, h, 0.44f / 1.41f, 0.01f), 0, 0, 0, 1.0, 1e-5, 1e-7, 21), 1.0);
        ShadingGrid shading;
        shading.rows = shading.cols = 2;
        for (std::vector<float> &phase : shading.phase) phase.assign(4, 0.45f);
        FinishOptions options = finishOptions(0);
        options.shading = &shading;
        options.targetGain = 1.41;
        options.blackPoint = options.whitePoint = true;
        FinishStats before, after;
        const RgbImage grey = finish(planes, options, &before);
        options.highlightRoom = 1 / 0.45;
        const RgbImage white = finish(planes, options, &after);
        dump(grey, "snow_highlights_at_target_gain");
        dump(white, "snow_highlights_at_camera_rendering");
        qInfo("snow whites: %d -> %d of 255 (short gain %.2f -> %.2f)", percentileOf(grey, 1, 0.99),
              percentileOf(white, 1, 0.99), before.shortGain, after.shortGain);
        QVERIFY(std::abs(before.shortGain - 1.41) < 0.01);
        QVERIFY(std::abs(after.shortGain - 1.41 / 0.45) < 0.05);
        QVERIFY(percentileOf(grey, 1, 0.99) < 170);
        QVERIFY(percentileOf(white, 1, 0.99) >= 205);
        // Nothing clips, and the dark object stays dark.
        QVERIFY(percentileOf(white, 1, 0.999) < 250);
        QVERIFY(percentileOf(white, 1, 0.01) < 40);
        // Night mode and a scene whose highlights already fill the range
        // are not touched: the room is only used where there is any.
        const Scene hdr = hdrScene(w, h);
        const Planes contrast = toPlanes(mosaicFrame(hdr, 0, 0, 0, 0.25, 1e-5, 1e-7, 22), 1.0);
        FinishOptions plain = finishOptions(0);
        plain.targetGain = 4.0;
        FinishOptions roomy = plain;
        roomy.highlightRoom = 1 / 0.45;
        QCOMPARE(finish(contrast, roomy, nullptr).rgb, finish(contrast, plain, nullptr).rgb);
    }

    void hazyScenesKeepTheirBlackPoint()
    {
        // The black point move fades out for hazy scenes instead of
        // stopping at once: a slightly lighter darkest tone must not make
        // the whole photo jump (it did, at an output level of 0.25).
        const int w = 384, h = 256;
        FinishOptions options = finishOptions(0);
        options.blackPoint = options.whitePoint = true;
        double previousLow = -1, previousDark = -1, largestStep = 0;
        bool crossed = false;
        for (int step = 0; step < 24; ++step) {
            const float darkest = 0.02f + 0.008f * step;
            const Planes planes = toPlanes(mosaicFrame(evenScene(w, h, 0.5f, darkest), 0, 0, 0, 1.0, 1e-5, 1e-7, 23), 1.0);
            FinishStats stats;
            const RgbImage image = finish(planes, options, &stats);
            const double dark = percentileOf(image, 1, 0.01);
            if (previousLow >= 0) {
                largestStep = std::max(largestStep, std::abs(dark - previousDark));
                crossed = crossed || (previousLow < 0.47 && stats.lowLevel >= 0.47);
            }
            previousLow = stats.lowLevel;
            previousDark = dark;
        }
        qInfo("black point: largest step between neighbouring scenes %.1f of 255", largestStep);
        QVERIFY2(crossed, "the scenes must span the old limit");
        QVERIFY(largestStep < 16);
    }

    void coolCastPulledTowardsNeutral()
    {
        // Snow and concrete at dusk: everything near-neutral is blue (red at
        // 0.61 of green, blue at 1.5, as measured in a real photo). Part of
        // the cast is taken out; a warm cast, a scene with something truly
        // neutral in it, and a colourful scene are left alone.
        const int w = 512, h = 384;
        auto render = [&](float red, float blue, float neutralShare, double strength, FinishStats *stats) {
            Scene scene = evenScene(w, h, 0.5f, 0.02f);
            for (int y = 0; y < h; ++y) {
                for (int x = 0; x < w; ++x) {
                    if (x < w * neutralShare) continue;
                    float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                    p[0] *= red;
                    p[2] *= blue;
                }
            }
            FinishOptions options = finishOptions(0);
            options.coolCast = strength;
            return finish(toPlanes(mosaicFrame(scene, 0, 0, 0, 1.0, 1e-5, 1e-7, 24), 1.0), options, stats);
        };
        auto blueOverRed = [&](const RgbImage &image) {
            double r = 0, b = 0;
            for (int y = h / 8; y < h / 4; ++y)
                for (int x = w / 2; x < w * 3 / 4; ++x) {
                    r += image.rgb[(std::size_t(y) * w + x) * 3];
                    b += image.rgb[(std::size_t(y) * w + x) * 3 + 2];
                }
            return b / r;
        };
        FinishStats off, dusk, warm, anchored;
        const RgbImage blue = render(0.61f, 1.5f, 0, 0, &off);
        const RgbImage corrected = render(0.61f, 1.5f, 0, 0.6, &dusk);
        dump(blue, "dusk_cast");
        dump(corrected, "dusk_cast_corrected");
        qInfo("cool cast: blue/red %.2f -> %.2f (gains %.2f, %.2f; cast %.2f, neutral share %.3f)", blueOverRed(blue),
              blueOverRed(corrected), dusk.castRed, dusk.castBlue, dusk.castCool, dusk.castNeutralShare);
        QCOMPARE(off.castRed, 1.0);
        QVERIFY(dusk.castRed > 1.15 && dusk.castRed <= 1.3 && std::abs(dusk.castRed * dusk.castBlue - 1) < 1e-6);
        // About half of the visible cast is gone.
        QVERIFY(blueOverRed(corrected) - 1 < 0.55 * (blueOverRed(blue) - 1));
        // Still on the cool side: a pull, not a reversal.
        QVERIFY(blueOverRed(corrected) > 1.05);
        render(1.5f, 0.61f, 0, 0.6, &warm);
        QCOMPARE(warm.castRed, 1.0);
        // A third of the frame is neutral: the white balance is right.
        render(0.61f, 1.5f, 0.34f, 0.6, &anchored);
        QVERIFY(anchored.castNeutralShare > 0.05);
        QCOMPARE(anchored.castRed, 1.0);
        // A weak cast within the dead band.
        FinishStats slight;
        render(0.95f, 1.05f, 0, 0.6, &slight);
        QCOMPARE(slight.castRed, 1.0);
    }

    void strongColoursKeepTheirGradation()
    {
        // A strong blue from dark to bright (painted insulation boards, LED
        // light): the saturation boost used to push its blue channel into
        // the limit over much of the range, leaving a flat patch. Now the
        // boost stops at the limit; a mild colour is boosted as before.
        const int w = 512, h = 256;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                const float level = 0.05f + 0.5f * x / w;
                if (y < h / 2) {
                    p[0] = 0.25f * level; p[1] = 0.45f * level; p[2] = 1.0f * level; // strong blue
                } else {
                    p[0] = 0.8f * level; p[1] = 1.0f * level; p[2] = 0.9f * level;   // mild green-grey
                }
            }
        }
        const Planes planes = toPlanes(mosaicFrame(scene, 0, 0, 0, 1.0, 1e-5, 1e-7, 25), 1.0);
        FinishOptions options = finishOptions(0);
        options.saturation = 1.3; // well above the default, to reach the limit
        FinishOptions plain = options;
        plain.saturation = 1.0;
        const RgbImage boosted = finish(planes, options, nullptr);
        const RgbImage unboosted = finish(planes, plain, nullptr);
        dump(boosted, "strong_blue_ramp");
        int pinned = 0, total = 0;
        double chromaBoosted = 0, chromaPlain = 0;
        for (int y = 8; y < h - 8; ++y) {
            for (int x = 8; x < w - 8; ++x) {
                const uint8_t *p = &boosted.rgb[(std::size_t(y) * w + x) * 3];
                const uint8_t *q = &unboosted.rgb[(std::size_t(y) * w + x) * 3];
                if (y < h / 2 - 8) {
                    ++total;
                    // Pinned by the boost: at the limit where the plain render is not.
                    if (p[2] == 255 && q[2] < 250) ++pinned;
                } else if (y > h / 2 + 8) {
                    chromaBoosted += p[1] - p[0];
                    chromaPlain += q[1] - q[0];
                }
            }
        }
        qInfo("strong blue: %.2f%% of pixels pinned at the limit by the boost; mild colour chroma x%.2f",
              100.0 * pinned / total, chromaBoosted / chromaPlain);
        QVERIFY(pinned < total / 100);
        QVERIFY(chromaBoosted > 1.2 * chromaPlain);
    }

    void brightSkyKeepsItsShades()
    {
        // A sky over dark ground: the ground asks for a bright rendering in
        // which the sky's blue has no room left. It used to become one flat
        // 255; its shades have to survive, brighter sky giving more blue.
        const int w = 512, h = 384, sky = h / 2;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                const float level = y < sky ? 0.3f + 0.2f * x / w : 0.03f;
                p[0] = (y < sky ? 0.45f : 1.0f) * level;
                p[1] = (y < sky ? 0.70f : 1.0f) * level;
                p[2] = level;
            }
        }
        const Planes planes = toPlanes(mosaicFrame(scene, 0, 0, 0, 1.0, 1e-6, 1e-8, 27), 1.0);
        FinishOptions options = finishOptions(0);
        options.targetGain = 2.0;
        const RgbImage image = finish(planes, options, nullptr);
        dump(image, "bright_sky_ramp");
        int flat = 0, total = 0;
        double blue[4] = {0, 0, 0, 0};
        int count[4] = {0, 0, 0, 0};
        for (int y = 16; y < sky - 48; ++y) {
            for (int x = 16; x < w - 16; ++x) {
                const int value = image.rgb[(std::size_t(y) * w + x) * 3 + 2];
                ++total;
                flat += value == 255;
                blue[x * 4 / w] += value;
                ++count[x * 4 / w];
            }
        }
        for (int i = 0; i < 4; ++i) blue[i] /= count[i];
        qInfo("bright sky: %.2f%% of blue at 255, quarters %.1f %.1f %.1f %.1f", 100.0 * flat / total, blue[0],
              blue[1], blue[2], blue[3]);
        QVERIFY(blue[3] > 240); // the scene does reach the limit
        QVERIFY(flat < total / 100);
        QVERIFY(blue[1] > blue[0] && blue[2] > blue[1] && blue[3] > blue[2]);
    }

    void softHeadroomIsSmooth()
    {
        // Unchanged below the knee, rising without a kink, never quite 1.
        QCOMPARE(softHeadroom(0.5f, 0.8f), 0.5f);
        float previous = softHeadroom(0.0f, 0.8f);
        for (int i = 1; i <= 200; ++i) {
            const float value = softHeadroom(i / 100.0f, 0.8f);
            QVERIFY(value > previous && value - previous <= 0.01001f && value < 1.0f);
            previous = value;
        }
    }

    void boostFavoursWeakColours()
    {
        // Flat patches: the default boost lifts a weak colour more than a
        // strong one, and skin hues less than others even without a face.
        const int w = 512, h = 128, patch = w / 4;
        const float colours[4][3] = {
            {0.20f, 0.30f, 0.23f},  // weak green-grey
            {0.05f, 0.30f, 0.08f},  // strong green
            {0.40f, 0.27f, 0.20f},  // skin
            {0.20f, 0.27f, 0.40f},  // as strong as the skin, but blue
        };
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                for (int c = 0; c < 3; ++c)
                    scene.rgb[(std::size_t(y) * w + x) * 3 + c] = colours[x / patch][c];
        const Planes planes = toPlanes(mosaicFrame(scene, 0, 0, 0, 1.0, 1e-6, 1e-8, 26), 1.0);
        const FinishOptions options = finishOptions(0);
        FinishOptions plain = options;
        plain.saturation = 1.0;
        const RgbImage a = finish(planes, options, nullptr), b = finish(planes, plain, nullptr);
        auto chroma = [&](const RgbImage &image, int k) {
            double mean[3] = {0, 0, 0};
            for (int y = 32; y < h - 32; ++y)
                for (int x = k * patch + 32; x < (k + 1) * patch - 32; ++x)
                    for (int c = 0; c < 3; ++c) mean[c] += image.rgb[(std::size_t(y) * w + x) * 3 + c];
            return std::max({mean[0], mean[1], mean[2]}) - std::min({mean[0], mean[1], mean[2]});
        };
        double boost[4];
        for (int k = 0; k < 4; ++k) boost[k] = chroma(a, k) / chroma(b, k);
        qInfo("boost: weak x%.3f, strong x%.3f, skin x%.3f, blue x%.3f", boost[0], boost[1], boost[2], boost[3]);
        QVERIFY(boost[0] > boost[3] && boost[3] > boost[1]);
        QVERIFY(boost[1] >= 0.99 && boost[1] < 1.1);
        QVERIFY(boost[2] > 1.0 && boost[2] - 1 < 0.75 * (boost[3] - 1));
    }

    void smallHighlightInDarkScene()
    {
        // Night room: dim textured background, a lamp-lit face that is NOT
        // clipped in the RAW. Local tone mapping must not blow it out.
        const int w = 768, h = 1024;
        Scene scene;
        scene.width = w;
        scene.height = h;
        scene.rgb.resize(std::size_t(w) * h * 3);
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                float *p = &scene.rgb[(std::size_t(y) * w + x) * 3];
                const float t = 0.6f + 0.4f * valueNoise(x / 24.0f, y / 24.0f, 3);
                p[0] = 0.025f * t; p[1] = 0.02f * t; p[2] = 0.015f * t;
                const float dx = (x - w / 2) / 110.0f, dy = (y - h * 0.4f) / 140.0f;
                if (dx * dx + dy * dy < 1) {
                    // Lamp-lit: bright centre falling off towards the edges.
                    const float skin = (0.85f + 0.15f * valueNoise(x / 6.0f, y / 6.0f, 9))
                            * (1.0f - 0.6f * (dx * dx + dy * dy));
                    p[0] = 0.55f * skin; p[1] = 0.38f * skin; p[2] = 0.30f * skin;
                }
            }
        }
        const double s = 3e-3, o = 2e-4;
        const Planes frame = toPlanes(mosaicFrame(scene, 0, 0, 0, 1.0, s, o, 77), 1.0);
        NoiseModel noise;
        QVERIFY(noiseFromProfile({s, o}, &noise));
        const Planes denoised = merge({&frame}, {}, noise, MergeOptions(), nullptr);
        FinishOptions global = finishOptions(0);
        global.localToneMapping = 0;
        FinishOptions local = finishOptions(0);
        FinishStats stats;
        const RgbImage a = finish(denoised, global, nullptr), b = finish(denoised, local, &stats);
        dump(a, "night_face_global");
        dump(b, "night_face_local");
        auto face = [&](const RgbImage &image, int c) {
            double sum = 0; int n = 0;
            for (int y = int(h * 0.4) - 40; y < int(h * 0.4) + 40; ++y)
                for (int x = w / 2 - 40; x < w / 2 + 40; ++x) { sum += image.rgb[(std::size_t(y) * w + x) * 3 + c]; ++n; }
            return sum / n;
        };
        qInfo("night face: global R %.0f G %.0f, local R %.0f G %.0f (gains %.2f/%.2f key %.4f)",
              face(a, 0), face(a, 1), face(b, 0), face(b, 1), stats.shortGain, stats.longGain, stats.keyLevel);
        // The face must keep tonal separation from white.
        QVERIFY2(face(b, 0) < 245 && face(b, 1) < 235, "face blown out by local tone mapping");

        // Overexposed so red and green clip on the face while blue survives
        // (what the sensor did in a real night capture): the rebuilt face
        // keeps skin colour and texture instead of a flat white patch.
        const Planes hot = toPlanes(mosaicFrame(scene, 0, 0, 0, 4.0, s, o, 78), 1.0);
        const RgbImage rebuilt = finish(merge({&hot}, {}, noise, MergeOptions(), nullptr), local, nullptr);
        dump(rebuilt, "night_face_clipped_rebuilt");
        auto spread = [&](const RgbImage &image, int c) {
            double sum = 0, sum2 = 0; int n = 0;
            for (int y = int(h * 0.4) - 40; y < int(h * 0.4) + 40; ++y)
                for (int x = w / 2 - 40; x < w / 2 + 40; ++x) {
                    const double v = image.rgb[(std::size_t(y) * w + x) * 3 + c];
                    sum += v; sum2 += v * v; ++n;
                }
            return std::sqrt(std::max(0.0, sum2 / n - (sum / n) * (sum / n)));
        };
        qInfo("clipped face rebuilt: R %.0f G %.0f B %.0f, G spread %.1f",
              face(rebuilt, 0), face(rebuilt, 1), face(rebuilt, 2), spread(rebuilt, 1));
        // (Red is at the limit here; the saturation boost no longer pushes
        // blue further down next to a pinned channel, so a little less than
        // the 27 it was.)
        QVERIFY2(face(rebuilt, 0) - face(rebuilt, 2) > 20, "rebuilt face lost its skin colour");
        QVERIFY2(spread(rebuilt, 1) > 3, "rebuilt face has no texture");
    }

    void blownWallKeepsOneColour()
    {
        // A white wall in lamplight, up to 1.8 times the clip level, next to
        // a wooden door (a real tripod shot had orange and lavender patches
        // on it): red over blue and green as on the wall's unclipped part.
        const int w = 1024, h = 768;
        const double gains[3] = {1.26, 1.0, 2.43}; // R, G, B
        const float wall[3] = {0.90f, 1.0f, 0.345f}, wood[3] = {0.62f, 0.45f, 0.12f};
        // Yellow paint in front of it, red and green clipped (a real photo's
        // exercise bike went white).
        const float yellow[3] = {1.25f, 1.25f, 0.25f};
        BayerFrame frame;
        frame.width = w;
        frame.height = h;
        frame.cfa = 0;
        frame.white = 1023;
        frame.black = {{64, 64, 64, 64}};
        frame.pixels.resize(std::size_t(w) * h);
        std::mt19937 random(5);
        std::normal_distribution<float> normal(0, 0.004f);
        auto level = [&](int x, int) { return 0.45f + 1.35f * x / w; };
        auto door = [&](int x, int y) { return x > 700 && x < 760 && y > 200; };
        auto paint = [&](int x, int y) { return x >= 400 && x < 440 && y >= 80 && y < 160; };
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int c = phaseChannel(0, (y & 1) * 2 + (x & 1));
                const float v = (paint(x, y) ? yellow[c] : (door(x, y) ? wood[c] : wall[c]) * level(x, y))
                        + normal(random);
                frame.pixels[std::size_t(y) * w + x] = uint16_t(std::max(0.0f, std::min(1023.0f, 64 + v * 959)));
            }
        FinishOptions options;
        options.cfa = 0;
        options.wbGains = {{gains[0], 1.0, 1.0, gains[2]}};
        options.targetGain = 0.45;
        options.localToneMapping = 0;
        options.relativeNoise = 0.01;
        const RgbImage image = finish(toPlanes(frame, 1.0), options, nullptr);
        dump(image, "blown_wall");
        auto at = [&](int x, int c) {
            double sum = 0;
            for (int y = 300; y < 500; ++y)
                for (int i = -4; i < 4; ++i) sum += image.rgb[(std::size_t(y) * w + x + i) * 3 + c];
            return sum / 1600;
        };
        const double redBlue = std::log(at(300, 0) / at(300, 2)), greenRed = std::log(at(300, 1) / at(300, 0));
        for (int x = 340; x <= 680; x += 20) {
            const double rb = std::log(at(x, 0) / at(x, 2)), gr = std::log(at(x, 1) / at(x, 0));
            qInfo("wall at %.2f of clip: R %.0f G %.0f B %.0f, R/B %+.3f, G/R %+.3f off", level(x, 0),
                  at(x, 0), at(x, 1), at(x, 2), rb - redBlue, gr - greenRed);
            if (at(x, 0) > 240) break; // the display's own limit
            QVERIFY(std::abs(rb - redBlue) < 0.08);
            QVERIFY(std::abs(gr - greenRed) < 0.05);
        }
        double painted[3] = {0, 0, 0};
        for (int y = 110; y < 130; ++y)
            for (int x = 410; x < 430; ++x)
                for (int c = 0; c < 3; ++c) painted[c] += image.rgb[(std::size_t(y) * w + x) * 3 + c] / 400.0;
        qInfo("yellow paint: R %.0f G %.0f B %.0f", painted[0], painted[1], painted[2]);
        QVERIFY2(painted[1] - painted[2] > 30, "yellow faded to white");
    }

    void endToEndBurstVisual()
    {
        // Low light: a 4x underexposed noisy burst of a real photo, with hand shake.
        const Scene scene = detailScene(1024, 768);
        QVERIFY(scene.width);
        const double s = 3e-3, o = 3e-4, exposure = 0.18;
        const int count = 8;
        std::vector<Planes> frames;
        for (int i = 0; i < count; ++i)
            frames.push_back(toPlanes(mosaicFrame(scene, 0, i * 6 - 20, (i % 3) * 8 - 8, exposure, s, o, 200 + i), 1.0));
        QElapsedTimer timer;
        timer.start();
        const std::vector<float> refGray = grayImage(frames[0]);
        std::vector<Alignment> alignments;
        for (int i = 1; i < count; ++i)
            alignments.push_back(align(refGray, grayImage(frames[i]), frames[0].width, frames[0].height));
        const qint64 alignMs = timer.restart();
        NoiseModel noise = estimateNoise(frames[0]);
        std::vector<const Planes *> pointers;
        for (const Planes &f : frames) pointers.push_back(&f);
        MergeStats mergeStats;
        const Planes merged = merge(pointers, alignments, noise, MergeOptions(), &mergeStats);
        const qint64 mergeMs = timer.restart();
        FinishOptions options = finishOptions(0);
        options.targetGain = 1.0 / exposure;
        options.relativeNoise = std::sqrt(noise.meanVariance(exposure * 0.18) / count) / (exposure * 0.18);
        const RgbImage image = finish(merged, options, nullptr);
        const qint64 finishMs = timer.elapsed();
        qInfo("1024x768 x%d: align %lld ms, merge %lld ms, finish %lld ms, rejection %.3f, relative noise %.3f",
              count, alignMs, mergeMs, finishMs, mergeStats.rejection, options.relativeNoise);
        dump(image, "lowlight_burst");
        FinishOptions single = options;
        single.relativeNoise *= std::sqrt(double(count));
        dump(finish(merge({&frames[0]}, {}, noise, MergeOptions(), nullptr), single, nullptr), "lowlight_single_enhanced");
        // What the current renderer would produce: no denoise, no tone mapping.
        FinishOptions legacy = finishOptions(0);
        legacy.localToneMapping = 0;
        legacy.sharpening = 0;
        legacy.chromaDenoise = 0;
        legacy.contrast = 0;
        legacy.saturation = 1;
        legacy.targetGain = 1.0 / exposure;
        Planes brightened = frames[0];
        brightened.clip = float(1.0 / exposure);
        for (auto &plane : brightened.phase) for (float &v : plane) v /= float(exposure);
        dump(finish(brightened, legacy, nullptr), "lowlight_single_plain");
        const Planes clean = toPlanes(mosaicFrame(scene, 0, -20, -8, exposure, 0, 0, 1), 1.0);
        FinishOptions cleanOptions = finishOptions(0);
        cleanOptions.targetGain = 1.0 / exposure;
        dump(finish(clean, cleanOptions, nullptr), "lowlight_ground_truth");
        QCOMPARE(image.width, 1024);
    }
};

QTEST_GUILESS_MAIN(RawPipelineTest)
#include "tst_rawpipeline.moc"
