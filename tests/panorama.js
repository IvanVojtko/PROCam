// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause
// Panorama mode's arithmetic: node tests/panorama.js (no Qt build).
const assert = require('assert'), fs = require('fs'), vm = require('vm'), path = require('path');
const base = path.join(__dirname, '../src/capture/');
const math = {};
vm.createContext(math);
vm.runInContext(fs.readFileSync(base + 'PanoramaMath.js', 'utf8').replace(/^\.pragma library$/m, ''), math);
const close = (a, b, t = 1e-6) => assert(Math.abs(a - b) < t, `${a} != ${b}`);
const g = 9.81, rad = Math.PI / 180;

// Level: upright is 0, turned clockwise (as its user sees it) is positive
// roll (RAWfish-ir's sign), the camera tilted up is positive pitch.
close(math.roll(0, g, 0), 0);
close(math.pitch(0, g, 0), 0);
close(math.roll(-g * Math.sin(10 * rad), g * Math.cos(10 * rad), 0), 10);
close(math.pitch(0, g * Math.cos(5 * rad), -g * Math.sin(5 * rad)), 5);
// Lying on its back (screen up), the camera looks straight down.
close(math.pitch(0, 0, g), -90);

// Turning right about the vertical: the gyroscope turns negatively about the
// phone's y axis when upright, and the yaw rate must not care about a tilt.
close(math.yawRate(0, -20, 0, 0, g, 0), 20);
const t = 4 * rad;
close(math.yawRate(0, -20 * Math.cos(t), 20 * Math.sin(t), 0, g * Math.cos(t), -g * Math.sin(t)), 20, 1e-9);
close(math.yawRate(0, -20, 0, 0, 0, 0), 20); // no gravity reading yet

// Angles wrap.
close(math.wrap180(190), -170);
close(math.wrap180(-190), 170);
close(math.wrap180(540), 180);
close(math.smoothAngle(170, -170, 0.5), 180);

// Steps: a third of overlap.
close(math.stepAngle(48, 1 / 3), 32);
close(math.stepAngle(0, 1 / 3), 50 * 2 / 3); // unknown camera
close(math.stepAngle(48, 2), 48 * 0.1);      // overlap limited to 90 %

// The overlap button: 1/3 (default), 1/2, 2/3, round again.
close(math.overlapValue('1/3'), 1 / 3);
close(math.overlapValue('1/2'), 1 / 2);
close(math.overlapValue('2/3'), 2 / 3);
close(math.overlapValue('bogus'), 1 / 3);
assert.strictEqual(math.overlapLabel(''), '1/3');
assert.strictEqual(math.nextOverlap('1/3'), '1/2');
assert.strictEqual(math.nextOverlap('1/2'), '2/3');
assert.strictEqual(math.nextOverlap('2/3'), '1/3');
assert.strictEqual(math.nextOverlap('bogus'), '1/2');
close(math.stepAngle(48, math.overlapValue('2/3')), 16);

// Level: within the tolerance, else which way to turn.
let l = math.level(2, -2, false);
assert(l.level && l.rotate === '' && l.tilt === '');
l = math.level(8, 0, false);
assert(!l.level && l.rotate === 'ccw');
l = math.level(-8, 0, false);
assert(!l.level && l.rotate === 'cw');
l = math.level(0, 7, false);
assert(!l.level && l.tilt === 'down');
l = math.level(0, -7, false);
assert(!l.level && l.tilt === 'up');
assert(math.level(5, 2.5, false).level);
// Pitch is held tighter than roll: 2.5 degrees against 5.
l = math.level(0, -3, false);
assert(!l.level && l.tilt === 'up' && l.rotate === '');
assert(math.level(4, 0, false).level);
// Hysteresis: once level, still level a little past the limit (30 %: 1.5
// degrees of roll, 0.75 of pitch); not level, level again only within it.
assert(math.level(6, 0, true).level);
assert(!math.level(6, 0, false).level && math.level(6, 0, false).rotate === 'ccw');
assert(!math.level(7, 0, true).level);
assert(math.level(0, -3.2, true).level);
assert(!math.level(0, -3.4, true).level);
assert(!math.level(0, -3.2, false).level);
// Explicit tolerances.
assert(math.level(0, 4, false, 5, 5).level);

