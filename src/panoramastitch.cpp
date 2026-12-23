// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
#include "panoramastitch.h"

#include <QElapsedTimer>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <mutex>
#include <thread>

namespace PanoramaStitch {

namespace {

using Vec3 = std::array<double, 3>;

struct Mat3 {
    double m[3][3];
};

Mat3 multiply(const Mat3 &a, const Mat3 &b)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
            r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j];
        }
    }
    return r;
}

Mat3 transposed(const Mat3 &a)
{
    Mat3 r;
    for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j)
            r.m[i][j] = a.m[j][i];
    }
    return r;
}

// Camera to world: camera x right, y down, z along the lens; world the same
// at yaw = pitch = roll = 0. Turned by roll about the lens, then pitch
// (up positive) about x, then yaw (right positive) about the vertical.
Mat3 rotation(const Pose &p)
{
    const double cy = std::cos(p.yaw), sy = std::sin(p.yaw);
    const double cp = std::cos(p.pitch), sp = std::sin(p.pitch);
    const double cr = std::cos(p.roll), sr = std::sin(p.roll);
    const Mat3 ry = {{{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}}};
    const Mat3 rx = {{{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}}};
    const Mat3 rz = {{{cr, -sr, 0}, {sr, cr, 0}, {0, 0, 1}}};
    return multiply(multiply(ry, rx), rz);
}

Vec3 times(const Mat3 &m, const Vec3 &v)
{
    return {m.m[0][0] * v[0] + m.m[0][1] * v[1] + m.m[0][2] * v[2],
            m.m[1][0] * v[0] + m.m[1][1] * v[1] + m.m[1][2] * v[2],
            m.m[2][0] * v[0] + m.m[2][1] * v[1] + m.m[2][2] * v[2]};
}

double wrapPi(double a)
{
    while (a > M_PI) a -= 2 * M_PI;
    while (a < -M_PI) a += 2 * M_PI;
    return a;
}

// The pose of a camera-to-world rotation (the inverse of rotation()).
Pose poseOf(const Mat3 &r)
{
    Pose p;
    p.pitch = std::asin(std::max(-1.0, std::min(1.0, -r.m[1][2])));
    p.yaw = std::atan2(r.m[0][2], r.m[2][2]);
    p.roll = std::atan2(r.m[1][0], r.m[1][1]);
    return p;
}

// poseOf, with the yaw unwrapped near `near`'s (a sweep may pass 180
// degrees, and is ordered by yaw).
Pose poseNear(const Mat3 &r, const Pose &near)
{
    Pose p = poseOf(r);
    p.yaw = near.yaw + wrapPi(p.yaw - near.yaw);
    return p;
}

// The world turned so that the direction at longitude `lon` moves by dLon
// along the horizon and by dLat up its meridian, without turning the
// picture there: a canvas shift found on an overlap made into a turn of the
// photo about the overlap's middle (a shift made into yaw and pitch about
// the photo's own centre would also tilt it at the overlap).
Mat3 shiftAt(double lon, double dLon, double dLat)
{
    const Mat3 lift = multiply(multiply(rotation({lon, 0, 0}), rotation({0, dLat, 0})), rotation({-lon, 0, 0}));
    return multiply(rotation({dLon, 0, 0}), lift);
}


int threadCount(const Options &options)
{
    if (options.threads > 0) return options.threads;
    return std::max(1, std::min(8, int(std::thread::hardware_concurrency())));
}

// body(begin, end) on [0, n) split across threads.
template <typename Body>
void parallelFor(int n, int threads, const Body &body)
{
    if (n <= 0) return;
    threads = std::max(1, std::min(threads, n));
    if (threads == 1) {
        body(0, n);
        return;
    }
    std::vector<std::thread> pool;
    for (int k = 1; k < threads; ++k) {
        pool.emplace_back([&, k] { body(int(qint64(n) * k / threads), int(qint64(n) * (k + 1) / threads)); });
    }
    body(0, int(qint64(n) / threads));
    for (std::thread &t : pool) t.join();
}

// The longitude and latitude a photo covers, from its border: longitude
// unwrapped around the photo's yaw (a sweep may pass 180 degrees).
struct Extent {
    double lonMin = 0, lonMax = 0, latMin = 0, latMax = 0;
};

Extent extentOf(const Frame &frame, const Pose &pose, double focal)
{
    const Mat3 r = rotation(pose);
    const int w = frame.size.width(), h = frame.size.height();
    Extent e;
    e.lonMin = e.latMin = std::numeric_limits<double>::max();
    e.lonMax = e.latMax = -std::numeric_limits<double>::max();
    const int steps = 64;
    auto visit = [&](double u, double v) {
        Vec3 c = {(u - w / 2.0) / focal, (v - h / 2.0) / focal, 1.0};
        const double n = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        c = {c[0] / n, c[1] / n, c[2] / n};
        const Vec3 d = times(r, c);
        const double lon = pose.yaw + wrapPi(std::atan2(d[0], d[2]) - pose.yaw);
        const double lat = std::asin(std::max(-1.0, std::min(1.0, -d[1])));
        e.lonMin = std::min(e.lonMin, lon);
        e.lonMax = std::max(e.lonMax, lon);
        e.latMin = std::min(e.latMin, lat);
        e.latMax = std::max(e.latMax, lat);
    };
    for (int i = 0; i <= steps; ++i) {
        const double t = double(i) / steps;
        visit(t * w, 0);
        visit(t * w, h);
        visit(0, t * h);
        visit(w, t * h);
    }
    return e;
}

// A photo projected onto the sphere at a small scale: canvas pixel (X, Y)
// has its centre at longitude (X + 0.5) / scale, latitude -(Y + 0.5) / scale.
struct Warp {
    int x0 = 0, y0 = 0, w = 0, h = 0;
    std::vector<float> value;   // high-passed brightness
    std::vector<uint8_t> mask;
    std::vector<float> rgb;     // colour (3 per pixel), when asked for
};

struct Gray {
    int w = 0, h = 0;
    std::vector<float> v;
    std::vector<float> rgb;
};

Gray grayOf(const QImage &source, bool colour)
{
    const QImage image = source.format() == QImage::Format_RGB888 ? source
                                                                 : source.convertToFormat(QImage::Format_RGB888);
    Gray g;
    g.w = image.width();
    g.h = image.height();
    g.v.resize(size_t(g.w) * g.h);
    if (colour) g.rgb.resize(size_t(g.w) * g.h * 3);
    for (int y = 0; y < g.h; ++y) {
        const uchar *line = image.constScanLine(y);
        for (int x = 0; x < g.w; ++x) {
            const float r = line[3 * x], gr = line[3 * x + 1], b = line[3 * x + 2];
            g.v[size_t(y) * g.w + x] = 0.299f * r + 0.587f * gr + 0.114f * b;
            if (colour) {
                float *c = &g.rgb[(size_t(y) * g.w + x) * 3];
                c[0] = r;
                c[1] = gr;
                c[2] = b;
            }
        }
    }
    return g;
}

