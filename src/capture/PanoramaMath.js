// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
//
// Panorama mode's arithmetic (PanoramaSession.qml): the phone's level from
// the accelerometer, its turn from the gyroscope, and where the next photos
// are to be taken. Angles in degrees: yaw positive to the right, pitch
// positive with the camera tilted up, roll positive with the phone turned
// clockwise (as its user sees it). Tested by tests/panorama.js.
.pragma library

// The share of each photo its neighbour sees again, chosen with the overlap
// button (Settings.global.panoramaOverlap holds its label). A third is plenty
// for open landscapes; nearby subjects (rooms) shift between photos and
// want more for seams that do not show.
var Overlaps = [ { "label": "1/3", "value": 1 / 3 },
                 { "label": "1/2", "value": 1 / 2 },
                 { "label": "2/3", "value": 2 / 3 } ]
var Overlap = Overlaps[0].value

function _overlapIndex(label)
{
    for (var i = 0; i < Overlaps.length; ++i) {
        if (Overlaps[i].label === label) return i
    }
    return 0 // anything unknown is the default third
}

// An overlap button label as shown, and its share.
function overlapLabel(label) { return Overlaps[_overlapIndex(label)].label }
function overlapValue(label) { return Overlaps[_overlapIndex(label)].value }
// The overlap button's icon: panorama-overlap-1-3.svg for 1/3.
function overlapIcon(label) { return "panorama-overlap-" + overlapLabel(label).replace("/", "-") + ".svg" }

// The overlap after label, as the button cycles: 1/3, 1/2, 2/3, 1/3...
function nextOverlap(label)
{
    return Overlaps[(_overlapIndex(label) + 1) % Overlaps.length].label
}
// The phone must be upright within this (roll, degrees) to shoot...
var LevelTolerance = 5
// ...and the camera level within this (pitch): tighter, as the dots are on
// the horizon, so a first photo taken tilted makes for a long pull back up
// to the next ones...
var PitchTolerance = 2.5
// ...and once level, counts as level until this share of the tolerance
// further off, so a hand near the limit does not flicker between level and
// not (1.5 degrees of roll, 0.75 of pitch).
var LevelHysteresis = 0.3
// A target is reached with the dot's centre within this many degrees of
// the ring's (yaw and pitch together); the ring is drawn so that this is
// the dot lying wholly inside it. The stitcher aligns the photos on their
// overlaps, so the aim need not be exact.
var AimTolerance = 3
// The phone counts as held still below this turning speed (degrees/s).
var SteadySpeed = 4
// How long it must be aimed and still before the photo is taken (ms).
var SteadyMs = 300
// A phone's main camera, when the camera does not say (degrees across the
// long and short sides of the sensor).
var DefaultFieldOfView = { "long": 65, "short": 50 }
// Room left so that the two ends of a full turn hardly overlap (the
// stitcher does not join them; what they both show it trims).
var FullTurnMargin = 5

function clamp(value, low, high) { return Math.max(low, Math.min(high, value)) }

function wrap180(angle)
{
    var a = angle % 360
    if (a > 180) a -= 360
    if (a <= -180) a += 360
    return a
}

// The accelerometer reads the reaction to gravity ("up") in the phone's
// frame: x right, y up, z out of the screen. RAWfish-ir's level
// (LevelSensor.qml, sign checked on the Jolla Phone 2).
function roll(ax, ay, az)
{
    return -Math.atan2(ax, ay) * 180 / Math.PI
}

function pitch(ax, ay, az)
{
    // The screen facing down a little means the camera looks up.
    return -Math.atan2(az, Math.sqrt(ax * ax + ay * ay)) * 180 / Math.PI
}

// Turning speed to the right (degrees/s) about the vertical, from the
// gyroscope (degrees/s about the phone's axes, counter-clockwise positive)
// and the accelerometer's "up": so it stays right with the phone tilted.
function yawRate(gx, gy, gz, ax, ay, az)
{
    var n = Math.sqrt(ax * ax + ay * ay + az * az)
    if (!(n > 0)) return -gy
    return -(gx * ax + gy * ay + gz * az) / n
}

// How long the turn is remembered (microseconds): a photo's exposure time
// is known once it is saved, seconds later.
var HistoryUs = 12000000
// Readings further apart than this (microseconds) say nothing of what
// happened between them (the turn is not counted over such a gap).
var HistoryGapUs = 100000

