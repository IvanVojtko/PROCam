// SPDX-FileCopyrightText: 2026 RAWfish Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// The gyroscope's readings of the last seconds, kept so that a burst can
// tell afterwards how far the picture moved while each of its frames was
// exposed: the frames that shook count less in the merge
// (RawPipeline::MergeOptions::frameBlur). No Qt.
#ifndef PROCAM_GYROTRACE_H
#define PROCAM_GYROTRACE_H

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <vector>

namespace GyroTrace {

// One reading: turning speed in radians per second about the two axes
// across the lens (x, y) and about the lens axis (z), at a time in
// nanoseconds on CLOCK_BOOTTIME (what Android stamps sensor events and,
// on most cameras, frames with).
struct Sample {
    int64_t ns = 0;
    double x = 0, y = 0, z = 0;
};

// What the picture did during one exposure.
struct Shake {
    // The length of the path the picture travelled, as the distance between
    // its two farthest points, in pixels; negative when the readings do not
    // cover the exposure.
    double blurPx = -1.0;
    // Where it ended relative to where it started, in pixels: from turning
    // about y and about x, and (at rollRadiusPx from the centre) about the
    // lens axis.
    double shiftX = 0, shiftY = 0, shiftRoll = 0;
    // Readings inside the exposure.
    int samples = 0;
};

inline int64_t clockNs(clockid_t clock)
{
    struct timespec now;
    if (clock_gettime(clock, &now) != 0) return 0;
    return int64_t(now.tv_sec) * 1000000000 + now.tv_nsec;
}

// A sensor's or a camera's time stamp on CLOCK_BOOTTIME, given both clocks
// read now: such stamps are on CLOCK_BOOTTIME or on CLOCK_MONOTONIC (the
// two differ by the time the phone slept), and lie at most maxAgeNs back.
// base: 'b' or 'm' for the clock found; 0 and a negative result when the
// stamp is on neither.
inline int64_t boottimeFromStamp(int64_t stampNs, int64_t bootNowNs, int64_t monoNowNs, int64_t maxAgeNs,
                                 char *base = nullptr)
{
    // A little into the future is allowed: the stamp may be the end of an
    // interval still being delivered.
    const int64_t ahead = 50000000;
    char found = 0;
    int64_t result = -1;
    if (stampNs > 0 && bootNowNs - stampNs >= -ahead && bootNowNs - stampNs <= maxAgeNs) {
        found = 'b';
        result = stampNs;
    } else if (stampNs > 0 && monoNowNs - stampNs >= -ahead && monoNowNs - stampNs <= maxAgeNs) {
        found = 'm';
        result = stampNs + (bootNowNs - monoNowNs);
    }
    if (base) *base = found;
    return result;
}

class Trace
{
public:
    // About 40 s at 100 readings per second.
    static constexpr std::size_t Capacity = 4096;
    // Readings further apart than this do not describe what happened in
    // between (the sensor paused).
    static constexpr int64_t MaxGapNs = 60000000;

    void clear() { m_samples.clear(); }
    std::size_t size() const { return m_samples.size(); }
    int64_t lastNs() const { return m_samples.empty() ? 0 : m_samples.back().ns; }

    void add(const Sample &sample)
    {
        // Out of order (a clock that jumped): start over rather than
        // integrate backwards.
        if (!m_samples.empty() && sample.ns <= m_samples.back().ns) {
            if (sample.ns == m_samples.back().ns) return;
            m_samples.clear();
        }
        if (m_samples.size() >= Capacity) m_samples.erase(m_samples.begin(), m_samples.begin() + Capacity / 4);
        m_samples.push_back(sample);
    }

    // The readings from fromNs to toNs, with one before and one after where
    // there are any.
    std::vector<Sample> slice(int64_t fromNs, int64_t toNs) const
    {
        std::vector<Sample> result;
        const std::size_t n = m_samples.size();
        std::size_t first = 0;
        while (first < n && m_samples[first].ns < fromNs) ++first;
        if (first > 0) --first;
        for (std::size_t i = first; i < n; ++i) {
            result.push_back(m_samples[i]);
            if (m_samples[i].ns > toNs) break;
        }
        return result;
    }

    // What the picture did between fromNs and toNs. focalPx: the focal
    // length in pixels (a turn of one radian moves the picture that far);
    // rollRadiusPx: how far from the centre turning about the lens axis is
    // judged.
    Shake shake(int64_t fromNs, int64_t toNs, double focalPx, double rollRadiusPx) const
    {
        Shake result;
        const std::vector<Sample> part = slice(fromNs, toNs);
        if (part.size() < 2 || !(toNs > fromNs) || part.front().ns > fromNs || part.back().ns < toNs) return result;
        for (std::size_t i = 1; i < part.size(); ++i) {
            if (part[i].ns - part[i - 1].ns > MaxGapNs) return result;
        }
        // The speed between two readings, in a straight line.
        auto at = [&part](int64_t ns) {
            std::size_t i = 1;
            while (i + 1 < part.size() && part[i].ns < ns) ++i;
            const Sample &a = part[i - 1], &b = part[i];
            const double t = b.ns > a.ns ? double(ns - a.ns) / double(b.ns - a.ns) : 0.0;
            Sample s;
            s.ns = ns;
            s.x = a.x + t * (b.x - a.x);
            s.y = a.y + t * (b.y - a.y);
            s.z = a.z + t * (b.z - a.z);
            return s;
        };
        std::vector<Sample> steps{at(fromNs)};
        for (const Sample &s : part) {
            if (s.ns > fromNs && s.ns < toNs) {
                steps.push_back(s);
                ++result.samples;
            }
        }
        steps.push_back(at(toNs));
        // The picture's position after each step.
        struct Point { double x, y, r; };
        std::vector<Point> path{{0.0, 0.0, 0.0}};
        for (std::size_t i = 1; i < steps.size(); ++i) {
            const double dt = double(steps[i].ns - steps[i - 1].ns) / 1e9;
            Point p = path.back();
            p.x += 0.5 * (steps[i].y + steps[i - 1].y) * dt * focalPx;
            p.y += 0.5 * (steps[i].x + steps[i - 1].x) * dt * focalPx;
            p.r += 0.5 * (steps[i].z + steps[i - 1].z) * dt * rollRadiusPx;
            path.push_back(p);
        }
        double extent = 0;
        for (std::size_t i = 0; i < path.size(); ++i) {
            for (std::size_t j = i + 1; j < path.size(); ++j) {
                const double dx = path[j].x - path[i].x, dy = path[j].y - path[i].y, dr = path[j].r - path[i].r;
                extent = std::max(extent, std::sqrt(dx * dx + dy * dy + dr * dr));
            }
        }
        result.blurPx = extent;
        result.shiftX = path.back().x;
        result.shiftY = path.back().y;
        result.shiftRoll = path.back().r;
        return result;
    }

private:
    std::vector<Sample> m_samples;
};

// The one trace of the running camera: written by the viewfinder's
// gyroscope readings, read when a burst is queued for merging (both on the
// main thread).
inline Trace &shared()
{
    static Trace trace;
    return trace;
}

} // namespace GyroTrace

#endif