// Targets: either side of what is taken, until a full turn.
let targets = math.targets(0, 0, 32, 48);
assert.deepStrictEqual(JSON.parse(JSON.stringify(targets)), { left: { index: -1, yaw: -32 }, right: { index: 1, yaw: 32 } });
targets = math.targets(-2, 1, 32, 48);
assert.strictEqual(targets.left.index, -3);
assert.strictEqual(targets.right.yaw, 64);
// 10 photos at 32 degrees cover 336 degrees; an eleventh would pass 355.
assert(math.targets(-5, 4, 32, 48).left === null && math.targets(-5, 4, 32, 48).right === null);
assert(math.targets(-4, 4, 32, 48).right !== null);

// Aimed: the dot's centre within 3 degrees of the ring's, yaw and pitch
// together (level is checked apart).
assert(math.aimed(30, 0, 32));
assert(!math.aimed(28.5, 0, 32));
assert(math.aimed(32, -2.9, 32));
assert(!math.aimed(30, 2.5, 32));
assert(math.aimed(-179.5, 0, 180));

// A target to the right shows right of centre, lower when looking up.
let o = math.targetOffset(10, 2, 32, 20);
close(o.x, 440);
close(o.y, 40);
o = math.targetOffset(0, 0, -32, 20);
close(o.x, -640);

// File names in the session folder.
assert.strictEqual(math.frameName(0), 'frame_0.jpg');
assert.strictEqual(math.frameName(-2), 'frame_l2.jpg');
assert.strictEqual(math.frameName(3), 'frame_r3.jpg');

// The session's QML takes the first photo straight ahead, then only at
// targets, and keeps photos out of the gallery until stitched.
const session = fs.readFileSync(base + 'PanoramaSession.qml', 'utf8');
assert(session.includes('if (first) _rebaseYaw(yaw)'));
assert(session.includes('function ownsPath(path)'));
// The check mark completes only with two photos or more, however the
// phone is held: disabled before, never dimmed by the level.
assert(session.includes('readonly property bool canFinish: frames.length >= 2 && !capturing'));
assert(session.includes('if (canFinish) finish()'));
const capture = fs.readFileSync(base + 'CaptureOverlay.qml', 'utf8');
assert(capture.includes('(!panoramaDone || captureView.panorama.canFinish)'));
assert(capture.includes('background.visible: icon.opacity < 1.0 && !panoramaDone'));
const view = fs.readFileSync(base + 'CaptureView.qml', 'utf8');
assert(view.includes('if (!panoramaFrame) captureView._publishPhoto(imageUrl, mimeType)'));
assert(view.includes('_camera2HdrCapture: _camera2ViewfinderActive && !panorama.active'));
// The camera roll (CaptureModel) lists panoramas and their rescued photos.
const model = fs.readFileSync(path.join(__dirname, '../src/capturemodel.cpp'), 'utf8');
const pattern = model.match(/QRegularExpression regex\("(.*)"\);/)[1].replace(/\\\\/g, '\\')
    .replace('\\A', '^').replace('\\z', '$');
const roll = new RegExp(pattern);
for (const name of ['20261218_234456.jpg', '20261218_234456_001.jpg', 'ProCam_20261218_234456.heic',
                    '20261218_234456_pano.jpg', '20261218_234456_pano.heic', '20261218_234456_pano_2.jpg'])
    assert(roll.test(name), name);
for (const name of ['frame_0.jpg', '.20261218_234456_pano.part.jpg', '20261218_234456_panorama.jpg'])
    assert(!roll.test(name), name);