// The value at time `at` from readings at increasing `times` (the same
// clock), in a straight line between the two around it; NaN outside them
// or across a gap.
function valueAt(times, values, at)
{
    var n = times.length
    if (n === 0 || !(at >= times[0]) || !(at <= times[n - 1])) return NaN
    var high = n - 1
    while (high > 0 && times[high - 1] >= at) --high
    if (high === 0) return values[0]
    var low = high - 1
    var span = times[high] - times[low]
    if (span > HistoryGapUs) return NaN
    return span > 0 ? values[low] + (values[high] - values[low]) * (at - times[low]) / span : values[high]
}

// Low-pass filter step for angles (wraps at 180 degrees).
function smoothAngle(previous, value, alpha)
{
    return wrap180(previous + alpha * wrap180(value - previous))
}

// The angle between neighbouring photos: the photo's width (the sensor's
// short side, in portrait) less the overlap.
function stepAngle(fieldShort, overlap)
{
    var field = fieldShort > 5 && fieldShort < 170 ? fieldShort : DefaultFieldOfView["short"]
    return field * (1 - clamp(overlap, 0, 0.9))
}

// Whether the phone is held upright and level, and if not, which way to
// turn it: rotate "cw"/"ccw" (roll), tilt "up"/"down" (pitch). wasLevel:
// the previous answer; a level phone stays level up to LevelHysteresis
// further. rollTolerance and pitchTolerance default to LevelTolerance and
// PitchTolerance.
function level(rollDegrees, pitchDegrees, wasLevel, rollTolerance, pitchTolerance)
{
    var r = rollTolerance > 0 ? rollTolerance : LevelTolerance
    var p = pitchTolerance > 0 ? pitchTolerance : PitchTolerance
    var grow = wasLevel ? 1 + LevelHysteresis : 1
    var isLevel = Math.abs(rollDegrees) <= r * grow && Math.abs(pitchDegrees) <= p * grow
    return {
        "level": isLevel,
        "rotate": isLevel ? "" : rollDegrees > r ? "ccw" : rollDegrees < -r ? "cw" : "",
        "tilt": isLevel ? "" : pitchDegrees > p ? "down" : pitchDegrees < -p ? "up" : ""
    }
}

// The exposure to lock from the one a photo was taken with, within the
// camera's manual limits (ExposureMath.limits): what the sensitivity cannot
// give the time does. Null when there is none to lock.
function lockedExposure(iso, timeNs, limits)
{
    if (!(iso > 0) || !(timeNs > 0) || !(limits.isoMax > 0) || !(limits.timeMax > 0)) return null
    var i = Math.round(clamp(iso, limits.isoMin, limits.isoMax))
    var time = iso === i ? timeNs : timeNs * iso / i
    return { "iso": i, "timeNs": Math.round(clamp(time, limits.timeMin, limits.timeMax)) }
}

// The next photos: one step left of the leftmost taken and one right of the
// rightmost, as { index, yaw }, or null once a full turn would be covered.
function targets(minIndex, maxIndex, step, fieldShort)
{
    var field = fieldShort > 5 && fieldShort < 170 ? fieldShort : DefaultFieldOfView["short"]
    var covered = (maxIndex - minIndex) * step + field
    var more = covered + step <= 360 - FullTurnMargin
    return {
        "left": more ? { "index": minIndex - 1, "yaw": (minIndex - 1) * step } : null,
        "right": more ? { "index": maxIndex + 1, "yaw": (maxIndex + 1) * step } : null
    }
}

// Aimed at targetYaw (a dot on the horizon): the dot's centre within
// AimTolerance of the ring's. (Level is checked on its own.)
function aimed(yaw, pitchDegrees, targetYaw)
{
    var dx = wrap180(yaw - targetYaw)
    return Math.sqrt(dx * dx + pitchDegrees * pitchDegrees) <= AimTolerance
}

// Where a target (on the horizon, at targetYaw) shows in the viewfinder,
// relative to its centre, in pixels (pixelsPerDegree across the
// viewfinder): right of centre when it is to the right, below when the
// camera looks up.
function targetOffset(yaw, pitchDegrees, targetYaw, pixelsPerDegree)
{
    return { "x": wrap180(targetYaw - yaw) * pixelsPerDegree, "y": pitchDegrees * pixelsPerDegree }
}

// The photo's file name in the session folder: frame_0 the first, frame_l2
// the second to its left, frame_r1 the first to its right.
function frameName(index)
{
    return "frame_" + (index < 0 ? "l" + (-index) : index > 0 ? "r" + index : "0") + ".jpg"
}