// Subtracts a box blur of radius r (only over masked pixels).
void highPass(Warp *warp, int r)
{
    const int w = warp->w, h = warp->h;
    std::vector<double> sum(size_t(w + 1) * (h + 1), 0.0), count(size_t(w + 1) * (h + 1), 0.0);
    for (int y = 0; y < h; ++y) {
        double rowSum = 0, rowCount = 0;
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            if (warp->mask[i]) {
                rowSum += warp->value[i];
                rowCount += 1;
            }
            sum[size_t(y + 1) * (w + 1) + x + 1] = sum[size_t(y) * (w + 1) + x + 1] + rowSum;
            count[size_t(y + 1) * (w + 1) + x + 1] = count[size_t(y) * (w + 1) + x + 1] + rowCount;
        }
    }
    std::vector<float> out(warp->value.size(), 0.0f);
    for (int y = 0; y < h; ++y) {
        const int ya = std::max(0, y - r), yb = std::min(h, y + r + 1);
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            if (!warp->mask[i]) continue;
            const int xa = std::max(0, x - r), xb = std::min(w, x + r + 1);
            auto at = [&](const std::vector<double> &t, int yy, int xx) { return t[size_t(yy) * (w + 1) + xx]; };
            const double s = at(sum, yb, xb) - at(sum, ya, xb) - at(sum, yb, xa) + at(sum, ya, xa);
            const double n = at(count, yb, xb) - at(count, ya, xb) - at(count, yb, xa) + at(count, ya, xa);
            out[i] = n > 0 ? float(warp->value[i] - s / n) : 0.0f;
        }
    }
    warp->value.swap(out);
    // The blur is lopsided near the photo's edge: those pixels are left out.
    std::vector<uint8_t> eroded(warp->mask.size(), 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t i = size_t(y) * w + x;
            if (!warp->mask[i]) continue;
            const int xa = std::max(0, x - r), xb = std::min(w, x + r + 1);
            const int ya = std::max(0, y - r), yb = std::min(h, y + r + 1);
            const double n = count[size_t(yb) * (w + 1) + xb] - count[size_t(ya) * (w + 1) + xb]
                    - count[size_t(yb) * (w + 1) + xa] + count[size_t(ya) * (w + 1) + xa];
            eroded[i] = n >= double(2 * r + 1) * (2 * r + 1) - 0.5 ? 1 : 0;
        }
    }
    warp->mask.swap(eroded);
}

// Projects photo `gray` (the frame at `level` times its size) onto the
// sphere at scale `scale` (canvas pixels per radian), only canvas columns
// [columnMin, columnMax) of it when given.
Warp warpFrame(const Frame &frame, const Gray &gray, const Pose &pose, double focal, double level,
               double scale, int highPassRadius, bool colour, int threads,
               int columnMin = std::numeric_limits<int>::min(), int columnMax = std::numeric_limits<int>::max())
{
    Warp warp;
    const Extent e = extentOf(frame, pose, focal);
    warp.x0 = std::max(int(std::floor(e.lonMin * scale)) - 1, columnMin);
    warp.y0 = int(std::floor(-e.latMax * scale)) - 1;
    warp.w = std::max(1, std::min(int(std::ceil(e.lonMax * scale)) + 1, columnMax) - warp.x0);
    warp.h = int(std::ceil(-e.latMin * scale)) + 1 - warp.y0;
    warp.value.assign(size_t(warp.w) * warp.h, 0.0f);
    warp.mask.assign(size_t(warp.w) * warp.h, 0);
    if (colour) warp.rgb.assign(size_t(warp.w) * warp.h * 3, 0.0f);
    const Mat3 m = transposed(rotation(pose));
    const double f = focal * level;
    const double cx = gray.w / 2.0, cy = gray.h / 2.0;
    parallelFor(warp.h, threads, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const double lat = -(warp.y0 + y + 0.5) / scale;
            const double cl = std::cos(lat), sl = std::sin(lat);
            for (int x = 0; x < warp.w; ++x) {
                const double lon = (warp.x0 + x + 0.5) / scale;
                const Vec3 d = {cl * std::sin(lon), -sl, cl * std::cos(lon)};
                const Vec3 c = times(m, d);
                if (c[2] <= 1e-6) continue;
                const double u = cx + f * c[0] / c[2] - 0.5, v = cy + f * c[1] / c[2] - 0.5;
                if (u < 0 || v < 0 || u > gray.w - 1 || v > gray.h - 1) continue;
                const int iu = std::min(int(u), gray.w - 2), iv = std::min(int(v), gray.h - 2);
                const float fu = float(u - iu), fv = float(v - iv);
                const size_t i = size_t(iv) * gray.w + iu;
                const size_t o = size_t(y) * warp.w + x;
                const float a = gray.v[i], b = gray.v[i + 1], c2 = gray.v[i + gray.w], d2 = gray.v[i + gray.w + 1];
                warp.value[o] = (a + (b - a) * fu) * (1 - fv) + (c2 + (d2 - c2) * fu) * fv;
                warp.mask[o] = 1;
                if (colour) {
                    for (int k = 0; k < 3; ++k) {
                        const float ca = gray.rgb[i * 3 + k], cb = gray.rgb[(i + 1) * 3 + k];
                        const float cc = gray.rgb[(i + gray.w) * 3 + k], cd = gray.rgb[(i + gray.w + 1) * 3 + k];
                        warp.rgb[o * 3 + k] = (ca + (cb - ca) * fu) * (1 - fv) + (cc + (cd - cc) * fu) * fv;
                    }
                }
            }
        }
    });
    if (highPassRadius > 0) highPass(&warp, highPassRadius);
    return warp;
}

struct Score {
    double ncc = -1;
    qint64 count = 0;
};

// The correlation of a and b with b moved by (dx, dy) canvas pixels, over
// canvas columns [columnMin, columnMax).
Score correlate(const Warp &a, const Warp &b, int dx, int dy, qint64 minCount,
                int columnMin = std::numeric_limits<int>::min(), int columnMax = std::numeric_limits<int>::max())
{
    const int bx0 = b.x0 + dx, by0 = b.y0 + dy;
    const int x0 = std::max(std::max(a.x0, bx0), columnMin), x1 = std::min(std::min(a.x0 + a.w, bx0 + b.w), columnMax);
    const int y0 = std::max(a.y0, by0), y1 = std::min(a.y0 + a.h, by0 + b.h);
    Score score;
    if (x1 <= x0 || y1 <= y0) return score;
    double sa = 0, sb = 0, saa = 0, sbb = 0, sab = 0;
    qint64 n = 0;
    for (int y = y0; y < y1; ++y) {
        const size_t ra = size_t(y - a.y0) * a.w, rb = size_t(y - by0) * b.w;
        const float *va = a.value.data() + ra, *vb = b.value.data() + rb;
        const uint8_t *ma = a.mask.data() + ra, *mb = b.mask.data() + rb;
        for (int x = x0; x < x1; ++x) {
            const int ia = x - a.x0, ib = x - bx0;
            if (!(ma[ia] & mb[ib])) continue;
            const double p = va[ia], q = vb[ib];
            sa += p;
            sb += q;
            saa += p * p;
            sbb += q * q;
            sab += p * q;
            ++n;
        }
    }
    score.count = n;
    if (n < std::max<qint64>(minCount, 16)) return score;
    const double va = saa - sa * sa / n, vb = sbb - sb * sb / n;
    if (va <= 1e-9 * n || vb <= 1e-9 * n) return score;
    score.ncc = (sab - sa * sb / n) / std::sqrt(va * vb);
    return score;
}

struct Match {
    double ncc = -1;
    double dx = 0, dy = 0;
    qint64 count = 0;
};

// The peak's offset (-0.5 to 0.5 steps) of a parabola through three samples
// around the best, c.
double parabola(double l, double c, double r)
{
    const double d = l - 2 * c + r;
    if (!(d < 0)) return 0.0;
    return std::max(-0.5, std::min(0.5, 0.5 * (l - r) / d));
}