// A photo's turn is the one at its exposure, looked up afterwards in the
// remembered readings (straight line between two; none outside or across a
// gap of the sensor).
{
    const times = [1000000, 1010000, 1020000, 1300000, 1310000];
    const values = [0, 1, 3, 3, 4];
    close(math.valueAt(times, values, 1000000), 0);
    close(math.valueAt(times, values, 1005000), 0.5);
    close(math.valueAt(times, values, 1015000), 2);
    close(math.valueAt(times, values, 1310000), 4);
    assert(isNaN(math.valueAt(times, values, 999999)));
    assert(isNaN(math.valueAt(times, values, 1310001)));
    assert(isNaN(math.valueAt(times, values, 1100000)));   // 280 ms without readings
    assert(isNaN(math.valueAt([], [], 1000000)));
    assert(isNaN(math.valueAt(times, values, NaN)));
    assert(math.HistoryUs >= 8000000); // a photo is saved about 3 s after it is exposed
}
// The first photo's exposure, not the shutter press, is straight ahead; the
// others' turn is the one at their exposure too.
assert(session.includes('stitcher.exposureStamp(path, _lastGyroUs)'));
assert(session.includes('PanoramaMath.valueAt(_yawTimes, _yawValues, stamp)'));
assert(/if \(frames\.length === 0\) \{\s*_rebaseYaw\(exposedYaw\)/.test(session));
assert(session.includes('session._rememberYaw(t)'));
const stitcherHeader = fs.readFileSync(path.join(__dirname, '../src/panoramastitcher.h'), 'utf8');
assert(stitcherHeader.includes('Q_INVOKABLE double exposureStamp(const QString &framePath, double readingUs) const;'));
// The overlap button shows an icon per overlap, each one there is.
for (const o of math.Overlaps) {
    const icon = math.overlapIcon(o.label);
    assert(fs.existsSync(base + icon), icon);
}
assert.strictEqual(math.overlapIcon('1/2'), 'panorama-overlap-1-2.svg');
assert.strictEqual(math.overlapIcon('bogus'), 'panorama-overlap-1-3.svg');
const settingsOverlay = fs.readFileSync(path.join(__dirname, '../src/settings/SettingsOverlay.qml'), 'utf8');
assert(settingsOverlay.includes('PanoramaMath.overlapIcon(Settings.global.panoramaOverlap)'));
assert(settingsOverlay.includes('videoNotice.show(qsTrId("procam-panorama-overlap")'));
// Exposure: automatic exposure applies no pair (0 is no lock), so the lock
// is what the first photo was taken with, within the manual limits.
{
    const limits = { isoMin: 100, isoMax: 6400, timeMin: 100000, timeMax: 200000000 };
    const plain = v => JSON.parse(JSON.stringify(v));
    assert.deepStrictEqual(plain(math.lockedExposure(4848, 49992000, limits)), { iso: 4848, timeNs: 49992000 });
    assert.deepStrictEqual(plain(math.lockedExposure(12800, 40000000, limits)), { iso: 6400, timeNs: 80000000 });
    assert.deepStrictEqual(plain(math.lockedExposure(12800, 150000000, limits)), { iso: 6400, timeNs: 200000000 });
    assert.strictEqual(math.lockedExposure(0, 0, limits), null);
    assert.strictEqual(math.lockedExposure(100, 1e7, { isoMin: 0, isoMax: 0, timeMin: 0, timeMax: 0 }), null);
}
assert(session.includes('if (frames.length === 0) _lockExposure(path)'));
assert(session.includes('if (!control.manualSupported) return'));
assert(!/locked(Iso|TimeNs) = captureView/.test(session));
// Main camera at 1x: no flip by swiping, no pinch zoom, and another camera
// chosen elsewhere ends the panorama.
assert(/function flipCamera\(\) \{[^}]*if \(panoramaMode\) return/.test(settingsOverlay));
assert(/onZoomRequested: \{[^}]*if \(settingsOverlay\.panoramaMode\) return/.test(capture));
assert(/onDeviceIdChanged: \{[^}]*session\._end\(\)\s*Settings\.panorama = false/.test(session));
// The focus check moves the lens, which the first photo's hold would keep.
assert(/focusCheck: [^:]*&& !panoramaMode/.test(fs.readFileSync(path.join(__dirname, '../camera.qml'), 'utf8')));
// Recorded before each photo is taken, and looked for at the next start.
assert(session.indexOf('stitcher.recordSession(sessionDirectory, frames.concat(')
       < session.indexOf('captureView.camera.captureImage()'));
assert(session.includes('stitcher.recoverSessions(searched'));
// Every text of panorama mode is in the Czech translation.
{
    const czech = fs.readFileSync(path.join(__dirname, '../translations/procam-cs_CZ.ts'), 'utf8');
    const overlay = fs.readFileSync(base + 'PanoramaOverlay.qml', 'utf8');
    const ids = (session + overlay + settingsOverlay).match(/procam-panorama-[a-z-]+(?=")/g);
    assert(ids.length > 8);
    for (const id of ids) assert(czech.includes(`<message id="${id}"`), id);
}
console.log('panorama.js: all tests passed');
