// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Panorama stitching on a synthetic sweep: a scene drawn on the sphere is
// photographed by a pinhole camera at known directions; the stitcher gets
// those directions with sensor-like errors and photos with different gains,
// and must find the true directions.
#include "../src/panoramastitch.h"
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <sys/resource.h>

using namespace PanoramaStitch;

static double degrees(double radians) { return radians * 180.0 / M_PI; }
static double radians(double degrees) { return degrees * M_PI / 180.0; }

// A scene with detail at every scale: blobs of colour on soft stripes. The
// sky (above 35 degrees) is flat, to test a pair without detail.
struct Scene {
    struct Blob { double lon, lat, size; double r, g, b; };
    std::vector<Blob> blobs;
    explicit Scene(unsigned seed)
    {
        std::mt19937 random(seed);
        std::uniform_real_distribution<double> lon(-M_PI, M_PI), lat(-0.9, 0.9), size(0.01, 0.08), c(20, 235);
        for (int i = 0; i < 900; ++i) blobs.push_back({lon(random), lat(random), size(random), c(random), c(random), c(random)});
    }
    void colour(double lon, double lat, double rgb[3]) const
    {
        rgb[0] = 120 + 40 * std::sin(7 * lon) * std::cos(5 * lat);
        rgb[1] = 110 + 35 * std::cos(11 * lon + 2 * lat);
        rgb[2] = 100 + 30 * std::sin(3 * lat - 4 * lon);
        for (const Blob &b : blobs) {
            double d = lon - b.lon;
            while (d > M_PI) d -= 2 * M_PI;
            while (d < -M_PI) d += 2 * M_PI;
            d *= std::cos(lat);
            const double e = lat - b.lat;
            const double r2 = d * d + e * e;
            if (r2 > 16 * b.size * b.size) continue;
            const double w = std::exp(-r2 / (2 * b.size * b.size));
            if (w < 1e-3) continue;
            rgb[0] += (b.r - rgb[0]) * w;
            rgb[1] += (b.g - rgb[1]) * w;
            rgb[2] += (b.b - rgb[2]) * w;
        }
    }
};

static QImage photograph(const Scene &scene, const Pose &pose, double focal, int w, int h,
                         const double gain[3], bool flatSky = false)
{
    QImage image(w, h, QImage::Format_RGB888);
    for (int y = 0; y < h; ++y) {
        uchar *line = image.scanLine(y);
        for (int x = 0; x < w; ++x) {
            const auto d = pixelDirection(pose, focal, w, h, x + 0.5, y + 0.5);
            const double lon = std::atan2(d[0], d[2]), lat = std::asin(-d[1]);
            double rgb[3];
            if (flatSky) {
                rgb[0] = 150; rgb[1] = 170; rgb[2] = 200;
            } else {
                scene.colour(lon, lat, rgb);
            }
            for (int q = 0; q < 3; ++q) line[3 * x + q] = uchar(std::max(0.0, std::min(255.0, rgb[q] * gain[q] + 0.5)));
        }
    }
    return image;
}

