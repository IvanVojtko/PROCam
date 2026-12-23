// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.0
import QtSensors 5.0
import com.procam.camera 1.0
import "PanoramaMath.js" as PanoramaMath
import "ExposureMath.js" as ExposureMath

// Panorama mode (the PANORAMA tab): point and shoot, then turn to the next
// dot. The first photo is taken with the shutter, with the phone upright and
// level; it fixes the exposure and focus for the whole panorama. Each next
// photo is taken by itself once the phone is turned to one of the dots, one
// step left of the leftmost photo or right of the rightmost, so a panorama
// can grow either way from where it started. The check mark completes it
// (the photos are stitched in the background, PanoramaStitcher), the cross
// throws it away.
//
// The level comes from the accelerometer (as RAWfish-ir's level), the turn
// from the gyroscope, integrated about the vertical; the stitcher corrects
// both from the photos themselves.
Item {
    id: session

    property var captureView
    readonly property var camera2Viewfinder: captureView ? captureView.camera2Viewfinder : null

    // The PANORAMA tab is chosen and the photo viewfinder runs.
    readonly property bool active: Settings.panorama && !!captureView && captureView._camera2ViewfinderActive
    // The sensors run while it is on screen.
    readonly property bool sensing: active && Qt.application.state === Qt.ApplicationActive

    // --- Where the phone points (degrees; PanoramaMath's conventions).
    property real roll: 0
    property real pitch: 0
    // Turned right since the first photo (not wrapped).
    property real yaw: 0
    // How fast it turns, any way (degrees/s, smoothed).
    property real turnSpeed: 0
    property bool levelValid: false
    // Level, with hysteresis (updated with each accelerometer reading).
    property var levelState: ({ "level": false, "rotate": "", "tilt": "" })
    readonly property bool level: levelValid && levelState.level
    readonly property bool steady: turnSpeed < PanoramaMath.SteadySpeed

    // --- The camera's angles: the photo's width (portrait) is the sensor's
    // short side.
    readonly property var fieldOfView: {
        var f = Settings.camera2Capabilities.camera2FieldOfView(Settings.deviceId)
        return f && f["short"] > 0 && f["long"] > 0 ? f : PanoramaMath.DefaultFieldOfView
    }
    // The overlap button is disabled once begun: the targets are whole steps
    // from the first photo.
    readonly property string overlapLabel: PanoramaMath.overlapLabel(Settings.global.panoramaOverlap)
    readonly property real overlap: PanoramaMath.overlapValue(overlapLabel)
    readonly property real step: PanoramaMath.stepAngle(fieldOfView["short"], overlap)

    // --- The panorama being taken.
    property string sessionDirectory
    // { path, index, yaw, pitch, roll } per photo taken.
    property var frames: []
    property int minIndex: 0
    property int maxIndex: 0
    // A photo of it is being taken (from the shutter until it is saved).
    property bool capturing: false
    // Begun: camera settings are fixed until it is completed or cancelled.
    readonly property bool started: frames.length > 0 || capturing
    // Enough photos for a panorama (two), none being taken: the check mark
    // completes it, however the phone is held.
    readonly property bool canFinish: frames.length >= 2 && !capturing
    readonly property var targets: frames.length > 0
                                   ? PanoramaMath.targets(minIndex, maxIndex, step, fieldOfView["short"])
                                   : ({ "left": null, "right": null })
    // Exposing: the phone must not move ("Hold still, capturing...").
    readonly property bool holdStill: capturing && !!captureView && !captureView._camera2FeedbackGiven
    // Panoramas being stitched, and the progress of the current one.
    readonly property int stitching: stitcher.pending
    readonly property real stitchProgress: stitcher.progress
    // The first photo's exposure, which every other photo is taken at (0
    // while the first is being taken, or without manual exposure).
    property int lockedIso: 0
    property real lockedTimeNs: 0

    property int _pendingIndex: 0
    property var _pendingPose: null
    property string _pendingPath
    property var _pendingExposure: null
    property bool _finishRequested: false
    property bool _cancelRequested: false
    property bool _focusHeld: false
    // The turn of the last seconds (yaw at each gyroscope reading's stamp,
    // microseconds): a photo's turn is looked up at its exposure once it is
    // saved.
    property var _yawTimes: []
    property var _yawValues: []
    property real _lastGyroUs: 0

    signal failed(string message)
    // A panorama has been stitched and saved.
    signal saved(string path)

    // --- Shutter and buttons.

    // The shutter: the first photo, or once begun, complete.
    function shutter() {
        if (!active) return
        if (started) {
            if (canFinish) finish()
        } else if (level) {
            shoot(0)
        } else {
            //% "Keep the phone in portrait orientation and level"
            failed(qsTrId("procam-panorama-keep-level"))
        }
    }

    // Stitches what was taken (a single photo is kept as a photo).
    function finish() {
        if (capturing) {
            _finishRequested = true
            return
        }
        var taken = frames
        var directory = sessionDirectory
        _reset()
        if (taken.length >= 2) {
            var target = captureView._capturePathWithSuffix(Settings.photoCapturePath("jpg"), "_pano")
            captureView.cameraExtensions.logCaptureEvent("panorama stitch photos=" + taken.length
                                                   + " overlap=" + overlapLabel + " target=" + target)
            if (!stitcher.stitch(taken, directory, target, Settings.photoJpegQuality(), fieldOfView["long"],
                                 Settings.global.keepBurstFrames)) {
                //% "Could not start the panorama"
                failed(qsTrId("procam-panorama-could-not-start"))
                stitcher.discardSession(directory)
            }
        } else if (taken.length === 1) {
            var kept = stitcher.keepPhoto(taken[0].path, Settings.photoCapturePath("jpg"))
            stitcher.discardSession(directory)
            if (kept) captureView._publishPhoto(captureView._localFileUrl(kept), "image/jpeg")
        } else if (directory) {
            stitcher.discardSession(directory)
        }
    }

    // Throws the panorama away.
    function cancel() {
        if (capturing) {
            _cancelRequested = true
            return
        }
        var directory = sessionDirectory
        _reset()
        if (directory) stitcher.discardSession(directory)
    }

    // --- Taking the photos (CaptureView calls these).

    // The photo being taken goes here rather than to the photos.
    function ownsPath(path) {
        return capturing && path === _pendingPath
    }

    function frameSaved(path) {
        if (!ownsPath(path)) return
        capturing = false
        if (frames.length === 0) _lockExposure(path)
        // The turn when the photo was exposed, a quarter of a second or so
        // after the shutter: the phone may have moved in between.
        var pressYaw = _pendingPose.yaw
        var stamp = _lastGyroUs > 0 ? stitcher.exposureStamp(path, _lastGyroUs) : 0
        var exposedYaw = stamp > 0 ? PanoramaMath.valueAt(_yawTimes, _yawValues, stamp) : NaN
        if (!isNaN(exposedYaw)) {
            if (frames.length === 0) {
                _rebaseYaw(exposedYaw)
                pressYaw -= exposedYaw
                exposedYaw = 0
            }
            _pendingPose.yaw = exposedYaw
        }
        frames = frames.concat([{ "path": path, "index": _pendingIndex, "yaw": _pendingPose.yaw,
                                  "pitch": _pendingPose.pitch, "roll": _pendingPose.roll }])
        stitcher.recordSession(sessionDirectory, frames, fieldOfView["long"])
        minIndex = Math.min(minIndex, _pendingIndex)
        maxIndex = Math.max(maxIndex, _pendingIndex)
        captureView.cameraExtensions.logCaptureEvent("panorama photo index=" + _pendingIndex
                                               + " yaw=" + _pendingPose.yaw.toFixed(2)
                                               + (isNaN(exposedYaw) ? " (at the shutter)"
                                                                    : " shutter_yaw=" + pressYaw.toFixed(2))
                                               + " pitch=" + _pendingPose.pitch.toFixed(2)
                                               + " roll=" + _pendingPose.roll.toFixed(2))
        if (_cancelRequested) cancel()
        else if (_finishRequested) finish()
    }

    function frameFailed() {
        if (!capturing) return
        capturing = false
        if (frames.length === 0) _unlock()
        if (_cancelRequested) cancel()
        else if (_finishRequested) finish()
    }

    function shoot(index) {
        if (capturing || !captureView._canCapture) return false
        if (!sessionDirectory) {
            sessionDirectory = stitcher.createSession(Settings.photoDirectory)
            if (!sessionDirectory) {
                //% "Could not start the panorama"
                failed(qsTrId("procam-panorama-could-not-start"))
                return false
            }
        }
        var first = frames.length === 0
        // The first photo is straight ahead: the turn is counted from it
        // (from its exposure once it is saved, frameSaved()).
        if (first) _rebaseYaw(yaw)
        _pendingIndex = index
        _pendingPose = { "yaw": yaw, "pitch": pitch, "roll": roll }
        _pendingPath = sessionDirectory + "/" + PanoramaMath.frameName(index)
        // For recovery, should ProCam end before the photo is saved.
        stitcher.recordSession(sessionDirectory, frames.concat([{ "path": _pendingPath, "index": index,
                                   "yaw": yaw, "pitch": pitch, "roll": roll }]), fieldOfView["long"])
        var exposure = captureView.exposureControl
        _pendingExposure = exposure.appliedIso > 0 && exposure.appliedTime > 0
                ? { "iso": exposure.appliedIso, "timeNs": exposure.appliedTime, "manual": true }
                : { "iso": exposure.actualIso, "timeNs": exposure.actualTime, "manual": false }
        capturing = true
        if (first) captureView._holdPanoramaFocus(true)
        captureView.camera.captureImage()
        if (!captureView.captureBusy) {
            // Not taken (the camera said why).
            capturing = false
            if (first) _unlock()
            return false
        }
        return true
    }

    // From now on every photo at the first one's exposure: the pair set in
    // Pro mode, or with automatic exposure (nothing applied) the one the
    // photo says it was taken with; the viewfinder's reading at the shutter
    // can be a step off.
    function _lockExposure(path) {
        var control = captureView.exposureControl
        if (!control.manualSupported) return
        var taken = _pendingExposure
        if (!taken.manual) {
            var saved = stitcher.photoExposure(path)
            if (saved.iso > 0 && saved.timeNs > 0) taken = saved
        }
        var pair = PanoramaMath.lockedExposure(taken.iso, taken.timeNs, ExposureMath.limits(control.capabilities))
        if (!pair) return
        lockedIso = pair.iso
        lockedTimeNs = pair.timeNs
        captureView.cameraExtensions.logCaptureEvent("panorama exposure lock iso=" + pair.iso
                                               + " shutter=" + pair.timeNs)
    }

    // Counts the turn from `offset` (degrees) on, the remembered one too.
    function _rebaseYaw(offset) {
        yaw -= offset
        for (var i = 0; i < _yawValues.length; ++i) _yawValues[i] -= offset
    }

    function _rememberYaw(us) {
        var times = _yawTimes, values = _yawValues
        // A clock that went back: start over.
        if (times.length > 0 && !(us > times[times.length - 1])) {
            times.length = 0
            values.length = 0
        }
        times.push(us)
        values.push(yaw)
        // Trimmed now and then, not at each reading.
        if (us - times[0] > PanoramaMath.HistoryUs * 1.25) {
            var drop = 0
            while (drop < times.length && us - times[drop] > PanoramaMath.HistoryUs) ++drop
            times.splice(0, drop)
            values.splice(0, drop)
        }
        _lastGyroUs = us
    }

    function _unlock() {
        lockedIso = 0
        lockedTimeNs = 0
        captureView._holdPanoramaFocus(false)
    }

    function _reset() {
        frames = []
        minIndex = 0
        maxIndex = 0
        sessionDirectory = ""
        capturing = false
        _finishRequested = false
        _cancelRequested = false
        _pendingPath = ""
        _pendingPose = null
        _pendingExposure = null
        _unlock()
    }

    // The dot the phone is aimed at, held still, or null.
    function aimedTarget() {
        if (!level || !steady) return null
        var t = targets
        if (t.left && PanoramaMath.aimed(yaw, pitch, t.left.yaw)) return t.left
        if (t.right && PanoramaMath.aimed(yaw, pitch, t.right.yaw)) return t.right
        return null
    }

    // Leaving panorama mode, the camera or ProCam: the turn can no longer be
    // followed, so the panorama ends with what was taken.
    onSensingChanged: {
        levelValid = false
        if (!sensing) _end()
    }
    function _end() {
        if (!started) return
        if (frames.length >= 2) finish()
        else cancel()
    }

    // Panoramas are taken with the main camera at 1x, without night mode.
    Connections {
        target: Settings
        onPanoramaChanged: session._enterMode()
        // Another camera chosen (the front camera's shortcut): its photos
        // do not belong in the panorama, and it takes none.
        onDeviceIdChanged: {
            if (!Settings.panorama) return
            var main = Settings.camera2CameraRoles().main
            if (!main || Settings.deviceId === main) return
            session._end()
            Settings.panorama = false
        }
    }
    function _enterMode() {
        if (!Settings.panorama) return
        var main = Settings.camera2CameraRoles().main
        if (main && Settings.deviceId !== main) Settings.deviceId = main
        Settings.nightMode = false
        if (captureView) captureView.resetZoom()
    }
    Component.onCompleted: _enterMode()

    // --- Sensors.

    // "Up" in the phone's frame, smoothed (m/s^2).
    property real _ax: 0
    property real _ay: 9.8
    property real _az: 0

    Accelerometer {
        active: session.sensing
        dataRate: 50
        onReadingChanged: {
            var a = session.levelValid ? 0.2 : 1.0
            session._ax += a * (reading.x - session._ax)
            session._ay += a * (reading.y - session._ay)
            session._az += a * (reading.z - session._az)
            session.roll = PanoramaMath.roll(session._ax, session._ay, session._az)
            session.pitch = PanoramaMath.pitch(session._ax, session._ay, session._az)
            var state = PanoramaMath.level(session.roll, session.pitch, session.level)
            if (state.level !== session.levelState.level || state.rotate !== session.levelState.rotate
                    || state.tilt !== session.levelState.tilt)
                session.levelState = state
            session.levelValid = true
        }
    }

    Gyroscope {
        property real lastUs: 0

        active: session.sensing
        dataRate: 100
        onActiveChanged: {
            lastUs = 0
            session._yawTimes = []
            session._yawValues = []
            session._lastGyroUs = 0
        }
        onReadingChanged: {
            var t = Number(reading.timestamp)
            var dt = lastUs > 0 ? (t - lastUs) / 1000000 : 0
            lastUs = t
            // Readings further apart say nothing of what happened between.
            if (dt > 0 && dt < 0.1) {
                session.yaw += PanoramaMath.yawRate(reading.x, reading.y, reading.z,
                                                    session._ax, session._ay, session._az) * dt
            }
            session._rememberYaw(t)
            var speed = Math.sqrt(reading.x * reading.x + reading.y * reading.y + reading.z * reading.z)
            session.turnSpeed += 0.2 * (speed - session.turnSpeed)
        }
    }

    // Takes the next photo once a dot has been held in the ring.
    Timer {
        property real aimedSince: 0

        interval: 50
        repeat: true
        running: session.active && session.frames.length > 0 && !session.capturing
                 && !session._finishRequested && !session._cancelRequested
        onRunningChanged: aimedSince = 0
        onTriggered: {
            var target = session.aimedTarget()
            if (!target || !session.captureView._canCapture || session.captureView.captureBusy
                    || !session.captureView.exposureControl.captureReady) {
                aimedSince = 0
                return
            }
            var now = Date.now()
            if (aimedSince === 0) {
                aimedSince = now
            } else if (now - aimedSince >= PanoramaMath.SteadyMs) {
                aimedSince = 0
                session.shoot(target.index)
            }
        }
    }

    // Panoramas an earlier run was ended in, once the viewfinder is up.
    Timer {
        property string searched

        interval: 3000
        running: !!captureView && captureView.effectiveActive && !!Settings.photoDirectory
                 && searched !== Settings.photoDirectory
        onTriggered: {
            searched = Settings.photoDirectory
            stitcher.recoverSessions(searched, Settings.photoJpegQuality(), Settings.global.keepBurstFrames)
        }
    }

    PanoramaStitcher {
        id: stitcher

        onRecovered: {
            for (var i = 0; i < photos.length; ++i)
                session.captureView._publishPhoto(session.captureView._localFileUrl(photos[i]), "image/jpeg")
            session.captureView.cameraExtensions.logCaptureEvent("panorama recovered photos=" + photos.length)
        }

        onStitched: {
            for (var i = 0; i < rescued.length; ++i)
                session.captureView._publishPhoto(session.captureView._localFileUrl(rescued[i]), "image/jpeg")
            if (path) {
                session.captureView._publishPhoto(session.captureView._localFileUrl(path), "image/jpeg")
                session.captureView.captured()
                session.saved(path)
            } else {
                session.captureView.cameraExtensions.logCaptureEvent("panorama failed: " + error)
                //% "Could not stitch the panorama (%1); its photos are saved one by one"
                session.failed(qsTrId("procam-panorama-stitch-failed").arg(error))
            }
            session.captureView._clearPendingThumbnailIfIdle()
        }
    }
}