// The best shift of b against a within (cx +- rx, cy +- ry), with a
// parabola through the best and its neighbours for a fraction of a pixel.
Match bestShift(const Warp &a, const Warp &b, int cx, int cy, int rx, int ry, qint64 minCount, int threads,
                int columnMin = std::numeric_limits<int>::min(), int columnMax = std::numeric_limits<int>::max())
{
    const int nx = 2 * rx + 1, ny = 2 * ry + 1;
    std::vector<Score> scores(size_t(nx) * ny);
    parallelFor(nx * ny, threads, [&](int k0, int k1) {
        for (int k = k0; k < k1; ++k) {
            scores[size_t(k)] = correlate(a, b, cx - rx + k % nx, cy - ry + k / nx, minCount, columnMin, columnMax);
        }
    });
    Match best;
    int bi = -1;
    for (int k = 0; k < nx * ny; ++k) {
        if (scores[size_t(k)].ncc > best.ncc) {
            best.ncc = scores[size_t(k)].ncc;
            best.count = scores[size_t(k)].count;
            bi = k;
        }
    }
    if (bi < 0) return best;
    const int ix = bi % nx, iy = bi / nx;
    best.dx = cx - rx + ix;
    best.dy = cy - ry + iy;
    if (ix > 0 && ix < nx - 1) {
        const double l = scores[size_t(iy) * nx + ix - 1].ncc, r = scores[size_t(iy) * nx + ix + 1].ncc;
        if (l > -1 && r > -1) best.dx += parabola(l, best.ncc, r);
    }
    if (iy > 0 && iy < ny - 1) {
        const double t = scores[size_t(iy - 1) * nx + ix].ncc, d = scores[size_t(iy + 1) * nx + ix].ncc;
        if (t > -1 && d > -1) best.dy += parabola(t, best.ncc, d);
    }
    return best;
}

// The order of the frames from left to right, and the reference (the
// first photo, index 0, else the middle one) as a position in it.
void sweepOrder(const std::vector<Frame> &frames, const std::vector<Pose> &poses, std::vector<int> *order,
                int *reference)
{
    order->resize(frames.size());
    for (size_t i = 0; i < frames.size(); ++i) (*order)[i] = int(i);
    std::stable_sort(order->begin(), order->end(), [&](int a, int b) { return poses[size_t(a)].yaw < poses[size_t(b)].yaw; });
    *reference = int(order->size() / 2);
    for (size_t k = 0; k < order->size(); ++k) {
        if (frames[size_t((*order)[k])].index == 0) *reference = int(k);
    }
}

struct Level {
    double scale = 0;               // photo pixels to level pixels
    std::vector<Gray> grays;
};

struct PassResult {
    std::vector<Pose> poses;
    std::vector<PairReport> pairs;
    double score = 0;               // the matched pairs' NCC, weighted by overlap
};

// The longitude of the middle of two photos' overlap: halfway between
// their centres.
double overlapLongitude(const Pose &a, const Pose &b)
{
    return a.yaw + 0.5 * wrapPi(b.yaw - a.yaw);
}

// Matches neighbours outwards from the reference at one level: each photo
// is searched for around where its inner neighbour's correction puts it.
PassResult alignPass(const std::vector<Frame> &frames, const std::vector<Pose> &poses,
                     const std::vector<double> &focals, double canvasFocal, const Level &level,
                     double searchYaw, double searchPitch, int radius, const Options &options, int threads)
{
    const double scale = canvasFocal * level.scale;
    std::vector<Warp> warps(frames.size());
    for (size_t i = 0; i < frames.size(); ++i) {
        warps[i] = warpFrame(frames[i], level.grays[i], poses[i], focals[i], level.scale, scale, radius, false,
                             threads);
    }
    std::vector<int> order;
    int reference = 0;
    sweepOrder(frames, poses, &order, &reference);
    PassResult result;
    result.poses = poses;
    double weight = 0;
    const int rx = std::max(1, int(std::ceil(searchYaw * scale)));
    const int ry = std::max(1, int(std::ceil(searchPitch * scale)));
    auto step = [&](int inner, int outer) {
        const int a = order[size_t(inner)], b = order[size_t(outer)];
        // b is searched for against a where a was drawn (a's own correction
        // comes on top): around the sensors' angle between the two.
        const qint64 minCount = qint64(0.03 * double(warps[size_t(b)].w) * warps[size_t(b)].h);
        const Match m = bestShift(warps[size_t(a)], warps[size_t(b)], 0, 0, rx, ry, minCount, threads);
        PairReport report;
        report.left = frames[size_t(inner < outer ? a : b)].index;
        report.right = frames[size_t(inner < outer ? b : a)].index;
        report.correlation = m.ncc;
        double dx = 0, dy = 0;
        if (m.ncc >= options.minCorrelation) {
            dx = m.dx;
            dy = m.dy;
            report.matched = true;
            result.score += m.ncc * double(m.count);
            weight += double(m.count);
        }
        // b follows a's move (yaw and pitch: its tilt is its own, see
        // rollPass), then the pair's shift, as a turn about their overlap.
        // Not matched: where the sensors put it, relative to its neighbour.
        Pose start = poses[size_t(b)];
        start.yaw += result.poses[size_t(a)].yaw - poses[size_t(a)].yaw;
        start.pitch += result.poses[size_t(a)].pitch - poses[size_t(a)].pitch;
        result.poses[size_t(b)] = poseNear(multiply(shiftAt(overlapLongitude(result.poses[size_t(a)], start),
                                                            dx / scale, -dy / scale), rotation(start)), start);
        report.shiftYaw = dx / scale;
        report.shiftPitch = -dy / scale;
        result.pairs.push_back(report);
    };
    for (int k = reference; k + 1 < int(order.size()); ++k) step(k, k + 1);
    for (int k = reference; k - 1 >= 0; --k) step(k, k - 1);
    if (weight > 0) result.score /= weight;
    return result;
}

// A direction's longitude and latitude on the canvas.
void lonLat(const Vec3 &d, double *lon, double *lat)
{
    *lon = std::atan2(d[0], d[2]);
    *lat = std::asin(std::max(-1.0, std::min(1.0, -d[1])));
}

