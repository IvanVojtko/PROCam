// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Panorama stitching: photos taken in one horizontal sweep (point and shoot,
// in any order: centre first, then left and right) joined into one picture
// in spherical (equirectangular) projection. Qt's QImage only; no OpenCV.
//
// What comes in: each photo (upright, as saved) with the direction it was
// taken in, from the phone's sensors (yaw from the gyroscope, pitch and roll
// from the accelerometer), and its focal length in pixels. The sensors are
// good to a few degrees; the photos are then aligned on their overlaps:
//
//  1. Every photo is projected onto the sphere at a small scale, and each
//     neighbour pair is matched (normalised cross-correlation of the
//     high-passed brightness) over a search window around where the sensors
//     put it: coarse at about 320 px tall, refined at about 720 px. The
//     shift found corrects the photo's yaw and pitch. Then, at the finer
//     scale, each photo's tilt (roll) is searched for too: the photo is
//     turned about its lens in small steps against its inner neighbour,
//     which the accelerometer's few tenths of a degree off would otherwise
//     leave as a slant across the seams; the first photo's tilt (the
//     horizon) stays as measured. A pair without enough detail to match (a
//     clear sky, a white wall) keeps the sensors' place and tilt.
//  2. Brightness and colour are evened out between the photos: one gain per
//     photo and channel, from the overlaps' means (least squares, kept near
//     1; Brown & Lowe's gain compensation).
//  3. The full-size panorama is drawn strip by strip with only the photos
//     under the strip in memory. Neighbours meet halfway between their
//     centres, blended over a narrow band, so moving things are not doubled
//     across the whole overlap.
//  4. The edges of a spherical panorama are wavy (each photo's top and
//     bottom bow towards the horizon at its sides). Each column is stretched
//     vertically about the horizon, by at most Options::maxStretch and
//     smoothly along the panorama, to fill in part of the waves, and the
//     result is cropped to the largest rectangle with picture everywhere.
//
// Conventions: yaw positive to the right, pitch positive up, roll positive
// with the phone turned clockwise (as its user sees it), all in radians.
#ifndef PROCAM_PANORAMASTITCH_H
#define PROCAM_PANORAMASTITCH_H

#include <QImage>
#include <QRect>
#include <QSize>
#include <QString>

#include <array>
#include <functional>
#include <vector>

namespace PanoramaStitch {

struct Pose {
    double yaw = 0, pitch = 0, roll = 0;
};

struct Frame {
    // The photo's size as it will be loaded (upright).
    QSize size;
    Pose pose;
    double focalPx = 0;
    // Order of capture in the sweep (0 the first photo, negative to its
    // left); only for the report.
    int index = 0;
};

struct Options {
    // How far the sensors' yaw and pitch may be off (radians).
    double searchYaw = 0.14;   // 8 degrees
    double searchPitch = 0.07; // 4 degrees
    // How far the accelerometer's roll may be off (radians); 0: not refined.
    double searchRoll = 0.087; // 5 degrees (a hand-held phone stopping after a turn: seen 3.5)
    // The best match's correlation below which a pair keeps the sensors'
    // place. Low: rooms give low correlations even when matched right
    // (near things shift between photos, a TV's picture changes), and a
    // right match turned down at the coarse scale cannot be found again at
    // the fine one; a pair with nothing to match stays well below.
    double minCorrelation = 0.15;
    // Vertical stretch allowed to fill the wavy edges (0.05: 5 %).
    double maxStretch = 0.05;
    // The panorama before cropping is scaled down beyond this many pixels,
    // and to at most JPEG's 65535 pixels a side.
    qint64 maxPixels = 150000000;
    // Worker threads; 0: the number of cores, at most 8.
    int threads = 0;
};

struct PairReport {
    int left = 0, right = 0;      // indexes (Frame::index) of the pair
    double correlation = -1;      // the match's NCC; -1 no overlap
    bool matched = false;         // the match moved the pair
    double shiftYaw = 0, shiftPitch = 0; // what it corrected (radians)
    double shiftRoll = 0;         // the outer photo's tilt corrected (radians)
};

struct Result {
    QImage image;
    QString error;
    std::vector<Pose> poses;      // refined, in the order of the frames given
    std::vector<std::array<double, 3>> gains; // per frame, RGB
    std::vector<PairReport> pairs;
    double focalPx = 0;           // the canvas's scale at the photos' size
    double outputScale = 1;       // panorama pixels per photo pixel
    QSize canvas;                 // before stretching and cropping
    QRect crop;                   // in the stretched canvas
    double stretchUp = 1, stretchDown = 1; // the largest applied
    double horizonRow = 0;        // in the cropped image
    double fieldOfViewDegrees = 0; // horizontal, of the result
    qint64 ms = 0;
};

// Loads photo i at the given size (scaled from its full size; the full size
// when equal to Frame::size), as RGB888 or RGB32. A null image fails the
// stitch.
using Loader = std::function<QImage(int index, const QSize &size)>;

// Stitches frames (at least two). progress (may be empty) is told the
// fraction done, from 0 to 1, from the calling thread.
Result stitch(const std::vector<Frame> &frames, const Loader &load, const Options &options,
              const std::function<void(double)> &progress = std::function<void(double)>());

// The world direction (x right, y down, z forward) of pixel (u, v) (centre
// of pixel i at i + 0.5) of a w x h photo with the given pose and focal
// length; and back (false behind the camera). For tests.
std::array<double, 3> pixelDirection(const Pose &pose, double focalPx, int w, int h, double u, double v);
bool directionPixel(const Pose &pose, double focalPx, int w, int h, const std::array<double, 3> &d,
                    double *u, double *v);

// Solves the gains of n images from their overlaps: means[k] the mean of
// image pairs[k].first and of pairs[k].second over their common pixels,
// counts[k] how many. Brown & Lowe (2007), sigma_N = 10 (in 0..255),
// sigma_g = 0.25. For tests.
std::vector<double> solveGains(int n, const std::vector<std::pair<int, int>> &pairs,
                               const std::vector<std::pair<double, double>> &means,
                               const std::vector<double> &counts);

}

#endif