int main()
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    // Pixels and directions: a round trip, and the conventions (yaw right,
    // pitch up, roll clockwise).
    {
        const Pose pose = {radians(20), radians(-5), radians(3)};
        const auto d = pixelDirection(pose, 500, 300, 400, 123.4, 56.7);
        double u = 0, v = 0;
        assert(directionPixel(pose, 500, 300, 400, d, &u, &v));
        assert(std::fabs(u - 123.4) < 1e-9 && std::fabs(v - 56.7) < 1e-9);
        const auto right = pixelDirection({radians(30), 0, 0}, 500, 300, 400, 150, 200);
        assert(right[0] > 0.49 && right[0] < 0.51 && std::fabs(right[1]) < 1e-12);
        const auto upward = pixelDirection({0, radians(10), 0}, 500, 300, 400, 150, 200);
        assert(upward[1] < 0);
        // Turned clockwise, the camera's right edge looks down.
        const auto rolled = pixelDirection({0, 0, radians(10)}, 500, 300, 400, 300, 200);
        assert(rolled[1] > 0);
    }

    // Gains: one image 20 % brighter than its neighbours is brought back.
    {
        const std::vector<std::pair<int, int>> pairs = {{0, 1}, {1, 2}};
        const std::vector<std::pair<double, double>> means = {{100, 120}, {120, 100}};
        const std::vector<double> counts = {1000, 1000};
        const std::vector<double> g = solveGains(3, pairs, means, counts);
        assert(std::fabs(g[1] * 120 - g[0] * 100) < 3 && std::fabs(g[1] * 120 - g[2] * 100) < 3);
        assert(g[0] > 0.95 && g[2] > 0.95 && g[1] < 0.92);
    }

    // The sweep: centre first, then left and right, as ProCam takes it.
    const Scene scene(7);
    const int w = 360, h = 480;
    const double focal = 400; // about 48 x 62 degrees, a phone in portrait
    struct Shot { int index; double yaw, pitch, roll; double yawError, pitchError, rollError; double gain[3]; };
    const std::vector<Shot> shots = {
        {0, 0, 0.5, 0.3, 0, 0, 0, {1, 1, 1}},
        {1, 32, -0.8, -0.6, 3.5, 1.2, 1.5, {1.12, 1.05, 1.0}},
        {-1, -31, 1.0, 0.2, -2.5, -0.8, -1.2, {0.92, 0.95, 0.97}},
        {2, 63, 0.2, 0.4, 5.0, 1.5, -2.0, {1.0, 1.0, 1.08}},
        {-2, -64, -0.5, -0.4, -4.0, 0.6, 2.2, {1.05, 1.0, 1.0}},
    };
    std::vector<Frame> frames;
    std::vector<QImage> images;
    for (const Shot &s : shots) {
        const Pose truth = {radians(s.yaw), radians(s.pitch), radians(s.roll)};
        images.push_back(photograph(scene, truth, focal, w, h, s.gain));
        Frame frame;
        frame.size = QSize(w, h);
        frame.index = s.index;
        // The sensors are a few degrees off in yaw and pitch, a degree or
        // two in roll.
        frame.pose = {truth.yaw + radians(s.yawError), truth.pitch + radians(s.pitchError),
                      truth.roll + radians(s.rollError)};
        // The reference keeps its place: errors are relative to it.
        if (s.index == 0) frame.pose = truth;
        frame.focalPx = focal;
        frames.push_back(frame);
    }
    Loader loader = [&](int i, const QSize &size) {
        return size == images[size_t(i)].size() ? images[size_t(i)]
                                               : images[size_t(i)].scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    };
    Options options;
    double lastProgress = -1;
    bool monotonic = true;
    const Result result = stitch(frames, loader, options, [&](double p) {
        monotonic = monotonic && p >= lastProgress;
        lastProgress = p;
    });
    std::printf("stitched %dx%d in %lld ms, fov %.1f deg, stretch %.3f/%.3f\n", result.image.width(),
                result.image.height(), result.ms, result.fieldOfViewDegrees, result.stretchUp, result.stretchDown);
    assert(result.error.isEmpty());
    assert(!result.image.isNull());
    // PANORAMA_OUT=folder: the photos and the panorama, to look at.
    if (const char *out = std::getenv("PANORAMA_OUT")) {
        for (size_t i = 0; i < images.size(); ++i)
            images[i].save(QStringLiteral("%1/frame%2.png").arg(QString::fromLocal8Bit(out)).arg(shots[i].index));
        result.image.save(QStringLiteral("%1/panorama.png").arg(QString::fromLocal8Bit(out)));
    }
    assert(monotonic && std::fabs(lastProgress - 1.0) < 1e-9);
    double worstYaw = 0, worstPitch = 0, worstRoll = 0;
    for (size_t i = 0; i < shots.size(); ++i) {
        const double ey = degrees(result.poses[i].yaw) - shots[i].yaw;
        const double ep = degrees(result.poses[i].pitch) - shots[i].pitch;
        const double er = degrees(result.poses[i].roll) - shots[i].roll;
        std::printf("  frame %2d: yaw %+7.3f (error %+.3f)  pitch %+6.3f (error %+.3f)  roll %+6.3f (error %+.3f)"
                    "  gains %.3f %.3f %.3f\n",
                    shots[i].index, degrees(result.poses[i].yaw), ey, degrees(result.poses[i].pitch), ep,
                    degrees(result.poses[i].roll), er, result.gains[i][0], result.gains[i][1], result.gains[i][2]);
        worstRoll = std::max(worstRoll, std::fabs(er));
        worstYaw = std::max(worstYaw, std::fabs(ey));
        worstPitch = std::max(worstPitch, std::fabs(ep));
    }
    for (const PairReport &pair : result.pairs) {
        std::printf("  pair %2d|%2d: ncc %.3f matched %d roll %+.3f\n", pair.left, pair.right, pair.correlation,
                    pair.matched, degrees(pair.shiftRoll));
        assert(pair.matched && pair.correlation > 0.6);
    }
    // A pixel at this size is 0.14 degrees.
    assert(worstYaw < 0.25);
    assert(worstPitch < 0.35);
    // The tilts: up to 2.2 degrees off, put right to within a tenth.
    std::printf("  worst errors: yaw %.3f pitch %.3f roll %.3f deg\n", worstYaw, worstPitch, worstRoll);
    assert(worstRoll < 0.1);
    // Gains: each photo's applied gain times its own undoes it, up to a
    // common factor (the solve keeps them near 1, not at the truth).
    for (int q = 0; q < 3; ++q) {
        const double reference = result.gains[0][size_t(q)] * shots[0].gain[q];
        for (size_t i = 1; i < shots.size(); ++i) {
            const double relative = result.gains[i][size_t(q)] * shots[i].gain[q] / reference;
            assert(std::fabs(relative - 1.0) < 0.04);
        }
    }
    // About 127 + 48 degrees across before cropping; some of each end's
    // curved edge is cropped.
    assert(result.fieldOfViewDegrees > 150 && result.fieldOfViewDegrees < 176);
    assert(result.stretchUp <= 1.05 + 1e-9 && result.stretchDown <= 1.05 + 1e-9);
    assert(result.stretchUp > 1.0 || result.stretchDown > 1.0);
    // Picture everywhere: no black left by the crop.
    for (int y = 0; y < result.image.height(); ++y) {
        const uchar *line = result.image.constScanLine(y);
        for (int x = 0; x < result.image.width(); ++x) assert(line[3 * x] + line[3 * x + 1] + line[3 * x + 2] > 15);
    }
    // The horizon stays level: the horizon row is about the middle (the
    // photos were taken level), and the panorama is wider than tall.
    assert(result.horizonRow > 0.35 * result.image.height() && result.horizonRow < 0.65 * result.image.height());
    assert(result.image.width() > 2 * result.image.height());
    // The panorama matches the scene: compare a band around the horizon
    // with the scene drawn directly (gains up to the common factor).
    {
        const double fc = result.focalPx * result.outputScale;
        double error = 0;
        int count = 0;
        // Longitude of column x: (x - x0) / fc; find x0 by matching a row.
        const int y = int(result.horizonRow);
        double bestError = 1e18, bestX0 = 0;
        for (double x0 = 0; x0 < result.image.width(); x0 += 0.5) {
            double e = 0;
            int c = 0;
            for (int x = 0; x < result.image.width(); x += 7) {
                double rgb[3];
                scene.colour((x + 0.5 - x0) / fc, 0, rgb);
                const uchar *p = result.image.constScanLine(y) + 3 * x;
                e += std::fabs(p[1] - rgb[1]);
                ++c;
            }
            if (e / c < bestError) {
                bestError = e / c;
                bestX0 = x0;
            }
        }
        for (int yy = 0; yy < result.image.height(); yy += 5) {
            const double lat = (result.horizonRow - yy - 0.5) / fc;
            if (std::fabs(lat) > radians(18)) continue; // stretched further out
            for (int x = 0; x < result.image.width(); x += 5) {
                double rgb[3];
                scene.colour((x + 0.5 - bestX0) / fc, lat, rgb);
                const uchar *p = result.image.constScanLine(yy) + 3 * x;
                error += std::fabs(p[1] - rgb[1] * shots[0].gain[1] * result.gains[0][1]);
                ++count;
            }
        }
        error /= count;
        std::printf("  mean difference from the scene near the horizon: %.2f\n", error);
        assert(error < 6.0);
    }

    // A focal length 2 % off: still seamless (each pair's shift takes it
    // up), the panorama only a little narrower in degrees.
    {
        std::vector<Frame> off = frames;
        for (Frame &frame : off) frame.focalPx = focal * 1.02;
        const Result r = stitch(off, loader, options);
        assert(r.error.isEmpty());
        for (const PairReport &pair : r.pairs) assert(pair.matched && pair.correlation > 0.9);
        for (size_t i = 0; i < shots.size(); ++i) assert(std::fabs(degrees(r.poses[i].yaw) - shots[i].yaw) < 2.0);
    }

    // A pair with nothing to match keeps the sensors' place.
    {
        const double one[3] = {1, 1, 1};
        std::vector<QImage> flat = {photograph(scene, {0, 0, 0}, focal, w, h, one),
                                    photograph(scene, {radians(32), 0, 0}, focal, w, h, one, true)};
        std::vector<Frame> two(2);
        two[0].size = two[1].size = QSize(w, h);
        two[0].focalPx = two[1].focalPx = focal;
        two[0].index = 0;
        two[1].index = 1;
        two[1].pose = {radians(33), 0, 0};
        const Result r = stitch(two, [&](int i, const QSize &size) {
            return flat[size_t(i)].scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        }, options);
        assert(r.error.isEmpty());
        assert(r.pairs.size() == 1 && !r.pairs[0].matched);
        assert(std::fabs(degrees(r.poses[1].yaw) - 33) < 1e-6);
        assert(std::fabs(r.poses[1].roll) < 1e-12 && r.pairs[0].shiftRoll == 0);
    }

    // As full a turn as is offered (PanoramaMath.targets: 1/3 overlap of a
    // 50 degree field, ten photos, 350 degrees), its end photos tilted and
    // aimed outwards within the tolerances: together they pass a full turn.
    // The ends that show the same are trimmed, not the panorama refused.
    {
        const double one[3] = {1, 1, 1};
        const double wide = 0.5 * w / std::tan(radians(25)), step = 50.0 * 2 / 3;
        std::vector<QImage> ring;
        std::vector<Frame> turn;
        for (int i = -4; i <= 5; ++i) {
            const double outwards = i == -4 ? -1 : i == 5 ? 1 : 0;
            const Pose pose = {radians(i * step + 3 * outwards), 0, radians(5 * outwards)};
            ring.push_back(photograph(scene, pose, wide, w, h, one));
            Frame frame;
            frame.size = QSize(w, h);
            frame.focalPx = wide;
            frame.index = i;
            frame.pose = pose;
            turn.push_back(frame);
        }
        const Result r = stitch(turn, [&](int i, const QSize &size) {
            return ring[size_t(i)].scaled(size, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        }, options);
        std::printf("full turn: %dx%d of canvas %d, fov %.1f deg %s\n", r.image.width(), r.image.height(),
                    r.canvas.width(), r.fieldOfViewDegrees, qPrintable(r.error));
        assert(r.error.isEmpty() && !r.image.isNull());
        assert(r.fieldOfViewDegrees > 345 && r.fieldOfViewDegrees <= 360);
        for (const PairReport &pair : r.pairs) assert(pair.matched);
        // Picture everywhere, to the trimmed ends.
        for (int y = 0; y < r.image.height(); ++y) {
            const uchar *line = r.image.constScanLine(y);
            for (int x = 0; x < r.image.width(); ++x)
                assert(line[3 * x] + line[3 * x + 1] + line[3 * x + 2] > 15);
        }
    }

    // PANORAMA_BENCH=1: the sweep at the size of a phone's photos (the
    // photos enlarged 8 times), for the time and memory it takes.
    if (std::getenv("PANORAMA_BENCH")) {
        const int scale = 8;
        std::vector<QImage> large;
        for (const QImage &image : images) large.push_back(image.scaled(image.size() * scale, Qt::IgnoreAspectRatio,
                                                                        Qt::SmoothTransformation));
        std::vector<Frame> big = frames;
        for (Frame &frame : big) {
            frame.size = frame.size * scale;
            frame.focalPx *= scale;
        }
        const Result r = stitch(big, [&](int i, const QSize &size) {
            return size == large[size_t(i)].size() ? large[size_t(i)] : large[size_t(i)].scaled(size);
        }, options);
        struct rusage usage;
        getrusage(RUSAGE_SELF, &usage);
        std::printf("bench: %dx%d photos -> %dx%d in %lld ms, peak memory %ld MB\n", big[0].size.width(),
                    big[0].size.height(), r.image.width(), r.image.height(), r.ms, usage.ru_maxrss / 1024);
        assert(r.error.isEmpty());
    }

    // Too few photos.
    {
        const Result r = stitch(std::vector<Frame>(1), loader, options);
        assert(!r.error.isEmpty() && r.image.isNull());
    }
    std::printf("panoramastitch: all tests passed\n");
    return 0;
}