// The tilt (roll) of each photo against its inner neighbour, outwards from
// the reference (whose tilt stays: the accelerometer's horizon). A shift
// cannot take up a tilt: the overlap is a tall strip, and a photo turned
// about its lens by a degree is off by a few pixels sideways at the strip's
// top and bottom, in opposite directions. Each candidate tilt (searchRoll
// either way, in rollStep steps) is projected again and matched in a small
// window around where the turn moves the middle of the overlap; the best,
// to a fraction of a step, corrects the roll, and the shift found there
// the yaw and pitch (refined again by a fine pass after).
PassResult rollPass(const std::vector<Frame> &frames, const std::vector<Pose> &poses,
                    const std::vector<double> &focals, double canvasFocal, const Level &level,
                    const Options &options, int threads)
{
    const double scale = canvasFocal * level.scale;
    const int radius = 5;
    const double rollStep = 0.5 * M_PI / 180.0;
    const int steps = std::max(1, int(std::ceil(options.searchRoll / rollStep)));
    std::vector<int> order;
    int reference = 0;
    sweepOrder(frames, poses, &order, &reference);
    PassResult result;
    result.poses = poses;
    std::vector<Pose> &out = result.poses;
    auto warpAt = [&](int i, const Pose &pose) {
        return warpFrame(frames[size_t(i)], level.grays[size_t(i)], pose, focals[size_t(i)], level.scale, scale,
                         radius, false, threads);
    };
    std::vector<Warp> drawn(frames.size());
    drawn[size_t(order[size_t(reference)])] = warpAt(order[size_t(reference)], poses[size_t(order[size_t(reference)])]);
    double weight = 0;
    auto step = [&](int inner, int outer) {
        const int a = order[size_t(inner)], b = order[size_t(outer)];
        const Frame &fa = frames[size_t(a)], &fb = frames[size_t(b)];
        const int wb = fb.size.width(), hb = fb.size.height();
        // b first follows a's move, and is searched for around the tilt the
        // accelerometer measured for it (on its own, unlike the gyroscope's
        // yaw: a neighbour's tilt says nothing of it). `aligned`, b as the
        // passes before left it, is where its overlap with a is known to be.
        Pose aligned = poses[size_t(b)];
        aligned.yaw += out[size_t(a)].yaw - poses[size_t(a)].yaw;
        aligned.pitch += out[size_t(a)].pitch - poses[size_t(a)].pitch;
        Pose start = aligned;
        start.roll = fb.pose.roll;
        // The middle of the overlap: halfway between the two centres, as a
        // pixel of b.
        const Vec3 ca = pixelDirection(out[size_t(a)], focals[size_t(a)], fa.size.width(), fa.size.height(),
                                       fa.size.width() / 2.0, fa.size.height() / 2.0);
        const Vec3 cb = pixelDirection(aligned, focals[size_t(b)], wb, hb, wb / 2.0, hb / 2.0);
        Vec3 mid = {ca[0] + cb[0], ca[1] + cb[1], ca[2] + cb[2]};
        const double norm = std::sqrt(mid[0] * mid[0] + mid[1] * mid[1] + mid[2] * mid[2]);
        double midLon = 0, midLat = 0, mu = wb / 2.0, mv = hb / 2.0;
        if (norm > 1e-9) {
            mid = {mid[0] / norm, mid[1] / norm, mid[2] / norm};
            if (!directionPixel(aligned, focals[size_t(b)], wb, hb, mid, &mu, &mv)) {
                mu = wb / 2.0;
                mv = hb / 2.0;
            }
        }
        // Where the passes before put that pixel: each tilt tried is
        // searched for around keeping it there.
        lonLat(pixelDirection(aligned, focals[size_t(b)], wb, hb, mu, mv), &midLon, &midLat);
        const qint64 minCount = qint64(0.03 * double(drawn[size_t(a)].w) * drawn[size_t(a)].h);
        // b turned by `turn` (radians) and matched.
        auto turned = [&](double turn) {
            Pose pose = start;
            pose.roll += turn;
            return pose;
        };
        // Where turning b by `turn` puts the overlap's middle (canvas
        // pixels): it is searched for around moving it back, plus `bias`.
        auto predicted = [&](double turn, double *cx, double *cy) {
            double lon = 0, lat = 0;
            lonLat(pixelDirection(turned(turn), focals[size_t(b)], wb, hb, mu, mv), &lon, &lat);
            *cx = wrapPi(midLon - lon) * scale;
            *cy = -(midLat - lat) * scale;
        };
        double biasX = 0, biasY = 0;
        int window = 8;
        auto tryTurn = [&](double turn) {
            double cx = 0, cy = 0;
            predicted(turn, &cx, &cy);
            const int sx = int(std::lround(cx + biasX)), sy = int(std::lround(cy + biasY));
            // Only b's columns that can fall on a (shifted by up to the window).
            const Warp &wa = drawn[size_t(a)];
            const Warp wb = warpFrame(fb, level.grays[size_t(b)], turned(turn), focals[size_t(b)], level.scale,
                                      scale, radius, false, threads, wa.x0 - sx - window - 1,
                                      wa.x0 + wa.w - sx + window + 1);
            return bestShift(wa, wb, sx, sy, window, window, minCount, threads);
        };
        // The best of turns centre + k * step for k in [-steps, steps], to
        // a fraction of a step.
        auto search = [&](double centre, double stepSize, int steps, double *turn) {
            std::vector<Match> matches(size_t(2 * steps + 1));
            int best = 0;
            for (int k = 0; k <= 2 * steps; ++k) {
                matches[size_t(k)] = tryTurn(centre + (k - steps) * stepSize);
                if (matches[size_t(k)].ncc > matches[size_t(best)].ncc) best = k;
            }
            double offset = best - steps;
            if (best > 0 && best < 2 * steps && matches[size_t(best - 1)].ncc > -1
                    && matches[size_t(best + 1)].ncc > -1) {
                offset += parabola(matches[size_t(best - 1)].ncc, matches[size_t(best)].ncc,
                                   matches[size_t(best + 1)].ncc);
            }
            *turn = centre + offset * stepSize;
            return matches[size_t(best)];
        };
        // The peak of a parabola fitted (least squares) to the correlations
        // of 11 turns in tenths of the step either way of `centre`: the
        // correlation is broad at its peak and a little noisy (resampling),
        // so three points would wander.
        auto refine = [&](double centre) {
            const int n = 5;
            const double h = rollStep / 5;
            double s[5] = {0, 0, 0, 0, 0}, t[3] = {0, 0, 0};
            for (int k = -n; k <= n; ++k) {
                const double ncc = tryTurn(centre + k * h).ncc;
                if (!(ncc > -1)) continue;
                double p = 1;
                for (int e = 0; e < 5; ++e) {
                    s[e] += p;
                    if (e < 3) t[e] += p * ncc;
                    p *= k;
                }
            }
            // Normal equations for ncc = c0 + c1 k + c2 k^2.
            const double m[3][4] = {{s[0], s[1], s[2], t[0]}, {s[1], s[2], s[3], t[1]}, {s[2], s[3], s[4], t[2]}};
            auto det3 = [](double a, double b, double c, double d, double e, double f, double g, double hh, double i) {
                return a * (e * i - f * hh) - b * (d * i - f * g) + c * (d * hh - e * g);
            };
            const double d = det3(m[0][0], m[0][1], m[0][2], m[1][0], m[1][1], m[1][2], m[2][0], m[2][1], m[2][2]);
            if (std::fabs(d) < 1e-12) return centre;
            const double c1 = det3(m[0][0], m[0][3], m[0][2], m[1][0], m[1][3], m[1][2], m[2][0], m[2][3], m[2][2]) / d;
            const double c2 = det3(m[0][0], m[0][1], m[0][3], m[1][0], m[1][1], m[1][3], m[2][0], m[2][1], m[2][3]) / d;
            if (!(c2 < 0)) return centre;
            return centre + std::max(-double(n), std::min(double(n), -c1 / (2 * c2))) * h;
        };
        // The shift at the measured tilt, searched widely: a turn about the
        // overlap's middle hardly moves the middle, so every other turn is
        // searched for in a small window around it.
        {
            const Match first = tryTurn(0);
            if (first.ncc > -1) {
                double cx = 0, cy = 0;
                predicted(0, &cx, &cy);
                biasX = first.dx - cx;
                biasY = first.dy - cy;
            }
            window = 3;
        }
        double turn = 0;
        Match match = search(0, rollStep, steps, &turn);
        PairReport report;
        report.left = frames[size_t(inner < outer ? a : b)].index;
        report.right = frames[size_t(inner < outer ? b : a)].index;
        report.correlation = match.ncc;
        out[size_t(b)] = aligned;
        if (match.ncc >= options.minCorrelation) {
            // Then finer around the best, each turn searched for in a small
            // window around where the best was found, and the shift at the
            // turn found.
            double cx = 0, cy = 0;
            predicted(turn, &cx, &cy);
            biasX = match.dx - cx;
            biasY = match.dy - cy;
            window = 2;
            turn = refine(turn);
            match = tryTurn(turn);
            out[size_t(b)] = poseNear(multiply(shiftAt(midLon, match.dx / scale, -match.dy / scale),
                                               rotation(turned(turn))), start);
            report.matched = true;
            report.correlation = match.ncc;
            report.shiftYaw = match.dx / scale;
            report.shiftPitch = -match.dy / scale;
            report.shiftRoll = turn;
            result.score += match.ncc * double(match.count);
            weight += double(match.count);
        }
        drawn[size_t(b)] = warpAt(b, out[size_t(b)]);
        result.pairs.push_back(report);
    };
    for (int k = reference; k + 1 < int(order.size()); ++k) step(k, k + 1);
    for (int k = reference; k - 1 >= 0; --k) step(k, k - 1);
    if (weight > 0) result.score /= weight;
    return result;
}

double median(std::vector<double> values)
{
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

double smoothstep(double t)
{
    t = std::max(0.0, std::min(1.0, t));
    return t * t * (3 - 2 * t);
}

} // namespace

std::array<double, 3> pixelDirection(const Pose &pose, double focalPx, int w, int h, double u, double v)
{
    Vec3 c = {(u - w / 2.0) / focalPx, (v - h / 2.0) / focalPx, 1.0};
    const double n = std::sqrt(c[0] * c[0] + c[1] * c[1] + 1.0);
    c = {c[0] / n, c[1] / n, c[2] / n};
    return times(rotation(pose), c);
}

bool directionPixel(const Pose &pose, double focalPx, int w, int h, const std::array<double, 3> &d, double *u,
                    double *v)
{
    const Vec3 c = times(transposed(rotation(pose)), d);
    if (c[2] <= 1e-9) return false;
    *u = w / 2.0 + focalPx * c[0] / c[2];
    *v = h / 2.0 + focalPx * c[1] / c[2];
    return true;
}

std::vector<double> solveGains(int n, const std::vector<std::pair<int, int>> &pairs,
                               const std::vector<std::pair<double, double>> &means,
                               const std::vector<double> &counts)
{
    // sigma_g 0.25 rather than the paper's 0.1: photos rendered one by one differ in
    // white balance and tone, and should be evened out nearly fully.
    const double sigmaN2 = 10.0 * 10.0, sigmaG2 = 0.25 * 0.25;
    std::vector<std::vector<double>> a(size_t(n), std::vector<double>(size_t(n) + 1, 0.0));
    for (int i = 0; i < n; ++i) {
        // Every gain is held near 1 a little, also one without overlaps.
        a[size_t(i)][size_t(i)] += 1.0 / sigmaG2;
        a[size_t(i)][size_t(n)] += 1.0 / sigmaG2;
    }
    for (size_t k = 0; k < pairs.size(); ++k) {
        const int i = pairs[k].first, j = pairs[k].second;
        const double ii = means[k].first, ij = means[k].second, c = counts[k];
        if (i < 0 || j < 0 || i >= n || j >= n || !(c > 0)) continue;
        a[size_t(i)][size_t(i)] += c * ii * ii / sigmaN2 + c / sigmaG2;
        a[size_t(j)][size_t(j)] += c * ij * ij / sigmaN2 + c / sigmaG2;
        a[size_t(i)][size_t(j)] -= c * ii * ij / sigmaN2;
        a[size_t(j)][size_t(i)] -= c * ii * ij / sigmaN2;
        a[size_t(i)][size_t(n)] += c / sigmaG2;
        a[size_t(j)][size_t(n)] += c / sigmaG2;
    }
    // Gaussian elimination with partial pivoting.
    for (int col = 0; col < n; ++col) {
        int pivot = col;
        for (int r = col + 1; r < n; ++r) {
            if (std::fabs(a[size_t(r)][size_t(col)]) > std::fabs(a[size_t(pivot)][size_t(col)])) pivot = r;
        }
        std::swap(a[size_t(col)], a[size_t(pivot)]);
        const double p = a[size_t(col)][size_t(col)];
        if (std::fabs(p) < 1e-12) continue;
        for (int r = 0; r < n; ++r) {
            if (r == col) continue;
            const double f = a[size_t(r)][size_t(col)] / p;
            if (f == 0) continue;
            for (int c = col; c <= n; ++c) a[size_t(r)][size_t(c)] -= f * a[size_t(col)][size_t(c)];
        }
    }
    std::vector<double> gains(size_t(n), 1.0);
    for (int i = 0; i < n; ++i) {
        const double p = a[size_t(i)][size_t(i)];
        const double g = std::fabs(p) > 1e-12 ? a[size_t(i)][size_t(n)] / p : 1.0;
        gains[size_t(i)] = std::isfinite(g) ? std::max(0.5, std::min(2.0, g)) : 1.0;
    }
    return gains;
}

Result stitch(const std::vector<Frame> &frames, const Loader &load, const Options &options,
              const std::function<void(double)> &progress)
{
    QElapsedTimer timer;
    timer.start();
    Result result;
    auto report = [&](double fraction) {
        if (progress) progress(std::max(0.0, std::min(1.0, fraction)));
    };
    const int n = int(frames.size());
    if (n < 2) {
        result.error = QStringLiteral("A panorama needs at least two photos");
        return result;
    }
    for (const Frame &frame : frames) {
        if (frame.size.width() < 16 || frame.size.height() < 16 || !(frame.focalPx > 0)) {
            result.error = QStringLiteral("A panorama photo has no size or focal length");
            return result;
        }
    }
    const int threads = threadCount(options);
    std::vector<double> givenFocals;
    int tallest = 0;
    for (const Frame &frame : frames) {
        givenFocals.push_back(frame.focalPx);
        tallest = std::max(tallest, frame.size.height());
    }
    const double baseFocal = median(givenFocals);

    // --- Small copies of the photos for matching.
    auto loadLevel = [&](double scale, bool colour, Level *level) {
        level->scale = scale;
        level->grays.resize(size_t(n));
        for (int i = 0; i < n; ++i) {
            const QSize size(std::max(16, int(std::lround(frames[size_t(i)].size.width() * scale))),
                             std::max(16, int(std::lround(frames[size_t(i)].size.height() * scale))));
            const QImage image = load(i, size);
            if (image.isNull()) return false;
            level->grays[size_t(i)] = grayOf(image.size() == size ? image : image.scaled(size), colour);
        }
        return true;
    };
    Level coarse, fine;
    if (!loadLevel(std::min(1.0, 320.0 / tallest), true, &coarse)
            || !loadLevel(std::min(1.0, 720.0 / tallest), false, &fine)) {
        result.error = QStringLiteral("Could not read the panorama photos");
        return result;
    }
    report(0.08);

    std::vector<Pose> poses;
    std::vector<double> focals;
    for (const Frame &frame : frames) {
        poses.push_back(frame.pose);
        focals.push_back(frame.focalPx);
    }
    // The canvas's scale (pixels per radian) at the photos' size. (A focal
    // length a little off is not refined: the overlaps cannot tell it, as
    // each pair's shift takes it up and the panorama stays seamless, only
    // a little narrower or wider in degrees.)
    const double canvasFocal = baseFocal;

    // --- 1. Coarse: the sensors' error, within the search window.
    PassResult pass = alignPass(frames, poses, focals, canvasFocal, coarse, options.searchYaw,
                                options.searchPitch, 3, options, threads);
    poses = pass.poses;
    const std::vector<PairReport> coarsePairs = pass.pairs;
    report(0.15);

    // --- 2. Fine: the final places, to a fraction of a pixel, after each
    // photo's tilt.
    {
        std::vector<PairReport> pairs = coarsePairs;
        auto add = [&pairs](const std::vector<PairReport> &more) {
            for (size_t k = 0; k < pairs.size() && k < more.size(); ++k) {
                pairs[k].matched = pairs[k].matched || more[k].matched;
                pairs[k].correlation = more[k].correlation;
                pairs[k].shiftYaw += more[k].shiftYaw;
                pairs[k].shiftPitch += more[k].shiftPitch;
                pairs[k].shiftRoll += more[k].shiftRoll;
            }
        };
        const double search = 4.0 / (canvasFocal * fine.scale);
        pass = alignPass(frames, poses, focals, canvasFocal, fine, search, search, 5, options, threads);
        poses = pass.poses;
        add(pass.pairs);
        if (options.searchRoll > 0) {
            pass = rollPass(frames, poses, focals, canvasFocal, fine, options, threads);
            poses = pass.poses;
            add(pass.pairs);
            pass = alignPass(frames, poses, focals, canvasFocal, fine, search, search, 5, options, threads);
            poses = pass.poses;
            add(pass.pairs);
        }
        pass.pairs = pairs;
    }
    result.pairs = pass.pairs;
    result.poses = poses;
    result.focalPx = canvasFocal;
    report(0.3);

    // --- 3. Gains, from the colour of the overlaps at the coarse scale.
    std::vector<std::array<double, 3>> gains(size_t(n), {1.0, 1.0, 1.0});
    {
        const double scale = canvasFocal * coarse.scale;
        std::vector<Warp> warps(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            warps[size_t(i)] = warpFrame(frames[size_t(i)], coarse.grays[size_t(i)], poses[size_t(i)],
                                         focals[size_t(i)], coarse.scale, scale, 0, true, threads);
        }
        std::vector<int> order;
        int reference = 0;
        sweepOrder(frames, poses, &order, &reference);
        for (int channel = 0; channel < 3; ++channel) {
            std::vector<std::pair<int, int>> pairs;
            std::vector<std::pair<double, double>> means;
            std::vector<double> counts;
            for (size_t k = 0; k + 1 < order.size(); ++k) {
                const Warp &a = warps[size_t(order[k])], &b = warps[size_t(order[k + 1])];
                double sa = 0, sb = 0, c = 0;
                const int x0 = std::max(a.x0, b.x0), x1 = std::min(a.x0 + a.w, b.x0 + b.w);
                const int y0 = std::max(a.y0, b.y0), y1 = std::min(a.y0 + a.h, b.y0 + b.h);
                for (int y = y0; y < y1; ++y) {
                    for (int x = x0; x < x1; ++x) {
                        const size_t ia = size_t(y - a.y0) * a.w + (x - a.x0);
                        const size_t ib = size_t(y - b.y0) * b.w + (x - b.x0);
                        if (!a.mask[ia] || !b.mask[ib]) continue;
                        // Clipped and black pixels say nothing of the gain.
                        bool usable = true;
                        for (int q = 0; q < 3 && usable; ++q) {
                            const float pa = a.rgb[ia * 3 + q], pb = b.rgb[ib * 3 + q];
                            usable = pa > 4 && pa < 250 && pb > 4 && pb < 250;
                        }
                        if (!usable) continue;
                        sa += a.rgb[ia * 3 + channel];
                        sb += b.rgb[ib * 3 + channel];
                        c += 1;
                    }
                }
                if (c < 50) continue;
                pairs.push_back({order[k], order[k + 1]});
                means.push_back({sa / c, sb / c});
                // Counts at the coarse scale; the weight only balances
                // pairs against each other and against the prior.
                counts.push_back(std::min(c, 2000.0));
            }
            const std::vector<double> g = solveGains(n, pairs, means, counts);
            for (int i = 0; i < n; ++i) gains[size_t(i)][size_t(channel)] = g[size_t(i)];
        }
    }
    result.gains = gains;
    coarse = Level();
    fine = Level();

    // --- 4. The full panorama.
    std::vector<Extent> extents(static_cast<size_t>(n));
    double outScale = 1.0;
    int X0 = 0, Y0 = 0, W = 0, H = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        const double fc = canvasFocal * outScale;
        double lonMin = 1e9, lonMax = -1e9, latMin = 1e9, latMax = -1e9;
        for (int i = 0; i < n; ++i) {
            extents[size_t(i)] = extentOf(frames[size_t(i)], poses[size_t(i)], focals[size_t(i)]);
            lonMin = std::min(lonMin, extents[size_t(i)].lonMin);
            lonMax = std::max(lonMax, extents[size_t(i)].lonMax);
            latMin = std::min(latMin, extents[size_t(i)].latMin);
            latMax = std::max(latMax, extents[size_t(i)].latMax);
        }
        // Past a full turn (the last photos aimed a little outwards, or
        // tilted) both ends show the same: trimmed evenly to one turn, less
        // a pixel for the rounding outwards below.
        const double excess = lonMax - lonMin - (2 * M_PI - 2 / fc);
        if (excess > 0) {
            lonMin += excess / 2;
            lonMax -= excess / 2;
        }
        X0 = int(std::floor(lonMin * fc));
        Y0 = int(std::floor(-latMax * fc));
        W = int(std::ceil(lonMax * fc)) - X0;
        H = int(std::ceil(-latMin * fc)) - Y0;
        double shrink = 1.0;
        if (qint64(W) * H > options.maxPixels) shrink = std::sqrt(double(options.maxPixels) / (double(W) * H));
        if (W > 65000) shrink = std::min(shrink, 65000.0 / W);
        if (H > 65000) shrink = std::min(shrink, 65000.0 / H);
        if (shrink >= 0.999) break;
        outScale *= shrink * 0.995;
    }
    const double fc = canvasFocal * outScale;
    result.outputScale = outScale;
    result.canvas = QSize(W, H);
    QImage canvas(W, H, QImage::Format_RGB888);
    std::vector<uint8_t> covered(size_t(W) * H, 0);
    if (canvas.isNull() || W <= 0 || H <= 0) {
        result.error = QStringLiteral("Not enough memory for the panorama");
        return result;
    }

    std::vector<int> order;
    int reference = 0;
    sweepOrder(frames, poses, &order, &reference);
    // Where neighbours meet (canvas columns) and how wide they blend.
    std::vector<double> seam(static_cast<size_t>(n) - 1), band(size_t(n) - 1);
    for (int k = 0; k + 1 < n; ++k) {
        const int a = order[size_t(k)], b = order[size_t(k + 1)];
        seam[size_t(k)] = 0.5 * (poses[size_t(a)].yaw + poses[size_t(b)].yaw) * fc - X0;
        const double overlap = (extents[size_t(a)].lonMax - extents[size_t(b)].lonMin) * fc;
        const double frameWidth = frames[size_t(a)].size.width() * fc / focals[size_t(a)];
        band[size_t(k)] = std::max(4.0, std::min(0.2 * std::max(0.0, overlap), 0.06 * frameWidth));
    }
    std::vector<int> left(static_cast<size_t>(n)), right(static_cast<size_t>(n)); // canvas column range per frame
    std::vector<int> position(static_cast<size_t>(n));                 // place in the sweep order
    std::vector<Mat3> toCamera(static_cast<size_t>(n));
    for (int k = 0; k < n; ++k) position[size_t(order[size_t(k)])] = k;
    for (int i = 0; i < n; ++i) {
        left[size_t(i)] = std::max(0, int(std::floor(extents[size_t(i)].lonMin * fc)) - X0 - 1);
        right[size_t(i)] = std::min(W - 1, int(std::ceil(extents[size_t(i)].lonMax * fc)) - X0 + 1);
        toCamera[size_t(i)] = transposed(rotation(poses[size_t(i)]));
    }
    auto blendWeight = [&](int frame, double x) {
        const int k = position[size_t(frame)];
        double w = 1.0;
        if (k > 0) w *= smoothstep((x - (seam[size_t(k - 1)] - band[size_t(k - 1)])) / (2 * band[size_t(k - 1)]));
        if (k + 1 < n) w *= 1.0 - smoothstep((x - (seam[size_t(k)] - band[size_t(k)])) / (2 * band[size_t(k)]));
        return w;
    };

    std::vector<QImage> loaded(static_cast<size_t>(n));
    const int stripWidth = 256;
    for (int sx = 0; sx < W; sx += stripWidth) {
        const int ex = std::min(W, sx + stripWidth);
        std::vector<int> active;
        for (int i = 0; i < n; ++i) {
            if (right[size_t(i)] < sx) {
                loaded[size_t(i)] = QImage();
                continue;
            }
            if (left[size_t(i)] >= ex) continue;
            if (loaded[size_t(i)].isNull()) {
                QImage image = load(i, frames[size_t(i)].size);
                if (image.isNull()) {
                    result.error = QStringLiteral("Could not read a panorama photo");
                    return result;
                }
                if (image.format() != QImage::Format_RGB888) image = image.convertToFormat(QImage::Format_RGB888);
                if (image.size() != frames[size_t(i)].size) {
                    result.error = QStringLiteral("A panorama photo changed size");
                    return result;
                }
                loaded[size_t(i)] = image;
            }
            active.push_back(i);
        }
        if (active.empty()) continue;
        std::vector<double> sinLon(size_t(ex - sx)), cosLon(size_t(ex - sx));
        for (int x = sx; x < ex; ++x) {
            const double lon = (X0 + x + 0.5) / fc;
            sinLon[size_t(x - sx)] = std::sin(lon);
            cosLon[size_t(x - sx)] = std::cos(lon);
        }
        parallelFor(H, threads, [&](int y0, int y1) {
            std::vector<double> weights(active.size());
            std::vector<std::array<double, 3>> samples(active.size());
            std::vector<char> valid(active.size());
            for (int y = y0; y < y1; ++y) {
                const double lat = -(Y0 + y + 0.5) / fc;
                const double cl = std::cos(lat), sl = std::sin(lat);
                uchar *out = canvas.scanLine(y);
                uint8_t *mask = covered.data() + size_t(y) * W;
                for (int x = sx; x < ex; ++x) {
                    const Vec3 d = {cl * sinLon[size_t(x - sx)], -sl, cl * cosLon[size_t(x - sx)]};
                    double total = 0;
                    int validCount = 0;
                    for (size_t a = 0; a < active.size(); ++a) {
                        const int i = active[a];
                        valid[a] = 0;
                        if (x < left[size_t(i)] || x > right[size_t(i)]) continue;
                        const Vec3 c = times(toCamera[size_t(i)], d);
                        if (c[2] <= 1e-6) continue;
                        const QImage &image = loaded[size_t(i)];
                        const int w = image.width(), h = image.height();
                        const double f = focals[size_t(i)];
                        const double u = w / 2.0 + f * c[0] / c[2] - 0.5, v = h / 2.0 + f * c[1] / c[2] - 0.5;
                        if (u < 0 || v < 0 || u > w - 1 || v > h - 1) continue;
                        const int iu = std::min(int(u), w - 2), iv = std::min(int(v), h - 2);
                        const double fu = u - iu, fv = v - iv;
                        const uchar *r0 = image.constScanLine(iv) + 3 * iu;
                        const uchar *r1 = image.constScanLine(iv + 1) + 3 * iu;
                        for (int q = 0; q < 3; ++q) {
                            const double top = r0[q] + (r0[q + 3] - r0[q]) * fu;
                            const double bottom = r1[q] + (r1[q + 3] - r1[q]) * fu;
                            samples[a][size_t(q)] = (top + (bottom - top) * fv) * gains[size_t(i)][size_t(q)];
                        }
                        valid[a] = 1;
                        ++validCount;
                        weights[a] = blendWeight(i, x);
                        total += weights[a];
                    }
                    if (!validCount) continue;
                    if (total < 1e-6) {
                        // Past the seam, but its neighbour has no picture
                        // here (above or below it): whatever covers it.
                        for (size_t a = 0; a < active.size(); ++a) weights[a] = valid[a] ? 1.0 : 0.0;
                        total = validCount;
                    }
                    double rgb[3] = {0, 0, 0};
                    for (size_t a = 0; a < active.size(); ++a) {
                        if (!valid[a]) continue;
                        for (int q = 0; q < 3; ++q) rgb[q] += samples[a][size_t(q)] * weights[a];
                    }
                    for (int q = 0; q < 3; ++q)
                        out[3 * x + q] = uchar(std::max(0.0, std::min(255.0, rgb[q] / total + 0.5)));
                    mask[x] = 1;
                }
            }
        });
        report(0.3 + 0.6 * double(ex) / W);
    }
    loaded.clear();

    // --- 5. Stretch the wavy edges a little, then crop.
    std::vector<int> top(static_cast<size_t>(W), -1), bottom(static_cast<size_t>(W), -1);
    for (int y = 0; y < H; ++y) {
        const uint8_t *mask = covered.data() + size_t(y) * W;
        for (int x = 0; x < W; ++x) {
            if (!mask[x]) continue;
            if (top[size_t(x)] < 0) top[size_t(x)] = y;
            bottom[size_t(x)] = y;
        }
    }
    covered.clear();
    covered.shrink_to_fit();
    const double horizon = -Y0 - 0.5; // the row at latitude 0
    std::vector<double> up(static_cast<size_t>(W), 0.0), down(static_cast<size_t>(W), 0.0);
    double maxSpan = 0;
    int firstColumn = -1, lastColumn = -1;
    for (int x = 0; x < W; ++x) {
        if (top[size_t(x)] < 0) continue;
        up[size_t(x)] = horizon - top[size_t(x)];
        down[size_t(x)] = bottom[size_t(x)] - horizon;
        maxSpan = std::max(maxSpan, up[size_t(x)] + down[size_t(x)]);
        if (firstColumn < 0) firstColumn = x;
        lastColumn = x;
    }
    if (firstColumn < 0) {
        result.error = QStringLiteral("The panorama photos do not reach the horizon");
        return result;
    }
    const double m = std::max(0.0, options.maxStretch);
    const double frameWidth = frames[size_t(order[size_t(reference)])].size.width() * fc
            / focals[size_t(order[size_t(reference)])];
    // Smoothing along the panorama: half a window, in columns.
    const int half = std::max(1, int(0.25 * frameWidth));

    // A crop of columns [x0, x1]: how much each column is stretched above
    // and below the horizon, the rows kept, and the longest run of columns
    // with picture in all of them.
    struct Plan {
        std::vector<double> kUp, kDown;
        int rowTop = 0, rowBottom = -1, start = -1, length = 0;
        qint64 area() const { return qint64(length) * (rowBottom - rowTop + 1); }
    };
    auto plan = [&](int x0, int x1) {
        Plan p;
        std::vector<char> core(static_cast<size_t>(W), 0);
        double minUp = 1e18, maxUp = 0, minDown = 1e18, maxDown = 0;
        for (int x = x0; x <= x1; ++x) {
            if (top[size_t(x)] < 0 || up[size_t(x)] <= 1 || down[size_t(x)] <= 1
                    || up[size_t(x)] + down[size_t(x)] < 0.5 * maxSpan)
                continue;
            core[size_t(x)] = 1;
            minUp = std::min(minUp, up[size_t(x)]);
            maxUp = std::max(maxUp, up[size_t(x)]);
            minDown = std::min(minDown, down[size_t(x)]);
            maxDown = std::max(maxDown, down[size_t(x)]);
        }
        if (maxUp <= 0 || maxDown <= 0) return p;
        // Stretched by at most 1 + m, and only as far as the tallest column
        // reaches without stretching.
        const double targetUp = std::min(minUp * (1 + m), maxUp);
        const double targetDown = std::min(minDown * (1 + m), maxDown);
        auto stretchFor = [&](const std::vector<double> &extent, double target) {
            std::vector<double> k(static_cast<size_t>(W), std::numeric_limits<double>::quiet_NaN());
            for (int x = 0; x < W; ++x) {
                if (core[size_t(x)]) k[size_t(x)] = std::max(1.0, std::min(1 + m, target / extent[size_t(x)]));
            }
            // Columns outside the core take their nearest core neighbour's.
            double last = std::numeric_limits<double>::quiet_NaN();
            for (int x = 0; x < W; ++x) {
                if (core[size_t(x)]) last = k[size_t(x)];
                else k[size_t(x)] = last;
            }
            last = std::numeric_limits<double>::quiet_NaN();
            for (int x = W - 1; x >= 0; --x) {
                if (core[size_t(x)]) last = k[size_t(x)];
                else if (std::isnan(k[size_t(x)])) k[size_t(x)] = last;
            }
            // Smooth along the panorama without going below what any column
            // needs: the largest within a window (a sliding maximum), then
            // its mean over the same window (each column's need is in every
            // window it averages).
            std::vector<double> peak(static_cast<size_t>(W));
            std::vector<int> window; // indexes of decreasing values
            size_t head = 0;
            for (int x = 0; x < W + half; ++x) {
                if (x < W) {
                    while (window.size() > head && k[size_t(window.back())] <= k[size_t(x)]) window.pop_back();
                    window.push_back(x);
                }
                const int centre = x - half;
                if (centre < 0) continue;
                while (window[head] < centre - half) ++head;
                peak[size_t(centre)] = k[size_t(window[head])];
            }
            std::vector<double> prefix(static_cast<size_t>(W) + 1, 0.0);
            for (int x = 0; x < W; ++x) prefix[size_t(x) + 1] = prefix[size_t(x)] + peak[size_t(x)];
            for (int x = 0; x < W; ++x) {
                const int a = std::max(0, x - half), b = std::min(W - 1, x + half);
                k[size_t(x)] = std::max(1.0, std::min(1 + m, (prefix[size_t(b) + 1] - prefix[size_t(a)]) / (b - a + 1)));
            }
            return k;
        };
        p.kUp = stretchFor(up, targetUp);
        p.kDown = stretchFor(down, targetDown);
        p.rowTop = int(std::ceil(horizon - targetUp));
        p.rowBottom = int(std::floor(horizon + targetDown));
        auto sourceRow = [&](int x, double y) {
            return y < horizon ? horizon - (horizon - y) / p.kUp[size_t(x)]
                               : horizon + (y - horizon) / p.kDown[size_t(x)];
        };
        int runStart = -1;
        for (int x = x0; x <= x1 + 1; ++x) {
            const bool full = x <= x1 && top[size_t(x)] >= 0 && sourceRow(x, p.rowTop) >= top[size_t(x)] - 1e-6
                    && sourceRow(x, p.rowBottom) <= bottom[size_t(x)] + 1e-6;
            if (full && runStart < 0) runStart = x;
            if (!full && runStart >= 0) {
                if (x - runStart > p.length) {
                    p.length = x - runStart;
                    p.start = runStart;
                }
                runStart = -1;
            }
        }
        return p;
    };
    // The ends of the panorama: a photo's side edge, slanted a little by
    // the roll, covers only part of the columns there, which would set the
    // crop for the whole panorama. A little is cut off each end where that
    // keeps more picture.
    Plan best;
    for (double trim : {0.0, 0.01, 0.02, 0.04, 0.07, 0.1, 0.15}) {
        const int cut = int(trim * frameWidth);
        const int x0 = firstColumn + cut, x1 = lastColumn - cut;
        if (x1 - x0 < 16) break;
        Plan p = plan(x0, x1);
        if (p.rowBottom - p.rowTop >= 16 && p.length >= 16 && p.area() > best.area()) best = std::move(p);
    }
    if (best.length < 16 || best.rowBottom - best.rowTop < 16) {
        result.error = QStringLiteral("The panorama photos do not overlap");
        return result;
    }
    const std::vector<double> &kUp = best.kUp, &kDown = best.kDown;
    const int rowTop = best.rowTop, rowBottom = best.rowBottom;
    const int bestStart = best.start, bestLength = best.length;
    auto sourceRow = [&](int x, double y) {
        return y < horizon ? horizon - (horizon - y) / kUp[size_t(x)] : horizon + (y - horizon) / kDown[size_t(x)];
    };
    const int outW = bestLength, outH = rowBottom - rowTop + 1;
    QImage image(outW, outH, QImage::Format_RGB888);
    if (image.isNull()) {
        result.error = QStringLiteral("Not enough memory for the panorama");
        return result;
    }
    parallelFor(outH, threads, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            uchar *out = image.scanLine(y);
            for (int x = 0; x < outW; ++x) {
                const int cx = bestStart + x;
                double sy = sourceRow(cx, rowTop + y);
                sy = std::max(double(top[size_t(cx)]), std::min(double(bottom[size_t(cx)]), sy));
                const int r0 = std::min(int(sy), bottom[size_t(cx)]);
                const int r1 = std::min(r0 + 1, bottom[size_t(cx)]);
                const double t = sy - r0;
                const uchar *a = canvas.constScanLine(r0) + 3 * cx, *b = canvas.constScanLine(r1) + 3 * cx;
                for (int q = 0; q < 3; ++q) out[3 * x + q] = uchar(a[q] + (b[q] - a[q]) * t + 0.5);
            }
        }
    });
    for (int x = bestStart; x < bestStart + bestLength; ++x) {
        result.stretchUp = std::max(result.stretchUp, kUp[size_t(x)]);
        result.stretchDown = std::max(result.stretchDown, kDown[size_t(x)]);
    }
    result.crop = QRect(bestStart, rowTop, outW, outH);
    result.horizonRow = horizon - rowTop;
    result.fieldOfViewDegrees = outW / fc * 180.0 / M_PI;
    result.image = image;
    result.ms = timer.elapsed();
    report(1.0);
    return result;
}

}
