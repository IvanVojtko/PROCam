// SPDX-FileCopyrightText: 2014 - 2022 Jolla Ltd.
// SPDX-FileCopyrightText: 2025 Jolla Mobile Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.0
import QtMultimedia 5.6
import Nemo.Configuration 1.0
import "settings/SimpleMode.js" as SimpleMode
import com.procam.camera 1.0

SettingsBase {
    property bool _normalizingCamera2Settings: false
    property bool _lastAppliedAdvancedMode: false
    property alias mode: modeSettings
    property alias global: globalSettings
    // Camera change goes here, CaptureView updates to global.deviceId
    property string deviceId: global.deviceId
    onDeviceIdChanged: normalizeCamera2Settings()
    property CameraExtensions camera2Capabilities: CameraExtensions {
        keepTryingRaw: globalSettings.keepTryingRaw
        onKeepTryingRawChanged: camera2RawRevision++
    }
    // Bumped when a camera's RAW frames turn out damaged and it falls back to
    // YUV (CameraExtensions.camera2RawDamaged), or Keep trying RAW changes:
    // the wrappers below that depend on RAW output read it, so their bindings
    // are evaluated again.
    property int camera2RawRevision

    readonly property int aspectRatio: mode.aspectRatio
    // Photo shape for ProCam's renderer and viewfinder: the sensor's "4:3" or
    // a centre crop to "16:9" (the per-camera aspect ratio setting).
    readonly property string photoAspect: aspectRatio === CameraConfigs.AspectRatio_16_9 ? "16:9" : "4:3"
    // Night mode: offered (moon in the top bar) when the scene is too dark,
    // switched on by the user; not remembered across restarts.
    property bool nightMode: false
    // Panorama mode (the PANORAMA tab): photo mode taking a panorama
    // (capture/PanoramaSession.qml); not remembered across restarts.
    property bool panorama: false
    // Video torch (the flash lit while filming), from the top bar's torch
    // chip; off again when leaving video or switching cameras.
    property bool torch: false
    readonly property int exposureCompensationDefault: 0
    property var viewfinderGridValues: [ "none", "thirds" ]

    readonly property var settingsDefaults: ({
                                                 "iso": 0,
                                                 "timer": 0,
                                                 "viewfinderGrid": "none",
                                                 "camera2CaptureFormat": "jpeg",
                                                 "rawCaptureSpeedMode": "balanced",
                                                 "rawCaptureSize": "4096x3072",
                                                 "rawCaptureFocusMode": "continuous",
                                                 "rawCaptureFocusDistance": "0",
                                                 "rawCaptureTimeout": 30,
                                                 "rawCaptureFocusTimeout": 3,
                                                 "rawCaptureFocusFailure": "capture",
                                                 "rawCaptureExposure": "1.0",
                                                 "rawCaptureIso": 0,
                                                 "rawCaptureShutterNs": "0",
                                                 "rawCaptureAperture": 0,
                                                 "rawCaptureNoiseReduction": 1,
                                                 "rawCaptureBracket": "off",
                                                 "rawCaptureJpegQuality": 92,
                                                 "rawCaptureRotation": 90,
                                                 "rawCaptureScene": "manual",
                                                 "rawCaptureProgressiveJpeg": false,
                                                 "rawRenderEngine": "enhanced",
                                                 "rawCaptureRawFormat": "raw16",
                                                 "rawCaptureColorTemperature": 0,
                                                 "rawCaptureColorTint": 0,
                                                 "camera2Viewfinder": true,
                                                 "exposureMode": Camera.ExposureManual,
                                                 "flash": ((globalSettings.captureMode == "image")
                                                           && (globalSettings.position === Camera.BackFace)
                                                           ? Camera.FlashAuto : Camera.FlashOff)
                                             })

    readonly property bool defaultSettings: modeSettings.iso === settingsDefaults["iso"]
                                            && modeSettings.timer === settingsDefaults["timer"]
                                            && modeSettings.viewfinderGrid === settingsDefaults["viewfinderGrid"]
                                            && modeSettings.camera2CaptureFormat === settingsDefaults["camera2CaptureFormat"]
                                            && modeSettings.rawCaptureSpeedMode === settingsDefaults["rawCaptureSpeedMode"]
                                            && modeSettings.rawCaptureSize === settingsDefaults["rawCaptureSize"]
                                            && modeSettings.rawCaptureFocusMode === settingsDefaults["rawCaptureFocusMode"]
                                            && modeSettings.rawCaptureFocusDistance === settingsDefaults["rawCaptureFocusDistance"]
                                            && modeSettings.rawCaptureTimeout === settingsDefaults["rawCaptureTimeout"]
                                            && modeSettings.rawCaptureFocusTimeout === settingsDefaults["rawCaptureFocusTimeout"]
                                            && modeSettings.rawCaptureFocusFailure === settingsDefaults["rawCaptureFocusFailure"]
                                            && modeSettings.rawCaptureExposure === settingsDefaults["rawCaptureExposure"]
                                            && modeSettings.rawCaptureIso === settingsDefaults["rawCaptureIso"]
                                            && modeSettings.rawCaptureShutterNs === settingsDefaults["rawCaptureShutterNs"]
                                            && modeSettings.rawCaptureAperture === settingsDefaults["rawCaptureAperture"]
                                            && modeSettings.rawCaptureNoiseReduction === settingsDefaults["rawCaptureNoiseReduction"]
                                            && modeSettings.rawCaptureBracket === settingsDefaults["rawCaptureBracket"]
                                            && modeSettings.rawCaptureJpegQuality === settingsDefaults["rawCaptureJpegQuality"]
                                            && modeSettings.rawCaptureRotation === settingsDefaults["rawCaptureRotation"]
                                            && modeSettings.rawCaptureScene === settingsDefaults["rawCaptureScene"]
                                            && modeSettings.rawCaptureProgressiveJpeg === settingsDefaults["rawCaptureProgressiveJpeg"]
                                            && modeSettings.rawRenderEngine === settingsDefaults["rawRenderEngine"]
                                            && modeSettings.rawCaptureRawFormat === settingsDefaults["rawCaptureRawFormat"]
                                            && modeSettings.rawCaptureColorTemperature === settingsDefaults["rawCaptureColorTemperature"]
                                            && modeSettings.rawCaptureColorTint === settingsDefaults["rawCaptureColorTint"]
                                            && modeSettings.camera2Viewfinder === settingsDefaults["camera2Viewfinder"]
                                            && globalSettings.exposureCompensation === exposureCompensationDefault
                                            && modeSettings.exposureMode === settingsDefaults["exposureMode"]
                                            && modeSettings.flash == settingsDefaults["flash"]

    function reset() {
        var basePath = globalSettings.path + "/" + modeSettings.path
        var i
        for (i in settingsDefaults) {
            _singleValue.key = basePath + "/" + i
            _singleValue.value = settingsDefaults[i]
        }
        _singleValue.key = globalSettings.path + "/exposureCompensation"
        _singleValue.value = exposureCompensationDefault
    }

    property ConfigurationValue _singleValue: ConfigurationValue {}

    property ConfigurationGroup _global: ConfigurationGroup {
        id: globalSettings

        path: "/apps/procam"

        // Note! don't touch this for changing between cameras, see cameraDevice on root
        property string deviceId
        property string previousBackFacingDeviceId
        property string frontFacingDeviceId
        property int position: Camera.BackFace
        property string captureMode: "image"

        // Need to be defined by adaptation to enable multiple back cameras,
        // e.g. normal, macro and wide angle camera labels could be ["1.0", "2.0", "0.6"]
        property var backCameraLabels: []

        property int portraitCaptureButtonLocation: 3
        property int landscapeCaptureButtonLocation: 5

        property string audioCodec: "audio/mpeg, mpegversion=(int)4"
        property int audioSampleRate: 48000
        property string videoCodec: "video/x-h264"
        property string mediaContainer: "video/quicktime, variant=(string)iso"

        property int videoEncodingMode: CameraRecorder.AverageBitRateEncoding
        property int videoBitRate: 12000000

        property bool saveLocationInfo
        // RAW files kept next to the JPEG, in Normal and Pro mode alike:
        // "none", "raw16" (RAW + JSON), "dng" or "both".
        property string rawCaptureSaveFormat: saveRawCaptureFiles ? "raw16" : "none"
        property bool saveRawCaptureFiles: false
        // Every frame of each burst kept as RAW (or YUV) + JSON, for
        // diagnostics and training data; about 25 MB per frame.
        property bool keepBurstFrames: false
        // A camera whose RAW frames come out damaged stays with RAW instead
        // of switching to YUV frames (CameraExtensions.keepTryingRaw); for
        // testers collecting damaged frames.
        property bool keepTryingRaw: false
        // Learned GPU denoise for noisy HDR and night photos; on by default
        // from 1.4.0-beta.7 (an explicit off is kept).
        property bool learnedDenoise: true
        // HDR bursts are exposed by the sensor's own highlight headroom,
        // measured on a RAW frame in the viewfinder (Camera2Preview.
        // rawMetering). No switch in the interface; off with
        // dconf write /apps/procam/rawMetering false
        property bool rawMetering: true
        // Far scenes: autofocus's lens position is checked on RAW frames
        // while framing (Camera2Preview.focusCheck). No switch in the
        // interface; off with dconf write /apps/procam/focusCheck false
        property bool focusCheck: true
        // Burst frames that shook while they were exposed (by the
        // gyroscope) count less in the merge. No switch in the interface;
        // off with dconf write /apps/procam/shakeWeights false
        property bool shakeWeights: true
        // A flash photo is a burst with the flash lit as a torch (where
        // HDR bursts are taken); false for one frame with a flash pulse, as
        // before: dconf write /apps/procam/flashBurst false
        property bool flashBurst: true
        // Document scans: the paper white and evenly lit; false keeps the
        // colours as photographed: dconf write /apps/procam/documentWhitePaper false
        property bool documentWhitePaper: true
        property bool estimatedExposureMetering: false
        property bool showExposureStatus: false
        property bool focusPeaking: false
        property bool exposureZebras: false
        property bool simpleHistogramVisible: true
        // Full-screen viewfinder, photos cropped to the screen's shape too
        // (Camera2Preview.capturedAspect), or the whole photo frame fitted.
        property bool viewfinderFill: true
        // HDR: every photo is a merged RAW burst rendered to JPEG, in both
        // capture formats and both modes.
        property bool hdrBurst: true
        // Panorama mode's overlap between neighbouring photos: "1/3", "1/2"
        // or "2/3" (the overlap button, capture/PanoramaMath.js).
        property string panoramaOverlap: "1/3"
        // Video from ProCam's own recorder (the Camera2 viewfinder session);
        // off falls back to gst-droid.
        property bool camera2Video: true
        // Front-camera photos saved flipped, as the viewfinder shows them,
        // instead of as others see the scene (the flip chip on the front
        // camera's top bar).
        property bool mirrorSelfies: false
        // Photo flash: "off", "auto" (when the camera's exposure asks for it)
        // or "on". Flash photos are single frames; night mode never flashes.
        property string camera2Flash: "off"
        // Photo file format: "jpeg", or "heic" (a JPEG converted by the
        // hardware HEIC encoder once finished). RAW mode keeps RAW files
        // next to the photo in this format.
        property string photoFormat: "jpeg"
        // A JSON file next to each photo with its capture and processing
        // details. It is always written (the EXIF comes from it); without
        // this it is removed once the photo is finished. RAW + JSON files
        // keep theirs (CameraExtensions.removePhotoInfo).
        property bool savePhotoInfo: true
        // Lets tools/device-smoke-test.sh press the shutter over D-Bus
        // (com.procam.camera.ui.capture). Off unless the script runs.
        property bool smokeTestCapture: false
        // Electronic stabilization for camera2Video recordings.
        property bool videoStabilization: true
        // camera2Video codec: "avc" (H.264, plays everywhere) or "hevc".
        property string camera2VideoCodec: "avc"
        // camera2Video size: "720p", "1080p", "1440p" or "2160p" (4K) where the camera
        // and the encoder take it (camera2VideoResolutions); otherwise 1080p.
        property string camera2VideoResolution: "1080p"
        // camera2Video bitrate as a share of the full rate for the size and
        // codec (camera2VideoBitrate): 1, 0.5, 0.25 or 0.125. Lower rates
        // make smaller files, e.g. for sharing short clips.
        property real camera2VideoBitrateScale: 1
        // camera2Video frame rate: "30", "60", "120" (played as recorded,
        // with sound) or "slow" (120 frames a second played at 30, without
        // sound), where the camera has them
        // for the size (camera2VideoFrameRates); otherwise 30.
        property string camera2VideoFrameRate: "30"
        property bool advancedMode: false
        property string advancedCamera2CaptureFormat: "jpeg"
        property string advancedRawCaptureSize: "4096x3072"
        property int advancedRawCaptureAperture: 0
        property string advancedRawCaptureFocusFailure: "capture"
        property string advancedRawCaptureSpeedMode: "balanced"
        property string advancedRawCaptureFocusMode: "continuous"
        property string advancedRawCaptureFocusDistance: "0"
        property int advancedRawCaptureTimeout: 30
        property int advancedRawCaptureFocusTimeout: 3
        property string advancedRawCaptureExposure: "1.0"
        property int advancedRawCaptureIso: 0
        property string advancedRawCaptureShutterNs: "0"
        property int advancedRawCaptureNoiseReduction: 1
        property string advancedRawCaptureBracket: "off"
        property int advancedRawCaptureJpegQuality: 92
        property int advancedRawCaptureRotation: 90
        property string advancedRawCaptureScene: "manual"
        property bool advancedRawCaptureProgressiveJpeg: false
        property string advancedRawRenderEngine: "enhanced"
        property string advancedRawCaptureRawFormat: "raw16"
        property int advancedRawCaptureColorTemperature: 0
        property int advancedRawCaptureColorTint: 0

        // QR codes in the photo viewfinder: a chip with the link (or text)
        // to open.
        property bool qrFilterEnabled: true
        // Documents in the photo viewfinder (camera pointing down): outlined,
        // a tap on the outline takes a flattened photo of just the page.
        property bool documentDetection: true
        property bool colorFiltersEnabled: false
        property bool colorFiltersAllowed: true

        property real exposureCompensation: exposureCompensationDefault
        property int whiteBalance: CameraImageProcessing.WhiteBalanceAuto

        property var exposureCompensationValues: [ 4, 3, 2, 1, 0, -1, -2, -3, -4 ]
        property string viewfinderGrid: "none"
        // Lens distortion correction (Lens fix in the ⋯ menu): the
        // viewfinder and the photos of every camera with a lens profile.
        property bool lensCorrection: true

        onPositionChanged: {
            normalizeCamera2Settings()
        }

        onAdvancedModeChanged: applyAdvancedMode()

        Component.onCompleted: {
            exposureCompensation = exposureCompensationDefault
            applyAdvancedMode()
        }

        ConfigurationGroup {
            id: modeSettings

            path: {
                var position = globalSettings.position === Camera.FrontFace ? "front" : "back"
                return position + "/" + globalSettings.captureMode
            }

            property int iso: 0
            property int flash: Camera.FlashOff
            property int exposureMode: Camera.ExposureManual
            property int meteringMode: Camera.MeteringMatrix
            property int timer: 0
            property int aspectRatio: -1
            property string camera2CaptureFormat: "jpeg"
            property string rawCaptureSpeedMode: "balanced"
            property string rawCaptureSize: "4096x3072"
            property string rawCaptureFocusMode: "continuous"
            property string rawCaptureFocusDistance: "0"
            property int rawCaptureTimeout: 30
            property int rawCaptureFocusTimeout: 3
            property string rawCaptureFocusFailure: "capture"
            property string rawCaptureExposure: "1.0"
            property int rawCaptureIso: 0
            property string rawCaptureShutterNs: "0"
            property int rawCaptureAperture: 0
            property int rawCaptureNoiseReduction: 1
            property string rawCaptureBracket: "off"
            property int rawCaptureJpegQuality: 92
            property int rawCaptureRotation: 90
            property string rawCaptureScene: "manual"
            property bool rawCaptureProgressiveJpeg: false
            property string rawRenderEngine: "enhanced"
            property string rawCaptureRawFormat: "raw16"
            property int rawCaptureColorTemperature: 0
            property int rawCaptureColorTint: 0
            property bool camera2Viewfinder: true

            onCamera2CaptureFormatChanged: normalizeCamera2Settings()
            onRawCaptureRawFormatChanged: normalizeCamera2Settings()
            onRawCaptureFocusModeChanged: normalizeCamera2Settings()
            onRawCaptureJpegQualityChanged: {
                // Save edits immediately; startup restoration and Simple overrides are not edits.
                if (globalSettings.advancedMode && _lastAppliedAdvancedMode && !_normalizingCamera2Settings)
                    globalSettings.advancedRawCaptureJpegQuality = modeSettings.rawCaptureJpegQuality
            }

            Component.onCompleted: {
                // Every Advanced capture setting is saved as soon as it is
                // edited (JPEG quality has its own handler below), otherwise
                // the next start restores the previous backup.
                var saved = ["rawCaptureRotation"]
                for (var key in SimpleMode.schema) saved.push(SimpleMode.schema[key][0])
                saved.forEach(function(property) {
                    if (property === "rawCaptureJpegQuality") return
                    modeSettings[property + "Changed"].connect(function() { saveAdvancedSetting(property) })
                })
                rawCaptureIso = settingsDefaults["rawCaptureIso"]
                rawCaptureShutterNs = settingsDefaults["rawCaptureShutterNs"]
                if (rawCaptureScene === "none") {
                    rawCaptureScene = "manual"
                }
                normalizeCamera2Settings()
                if (aspectRatio === -1) {
                    if (globalSettings.captureMode === "image") {
                        aspectRatio = CameraConfigs.AspectRatio_4_3
                    } else {
                        aspectRatio = CameraConfigs.AspectRatio_16_9
                    }
                }
            }
        }
    }

    function saveAdvancedSetting(property) {
        // Edits only: startup restoration, normalisation and Simple overrides are not.
        if (globalSettings.advancedMode && _lastAppliedAdvancedMode && !_normalizingCamera2Settings)
            globalSettings["advanced" + property.charAt(0).toUpperCase() + property.slice(1)] = modeSettings[property]
    }

    function applyAdvancedMode() {
        if (_normalizingCamera2Settings) return
        _normalizingCamera2Settings = true
        try {
            var properties = ["rawCaptureRotation"]
            for (var key in SimpleMode.schema) properties.push(SimpleMode.schema[key][0])
            for (var i = 0; i < properties.length; ++i) {
                var property = properties[i]
                var saved = "advanced" + property.charAt(0).toUpperCase() + property.slice(1)
                if (globalSettings.advancedMode) {
                    modeSettings[property] = globalSettings[saved]
                } else if (_lastAppliedAdvancedMode) {
                    // Never overwrite Advanced backups when starting in Simple mode.
                    globalSettings[saved] = modeSettings[property]
                }
            }
            modeSettings.rawCaptureIso = 0
            modeSettings.rawCaptureShutterNs = "0"
            _lastAppliedAdvancedMode = globalSettings.advancedMode
        } finally {
            _normalizingCamera2Settings = false
        }
        normalizeCamera2Settings()
    }

    function applySimpleModeSettings() {
        var overrides = camera2Capabilities.camera2SimpleModeOverrides(deviceId)
        var defaults = {}
        for (var property in settingsDefaults) defaults[property] = settingsDefaults[property]
        defaults.rawCaptureScene = "hdr"
        // Normal mode focuses by itself, all the time (a tap picks the
        // spot). "auto" is one scan per photo, Pro's choice; a camera
        // without continuous autofocus falls back to it below.
        defaults.rawCaptureFocusMode = "continuous"
        // Normal mode renders every photo with ProCam's own pipeline: HDR
        // merges a burst, HDR off renders one RAW frame. A device profile can
        // still ask for the HAL's JPEG.
        if (camera2CaptureFormatModel().indexOf("raw") >= 0) {
            defaults.camera2CaptureFormat = "raw"
            defaults.rawCaptureRawFormat = "raw16"
        }
        // Resolve format before querying format-dependent size and RAW models.
        modeSettings.camera2CaptureFormat = SimpleMode.select("capture_format", overrides,
                    defaults.camera2CaptureFormat, camera2CaptureFormatModel())
        modeSettings.rawCaptureRawFormat = SimpleMode.select("raw_format", overrides,
                    defaults.rawCaptureRawFormat, rawCaptureRawFormatModel())
        defaults.rawCaptureSize = camera2PreferredCaptureSize(modeSettings.camera2CaptureFormat)
                                 || settingsDefaults.rawCaptureSize
        var choices = {
            capture_format: camera2CaptureFormatModel(),
            raw_format: rawCaptureRawFormatModel(),
            capture_size: camera2SizeModel(modeSettings.camera2CaptureFormat),
            scene: camera2SceneModel(),
            speed_mode: camera2SpeedModel(),
            focus_mode: camera2FocusModeModel(),
            focus_distance_diopters: camera2FocusDistanceModel(),
            focus_timeout: rawCaptureFocusTimeoutModel(),
            focus_failure: ["capture", "abort"],
            exposure_multiplier: rawCaptureExposureModel(),
            iso: camera2IsoModel(),
            shutter_ns: camera2ShutterModel(),
            noise_reduction: camera2NoiseReductionModel(),
            bracket: camera2BracketModel(),
            render_engine: modeSettings.rawCaptureRawFormat === "raw10"
                           ? ["enhanced", "internal"] : rawRenderEngineModel()
        }
        // Unsupported HDR must fall back to the ordinary scene, not another scene effect.
        if (choices.scene.indexOf(defaults.rawCaptureScene) < 0) defaults.rawCaptureScene = "manual"
        var values = SimpleMode.resolve(defaults, overrides, choices)
        for (var name in values) modeSettings[name] = values[name]
        // Simple exposure is always automatic, regardless of legacy profile values.
        modeSettings.rawCaptureIso = 0
        modeSettings.rawCaptureShutterNs = "0"
        modeSettings.rawCaptureExposure = "1.0"
        modeSettings.rawCaptureBracket = "off"
    }

    function captureModeIcon(mode) {
        switch (mode) {
        case "image": return "image://theme/icon-camera-camera-mode"
        case "video": return "image://theme/icon-camera-video"
        default:  return ""
        }
    }

    function exposureText(exposure) {
        switch (exposure) {
        case -4: return "-2"
        case -3: return "-1.5"
        case -2: return "-1"
        case -1: return "-0.5"
        case 0:  return ""
        case 1:  return "+0.5"
        case 2:  return "+1"
        case 3:  return "+1.5"
        case 4:  return "+2"
        }
    }

    function timerIcon(timer) {
        return timer > 0
                ? "image://theme/icon-camera-timer-" + timer + "s"
                : "image://theme/icon-camera-timer"
    }

    function timerText(timer) {
        if (timer > 0) {
            //% "%1 second delay"
            return qsTrId("procam-timer-delay").arg(timer)
        }
        //% "No delay"
        return qsTrId("procam-timer-no-delay")
    }

    function rawCaptureSizeText(size) {
        //% "Size %1"
        return qsTrId("procam-capture-size").arg(size)
    }

    function camera2SizeModel(format, rawFormat) {
        void camera2RawRevision
        if (format === "raw") {
            var rawSizes = camera2Capabilities.camera2RawSizeModel(
                        deviceId, rawFormat || modeSettings.rawCaptureRawFormat)
            return rawSizes.length > 0 ? rawSizes
                                       : camera2Capabilities.camera2RawSizeModel(
                                             deviceId, "raw16")
        }
        // JPEG mode renders the burst stream (camera2JpegFromRaw), so only
        // its sizes take effect; the HAL's JPEG sizes are the fallback.
        var burstSizes = camera2Capabilities.camera2BurstSizeModel(deviceId)
        return burstSizes.length > 0 ? burstSizes
                                     : camera2Capabilities.camera2JpegSizeModel(deviceId)
    }

    function camera2PreferredCaptureSize(format) {
        void camera2RawRevision
        return camera2Capabilities.camera2PreferredCaptureSize(
                    deviceId, format || modeSettings.camera2CaptureFormat)
    }

    function camera2WarmCaptureSize() {
        void camera2RawRevision
        return camera2Capabilities.camera2WarmCaptureSize(deviceId)
    }

    function camera2WarmJpegCaptureSupported(size) {
        return camera2Capabilities.camera2WarmJpegCaptureSupported(deviceId, size)
    }

    function camera2WarmRawCaptureSupported(size) {
        void camera2RawRevision
        return camera2Capabilities.camera2WarmRawCaptureSupported(deviceId, size)
    }

    // JPEG mode renders single shots from a preview RAW16 frame with
    // ProCam's own pipeline, like HDR and RAW mode (the HAL's JPEG is far
    // softer); the HAL's JPEG is only the fallback without a RAW16 stream.
    function camera2JpegFromRaw(cameraId) {
        void camera2RawRevision
        return modeSettings.camera2CaptureFormat === "jpeg"
                && camera2Capabilities.camera2BurstRawSize(cameraId !== undefined ? cameraId : deviceId, "") !== ""
    }

    // HDR burst input: "raw16", or "yuv" for cameras without RAW output.
    function camera2BurstFormat(cameraId) {
        void camera2RawRevision
        return camera2Capabilities.camera2BurstFormat(cameraId !== undefined ? cameraId : deviceId)
    }

    // Photo session frame rate cap (CameraExtensions.camera2PhotoMaxFps),
    // 0 for none.
    function camera2PhotoMaxFps(cameraId) {
        void camera2RawRevision
        return camera2Capabilities.camera2PhotoMaxFps(cameraId !== undefined ? cameraId : deviceId)
    }

    // Pass the camera id from bindings so they re-evaluate on camera changes.
    function camera2BurstSupported(cameraId) {
        void camera2RawRevision
        return camera2Capabilities.camera2BurstSupported(cameraId !== undefined ? cameraId : deviceId)
    }

    // JPEG quality for the capture paths: HEIC photos are converted from a
    // JPEG written at full quality, and get the chosen quality as HEIC.
    function photoJpegQuality() {
        return globalSettings.photoFormat === "heic" ? 100 : modeSettings.rawCaptureJpegQuality
    }

    function camera2FlashSupported(cameraId) {
        return camera2Capabilities.camera2FlashSupported(cameraId !== undefined ? cameraId : deviceId)
    }

    function camera2BurstRawSize() {
        void camera2RawRevision
        // The size picked in RAW and JPEG mode (camera2SizeModel offers
        // burst sizes there); the largest one if it cannot stream.
        return camera2Capabilities.camera2BurstRawSize(deviceId, modeSettings.rawCaptureSize)
    }

    function camera2PreferredPreviewSize(cameraId, large) {
        return camera2Capabilities.camera2PreferredPreviewSize(cameraId, large !== false)
    }

    function camera2VideoPreviewSize(cameraId) {
        return camera2Capabilities.camera2VideoPreviewSize(cameraId)
    }

    function camera2VideoResolutions(cameraId) {
        return camera2Capabilities.camera2VideoResolutions(cameraId)
    }

    function camera2VideoFrameRates(cameraId, resolution) {
        return camera2Capabilities.camera2VideoFrameRates(cameraId, resolution)
    }

    // Frame size for a camera2VideoResolution key; 1080p for anything else.
    function camera2VideoSize(resolution) {
        return resolution === "2160p" ? Qt.size(3840, 2160)
             : resolution === "1440p" ? Qt.size(2560, 1440)
             : resolution === "720p" ? Qt.size(1280, 720)
             : Qt.size(1920, 1080)
    }

    // Encoder bitrate (bit/s) for a camera2Video recording: the full rate for
    // the size, codec and frame rate, times `scale` (camera2VideoBitrateScale;
    // anything outside 0..1 counts as 1). HEVC needs about 30% fewer bits for
    // the same picture; larger frames need fewer bits per pixel (Android's
    // camera profiles alike: 12 Mbit/s for 720p). Twice the frames need
    // about half as many bits again: 1.5 times the rate at 60 fps, 2.25 at
    // 120. Slow motion is encoded as it is recorded, 120 frames a second,
    // and plays four times slower: three times the rate leaves the played
    // file three quarters of a normal recording's. 60 Mbit/s is the most the
    // Jolla Phone 2's encoders take.
    function camera2VideoBitrate(resolution, codec, scale, frameRate) {
        var full = (resolution === "2160p" ? 48000000 : resolution === "1440p" ? 32000000
                    : resolution === "720p" ? 12000000 : 20000000)
                * (codec === "hevc" ? 0.7 : 1)
                * (frameRate === "slow" ? 3 : frameRate === "120" ? 2.25 : frameRate === "60" ? 1.5 : 1)
        return Math.round(Math.min(full, 60000000) * (scale > 0 && scale <= 1 ? scale : 1))
    }

    function camera2PreviewOrientation(cameraId, fallback) {
        return camera2Capabilities.camera2PreviewOrientation(cameraId, fallback)
    }

    function camera2PreviewMirror(cameraId, fallback) {
        return camera2Capabilities.camera2PreviewMirror(cameraId, fallback)
    }

    function camera2SceneModel() {
        return camera2Capabilities.camera2SceneModel(deviceId)
    }

    function camera2NoiseReductionModel() {
        return camera2Capabilities.camera2NoiseReductionModel(deviceId)
    }

    function camera2BracketModel() {
        void camera2RawRevision
        return mode.camera2CaptureFormat === "jpeg" ? ["off"]
                : camera2Capabilities.camera2BracketModel(deviceId)
    }

    function rawCaptureBracketText(mode) {
        //% "Bracket %1"
        return qsTrId("procam-bracket-value").arg(rawCaptureBracketLabel(mode))
    }

    function rawCaptureBracketLabel(mode) {
        switch (mode) {
        case "ev3":
            //% "6-stop pair"
            return qsTrId("procam-bracket-6-stop-pair")
        case "ev2":
            //% "4-stop pair"
            return qsTrId("procam-bracket-4-stop-pair")
        case "ev1":
            //% "2-stop pair"
            return qsTrId("procam-bracket-2-stop-pair")
        default:
            //% "Off"
            return qsTrId("procam-common-off")
        }
    }

    function camera2HalNoiseReduction(mode) {
        return mode
    }

    function normalizeCamera2Settings() {
        if (_normalizingCamera2Settings) return
        _normalizingCamera2Settings = true
        try {
            if (!globalSettings.advancedMode) applySimpleModeSettings()
            var captureFormats = camera2CaptureFormatModel()
            if (captureFormats.length > 0 && captureFormats.indexOf(modeSettings.camera2CaptureFormat) < 0)
                modeSettings.camera2CaptureFormat = captureFormats[0]
            var rawFormats = rawCaptureRawFormatModel()
            if (rawFormats.indexOf(modeSettings.rawCaptureRawFormat) < 0) {
                modeSettings.rawCaptureRawFormat = rawFormats.length > 0
                        ? rawFormats[0] : settingsDefaults["rawCaptureRawFormat"]
                if (globalSettings.advancedMode)
                    globalSettings.advancedRawCaptureRawFormat = modeSettings.rawCaptureRawFormat
            }
            var sizes = camera2SizeModel(modeSettings.camera2CaptureFormat)
            var preferredSize = camera2PreferredCaptureSize(modeSettings.camera2CaptureFormat)
            if (sizes.length > 0 && sizes.indexOf(modeSettings.rawCaptureSize) < 0) {
                modeSettings.rawCaptureSize = sizes.indexOf(preferredSize) >= 0
                        ? preferredSize : sizes[0]
            } else if (globalSettings.advancedMode && sizes.length > 0 &&
                       modeSettings.rawCaptureSize === settingsDefaults["rawCaptureSize"] &&
                       sizes.indexOf(preferredSize) >= 0) {
                modeSettings.rawCaptureSize = preferredSize
            }
            if (camera2SpeedModel().indexOf(modeSettings.rawCaptureSpeedMode) < 0) {
                modeSettings.rawCaptureSpeedMode = settingsDefaults["rawCaptureSpeedMode"]
            }
            if (modeSettings.rawCaptureIso === undefined ||
                    modeSettings.rawCaptureIso === null) {
                modeSettings.rawCaptureIso = settingsDefaults["rawCaptureIso"]
            }
            if (!modeSettings.rawCaptureShutterNs) {
                modeSettings.rawCaptureShutterNs = settingsDefaults["rawCaptureShutterNs"]
            }
            var isoModel = camera2IsoModel()
            var isoIndex = isoModel.indexOf(modeSettings.rawCaptureIso)
            if (isoIndex < 0) {
                isoIndex = isoModel.indexOf(parseInt(modeSettings.rawCaptureIso))
            }
            if (!globalSettings.advancedMode)
                modeSettings.rawCaptureIso = isoIndex >= 0 ? isoModel[isoIndex] : 0
            var shutterModel = camera2ShutterModel()
            var requestedShutterNs = parseInt(modeSettings.rawCaptureShutterNs)
            var shutterIndex = shutterModel.indexOf(String(modeSettings.rawCaptureShutterNs))
            if (shutterIndex < 0) {
                shutterIndex = shutterModel.indexOf(modeSettings.rawCaptureShutterNs)
            }
            if (shutterIndex >= 0) {
                modeSettings.rawCaptureShutterNs = shutterModel[shutterIndex]
            } else if (!globalSettings.advancedMode && requestedShutterNs > 0 && shutterModel.length > 1) {
                modeSettings.rawCaptureShutterNs = shutterModel[shutterModel.length - 1]
                console.log("Shutter limited to " +
                            rawCaptureShutterLabel(modeSettings.rawCaptureShutterNs))
            } else if (!globalSettings.advancedMode) {
                modeSettings.rawCaptureShutterNs = settingsDefaults["rawCaptureShutterNs"]
            }
            var focusModel = camera2FocusModeModel()
            if (focusModel.indexOf(modeSettings.rawCaptureFocusMode) < 0) {
                modeSettings.rawCaptureFocusMode = focusModel[0]
            }
            var distances = modeSettings.rawCaptureFocusMode === "manual"
                    ? camera2ManualFocusDistanceModel() : camera2FocusDistanceModel()
            if (distances.indexOf(modeSettings.rawCaptureFocusDistance) < 0) {
                modeSettings.rawCaptureFocusDistance = distances.length ? distances[0] : "0"
            }
            var focusTimeoutModel = rawCaptureFocusTimeoutModel()
            if (focusTimeoutModel.indexOf(modeSettings.rawCaptureFocusTimeout) < 0) {
                modeSettings.rawCaptureFocusTimeout = focusTimeoutModel.indexOf(settingsDefaults["rawCaptureFocusTimeout"]) >= 0
                        ? settingsDefaults["rawCaptureFocusTimeout"] : focusTimeoutModel[0]
            }
            var exposureModel = rawCaptureExposureModel()
            if (exposureModel.indexOf(modeSettings.rawCaptureExposure) < 0) {
                modeSettings.rawCaptureExposure = exposureModel.indexOf(settingsDefaults["rawCaptureExposure"]) >= 0
                        ? settingsDefaults["rawCaptureExposure"] : exposureModel[0]
            }
            var rotationModel = rawCaptureRotationModel()
            if (rotationModel.indexOf(modeSettings.rawCaptureRotation) < 0) {
                modeSettings.rawCaptureRotation = rotationModel.indexOf(settingsDefaults["rawCaptureRotation"]) >= 0
                        ? settingsDefaults["rawCaptureRotation"] : rotationModel[0]
            }
            if (camera2SceneModel().indexOf(modeSettings.rawCaptureScene) < 0) {
                modeSettings.rawCaptureScene = "manual"
            }
            if (camera2NoiseReductionModel().indexOf(modeSettings.rawCaptureNoiseReduction) < 0) {
                // HAL noise reduction (FAST keeps the preview frame rate) when available.
                modeSettings.rawCaptureNoiseReduction =
                        camera2NoiseReductionModel().indexOf(settingsDefaults["rawCaptureNoiseReduction"]) >= 0
                        ? settingsDefaults["rawCaptureNoiseReduction"] : 0
            }
            if (camera2BracketModel().indexOf(modeSettings.rawCaptureBracket) < 0) {
                modeSettings.rawCaptureBracket = settingsDefaults["rawCaptureBracket"]
            }
            if (rawRenderEngineModel().indexOf(modeSettings.rawRenderEngine) < 0) {
                modeSettings.rawRenderEngine = settingsDefaults["rawRenderEngine"]
            }
        } finally {
            _normalizingCamera2Settings = false
        }
    }

    function camera2CaptureFormatText(format) {
        if (format === "jpeg") {
            //% "Direct JPEG"
            return qsTrId("procam-capture-format-direct-jpeg")
        }
        //% "RAW render"
        return qsTrId("procam-capture-format-raw-render")
    }

    function camera2CaptureFormatModel() {
        void camera2RawRevision
        return camera2Capabilities.camera2CaptureFormatModel(deviceId)
    }

    function camera2LensModel() {
        var model = camera2Capabilities.camera2LensModel(deviceId)
        var lenses = []
        for (var i = 0; i < model.length; ++i) {
            if (model[i] !== globalSettings.frontFacingDeviceId) {
                lenses.push(model[i])
            }
        }
        if (lenses.length > 0) {
            return lenses
        }
        return model.length > 0 ? model : [ deviceId ]
    }

    // Camera2 ids by role ({front, main, ultrawide, tele}, "" where missing), with
    // Qt Multimedia's front camera as the fallback for bridges that do not
    // report lens facing.
    function camera2CameraRoles() {
        var roles = camera2Capabilities.camera2CameraRoles()
        var ids = camera2Capabilities.camera2LensModel(deviceId)
        if (!roles.front && ids.indexOf(globalSettings.frontFacingDeviceId) >= 0) {
            roles.front = globalSettings.frontFacingDeviceId
        }
        if (!roles.main) {
            roles.main = ids.indexOf(globalSettings.previousBackFacingDeviceId) >= 0
                    && globalSettings.previousBackFacingDeviceId !== roles.front
                    ? globalSettings.previousBackFacingDeviceId : (ids.length > 0 ? ids[0] : "0")
        }
        return roles
    }

    function camera2LensFacing(cameraId) {
        return camera2Capabilities.camera2LensFacing(cameraId || deviceId)
    }

    function camera2LensLabel(cameraId) {
        return camera2Capabilities.camera2LensLabel(cameraId || deviceId)
    }

    function camera2SpeedModel() {
        return [ "fast", "balanced" ]
    }

    function rawCaptureSpeedText(mode) {
        //% "Speed %1"
        return qsTrId("procam-capture-speed").arg(rawCaptureSpeedLabel(mode))
    }

    function rawCaptureSpeedLabel(mode) {
        switch (mode) {
        case "fast":
            //% "Fast"
            return qsTrId("procam-common-fast")
        default:
            //% "Balanced"
            return qsTrId("procam-capture-speed-balanced")
        }
    }

    function rawCaptureFocusModeText(mode) {
        switch (mode) {
        case "auto":
            //% "Focus auto"
            return qsTrId("procam-focus-auto")
        case "continuous":
            //% "Focus continuous"
            return qsTrId("procam-focus-continuous")
        case "manual":
            //% "Focus manual"
            return qsTrId("procam-focus-manual-mode")
        case "infinity":
            //% "Focus infinity"
            return qsTrId("procam-focus-infinity-mode")
        case "none":
            //% "Focus none"
            return qsTrId("procam-focus-none")
        default:
            //% "Focus %1"
            return qsTrId("procam-focus-value").arg(mode)
        }
    }

    function rawCaptureFocusDistanceText(distance) {
        //% "Focus %1"
        return qsTrId("procam-focus-value").arg(rawCaptureFocusDistanceLabel(distance))
    }

    function rawCaptureFocusDistanceLabel(distance) {
        var diopters = parseFloat(distance)
        if (!diopters || diopters <= 0) {
            //% "Infinity"
            return qsTrId("procam-focus-infinity")
        }

        var meters = 1.0 / diopters
        return meters >= 1.0
                ? meters.toFixed(meters >= 10 ? 0 : 1) + " m"
                : Math.round(meters * 100) + " cm"
    }

    function camera2FocusDistanceModel() {
        return camera2Capabilities.camera2FocusDistanceModel(deviceId)
    }

    function camera2ManualFocusDistanceModel() {
        return camera2FocusDistanceModel().filter(function(value) { return Number(value) > 0 })
    }

    function camera2FocusModeModel() {
        var values = camera2Capabilities.camera2FocusModeModel(deviceId).filter(function(value) {
            return value !== "none"
        })
        // Keep the internal no-focus fallback for fixed-focus or unavailable cameras.
        return values.length ? values : ["none"]
    }

    function camera2SelectableFocusModeModel() {
        return camera2FocusModeModel().filter(function(value) { return value !== "none" })
    }

    function rawCaptureTimeoutText(timeout) {
        //% "Capture %1 s"
        return qsTrId("procam-capture-timeout").arg(timeout)
    }

    function rawCaptureFocusTimeoutText(timeout) {
        //% "AF %1 s"
        return qsTrId("procam-focus-timeout").arg(timeout)
    }

    function rawCaptureFocusFailureText(policy) {
        if (policy === "abort") {
            //% "AF abort"
            return qsTrId("procam-focus-failure-abort")
        }
        //% "AF capture"
        return qsTrId("procam-focus-failure-capture")
    }

    function rawCaptureExposureText(exposure) {
        //% "Exposure x%1"
        return qsTrId("procam-exposure-multiplier").arg(exposure)
    }

    function rawCaptureExposureModel() {
        return camera2Capabilities.rawCaptureExposureModel(deviceId)
    }

    function rawCaptureFocusTimeoutModel() {
        return camera2Capabilities.rawCaptureFocusTimeoutModel(deviceId)
    }

    function rawCaptureIsoText(iso) {
        if (iso > 0) {
            //% "ISO %1"
            return qsTrId("procam-iso-value").arg(iso)
        }
        //% "ISO auto"
        return qsTrId("procam-iso-auto")
    }

    function rawCaptureShutterText(shutterNs) {
        //% "Shutter %1"
        return qsTrId("procam-shutter-value").arg(rawCaptureShutterLabel(shutterNs))
    }

    function rawCaptureShutterLabel(shutterNs) {
        switch (shutterNs) {
        case "100000": return "1/10000"
        case "250000": return "1/4000"
        case "500000": return "1/2000"
        case "1000000": return "1/1000"
        case "2000000": return "1/500"
        case "4000000": return "1/250"
        case "8333333": return "1/120"
        case "16666667": return "1/60"
        case "33333333": return "1/30"
        case "66666667": return "1/15"
        case "125000000": return "1/8"
        case "250000000": return "1/4"
        case "400000000": return "0.4s"
        case "500000000": return "1/2"
        case "1000000000": return "1s"
        case "2000000000": return "2s"
        case "4000000000": return "4s"
        case "8000000000": return "8s"
        case "16000000000": return "16s"
        default:
            var ns = parseInt(shutterNs)
            if (ns > 0) {
                return ns < 1000000000
                        ? "1/" + Math.round(1000000000 / ns)
                        : (ns / 1000000000).toFixed(ns % 1000000000 === 0 ? 0 : 1) + "s"
            }
            //% "Auto"
            return qsTrId("procam-common-auto")
        }
    }

    function camera2IsoModel() {
        return camera2Capabilities.camera2IsoModel(deviceId)
    }

    function camera2ShutterModel() {
        return camera2Capabilities.camera2ShutterModel(deviceId)
    }

    function camera2MaximumZoom() {
        return camera2Capabilities.camera2MaximumZoom(deviceId)
    }

    function rawCaptureApertureText(aperture) {
        if (aperture > 0) {
            //% "Aperture f/%1"
            return qsTrId("procam-aperture-value").arg(rawCaptureApertureLabel(aperture))
        }
        //% "Aperture auto"
        return qsTrId("procam-aperture-auto")
    }

    function rawCaptureApertureLabel(aperture) {
        if (aperture > 0)
            return (aperture / 10).toFixed(1)
        //% "Auto"
        return qsTrId("procam-common-auto")
    }

    function rawCaptureNoiseReductionText(mode) {
        //% "Noise %1"
        return qsTrId("procam-noise-value").arg(rawCaptureNoiseReductionLabel(mode))
    }

    function rawCaptureNoiseReductionLabel(mode) {
        switch (mode) {
        case 1:
            //% "Fast"
            return qsTrId("procam-common-fast")
        case 2:
            //% "High"
            return qsTrId("procam-noise-high")
        case 3:
            //% "Minimal"
            return qsTrId("procam-noise-minimal")
        case 4:
            //% "ZSL"
            return qsTrId("procam-noise-zsl")
        default:
            //% "Off"
            return qsTrId("procam-common-off")
        }
    }

    function rawCaptureJpegQualityText(quality) {
        //% "JPEG %1"
        return qsTrId("procam-jpeg-quality").arg(quality)
    }

    function rawCaptureRotationText(rotation) {
        //% "Rotate %1"
        return qsTrId("procam-rotation-value").arg(rotation)
    }

    function rawCaptureRotationModel(mode) {
        var effectiveMode = mode || (!globalSettings.advancedMode
                                     ? "simple"
                                     : modeSettings.camera2CaptureFormat)
        return camera2Capabilities.rawCaptureRotationModel(
                    deviceId, effectiveMode)
    }

    function rawCaptureSceneText(scene) {
        //% "Scene %1"
        return qsTrId("procam-scene-value").arg(rawCaptureSceneLabel(scene))
    }

    function rawCaptureSceneLabel(scene) {
        switch (scene) {
        case "manual":
            //% "Manual"
            return qsTrId("procam-common-manual")
        case "portrait":
            //% "Portrait"
            return qsTrId("procam-scene-portrait")
        case "landscape":
            //% "Landscape"
            return qsTrId("procam-scene-landscape")
        case "sport":
            //% "Sport"
            return qsTrId("procam-scene-sport")
        case "night":
            //% "Night"
            return qsTrId("procam-scene-night")
        case "auto":
            //% "Auto"
            return qsTrId("procam-common-auto")
        case "action":
            //% "Action"
            return qsTrId("procam-scene-action")
        case "night-portrait":
            //% "Night portrait"
            return qsTrId("procam-scene-night-portrait")
        case "theatre":
            //% "Theatre"
            return qsTrId("procam-scene-theatre")
        case "beach":
            //% "Beach"
            return qsTrId("procam-scene-beach")
        case "snow":
            //% "Snow"
            return qsTrId("procam-scene-snow")
        case "sunset":
            //% "Sunset"
            return qsTrId("procam-scene-sunset")
        case "steady-photo":
            //% "Steady photo"
            return qsTrId("procam-scene-steady-photo")
        case "fireworks":
            //% "Fireworks"
            return qsTrId("procam-scene-fireworks")
        case "party":
            //% "Party"
            return qsTrId("procam-scene-party")
        case "candlelight":
            //% "Candlelight"
            return qsTrId("procam-scene-candlelight")
        case "barcode":
            //% "Barcode"
            return qsTrId("procam-scene-barcode")
        case "face-priority":
            //% "Face priority"
            return qsTrId("procam-scene-face-priority")
        case "hdr": return "HDR"
        default: return scene
        }
    }

    function rawCaptureProgressiveJpegText(enabled) {
        if (enabled) {
            //% "Progressive JPEG"
            return qsTrId("procam-jpeg-progressive")
        }
        //% "Standard JPEG"
        return qsTrId("procam-jpeg-standard")
    }

    function rawRenderEngineModel() {
        return [ "enhanced", "internal", "fastjpeg" ]
    }

    function rawRenderEngineText(engine) {
        switch (engine) {
        case "enhanced":
            //% "Enhanced renderer"
            return qsTrId("procam-renderer-enhanced")
        case "fastjpeg":
            //% "Fast JPEG converter"
            return qsTrId("procam-renderer-fast-jpeg")
        default:
            //% "Internal renderer"
            return qsTrId("procam-renderer-internal")
        }
    }

    function rawRenderEngineLabel(engine) {
        switch (engine) {
        case "enhanced":
            //% "Enhanced"
            return qsTrId("procam-renderer-enhanced-short")
        case "fastjpeg":
            //% "Fast JPEG"
            return qsTrId("procam-renderer-fast-jpeg-short")
        default:
            //% "Internal"
            return qsTrId("procam-renderer-internal-short")
        }
    }

    function rawCaptureRawFormatModel() {
        return camera2Capabilities.rawCaptureRawFormatModel(deviceId)
    }

    function rawCaptureRawFormatText(format) {
        if (format === "raw10") {
            //% "RAW10 packed"
            return qsTrId("procam-raw10-packed")
        }
        return "RAW16"
    }

    function rawCaptureRawFormatLabel(format) {
        return format === "raw10" ? "RAW10" : "RAW16"
    }

    function rawCaptureColorTemperatureText(temperature) {
        if (temperature > 0) {
            //% "WB %1 K"
            return qsTrId("procam-wb-temperature").arg(temperature)
        }
        //% "Auto WB"
        return qsTrId("procam-wb-auto")
    }

    function rawCaptureColorTintText(tint) {
        //% "Tint %1"
        return qsTrId("procam-tint-value").arg(tint)
    }

    function colorFiltersIcon(enabled) {
        return "image://theme/icon-camera-filter-" + (enabled ? "on" : "off")
    }

    function colorFiltersEnabledText(enabled) {
        if (enabled) {
            //% "Color filters on"
            return qsTrId("procam-color-filters-on")
        }
        //% "Color filters off"
        return qsTrId("procam-color-filters-off")
    }

    function isoText(iso) {
        if (iso == 0) {
            //% "Light sensitivity - Automatic"
            return qsTrId("procam-iso-automatic")
        } else {
            //% "Light sensitivity - ISO %1"
            return qsTrId("procam-iso-sensitivity").arg(iso)
        }
    }

    function meteringModeIcon(mode) {
        switch (mode) {
        case Camera.MeteringMatrix:  return "image://theme/icon-camera-metering-matrix"
        case Camera.MeteringAverage: return "image://theme/icon-camera-metering-weighted"
        case Camera.MeteringSpot:    return "image://theme/icon-camera-metering-spot"
        }
    }

    function exposureModeIcon(exposureMode) {
        switch (exposureMode) {
        case Camera.ExposureManual:         return "image://theme/icon-camera-mode-automatic"
        case Camera.ExposurePortrait:       return "image://theme/icon-camera-mode-portrait"
        case Camera.ExposureNight:          return "image://theme/icon-camera-mode-night"
        case Camera.ExposureSports:         return "image://theme/icon-camera-mode-sports"
        case Camera.ExposureHDR:            return "image://theme/icon-camera-mode-hdr"
        default:
            return "" // not supported
        }
    }

    function exposureModeText(exposureMode) {
        switch (exposureMode) {
        case Camera.ExposureManual:
            //% "Automatic exposure"
            return qsTrId("procam-exposure-automatic")
        case Camera.ExposurePortrait:
            //% "Portrait exposure"
            return qsTrId("procam-exposure-portrait")
        case Camera.ExposureNight:
            //% "Night exposure"
            return qsTrId("procam-exposure-night")
        case Camera.ExposureSports:
            //% "Sports exposure"
            return qsTrId("procam-exposure-sports")
        case Camera.ExposureHDR:
            //% "HDR exposure"
            return qsTrId("procam-exposure-hdr")
        default:
            return "" // not supported
        }
    }

    function flashIcon(flash) {
        switch (flash) {
        case Camera.FlashAuto:              return "image://theme/icon-camera-flash-automatic"
        case Camera.FlashOff:               return "image://theme/icon-camera-flash-off"
        case Camera.FlashTorch:
        case Camera.FlashOn:                return "image://theme/icon-camera-flash-on"
        // JB#54201: Red-eye mode does not work
        // case Camera.FlashRedEyeReduction:   return "image://theme/icon-camera-flash-redeye"
        default:
            return "" // not supported
        }
    }

    function flashText(flash) {
        switch (flash) {
        case Camera.FlashAuto:
            //% "Flash automatic"
            return qsTrId("procam-flash-automatic")
        case Camera.FlashOff:
            //% "Flash disabled"
            return qsTrId("procam-flash-disabled")
        case Camera.FlashOn:
            //% "Flash enabled"
            return qsTrId("procam-flash-enabled")
        case Camera.FlashTorch:
            //% "Flash on"
            return qsTrId("procam-flash-on")
        case Camera.FlashRedEyeReduction:
            //% "Flash red eye"
            return qsTrId("procam-flash-red-eye")
        default:
            return "" // not supported
        }
    }

    function whiteBalanceIcon(balance) {
        switch (balance) {
        case CameraImageProcessing.WhiteBalanceAuto:        return "image://theme/icon-camera-wb-automatic"
        case CameraImageProcessing.WhiteBalanceSunlight:    return "image://theme/icon-camera-wb-sunny"
        case CameraImageProcessing.WhiteBalanceCloudy:      return "image://theme/icon-camera-wb-cloudy"
        // case CameraImageProcessing.WhiteBalanceShade:       return "image://theme/icon-camera-wb-shade"
        // case CameraImageProcessing.WhiteBalanceSunset:      return "image://theme/icon-camera-wb-sunset"
        case CameraImageProcessing.WhiteBalanceFluorescent: return "image://theme/icon-camera-wb-fluorecent"
        case CameraImageProcessing.WhiteBalanceTungsten:    return "image://theme/icon-camera-wb-tungsten"
        default:
            return "" // not supported
        }
    }

    function whiteBalanceText(balance) {
        switch (balance) {
        case CameraImageProcessing.WhiteBalanceAuto:
            //% "Automatic"
            return qsTrId("procam-wb-automatic")
        case CameraImageProcessing.WhiteBalanceSunlight:
            //% "Sunny"
            return qsTrId("procam-wb-sunny")
        case CameraImageProcessing.WhiteBalanceCloudy:
            //% "Cloudy"
            return qsTrId("procam-wb-cloudy")
        case CameraImageProcessing.WhiteBalanceShade:
            //% "Shade"
            return qsTrId("procam-wb-shade")
        case CameraImageProcessing.WhiteBalanceSunset:
            //% "Sunset"
            return qsTrId("procam-wb-sunset")
        case CameraImageProcessing.WhiteBalanceFluorescent:
            //% "Fluorescent"
            return qsTrId("procam-wb-fluorescent")
        case CameraImageProcessing.WhiteBalanceTungsten:
            //% "Tungsten"
            return qsTrId("procam-wb-tungsten")
        default:
            return "" // not supported
        }
    }

    function colorFilterText(filter) {
        switch (filter) {
        case CameraImageProcessing.ColorFilterNone:
            //% "Normal"
            return qsTrId("procam-filter-normal")
        case CameraImageProcessing.ColorFilterGrayscale:
            //% "Grayscale"
            return qsTrId("procam-filter-grayscale")
        case CameraImageProcessing.ColorFilterNegative:
            //% "Negative"
            return qsTrId("procam-filter-negative")
        case CameraImageProcessing.ColorFilterSolarize:
            //% "Solarize"
            return qsTrId("procam-filter-solarize")
        case CameraImageProcessing.ColorFilterSepia:
            //% "Sepia"
            return qsTrId("procam-filter-sepia")
        case CameraImageProcessing.ColorFilterPosterize:
            //% "Posterize"
            return qsTrId("procam-filter-posterize")
        case CameraImageProcessing.ColorFilterWhiteboard:
            //% "Whiteboard"
            return qsTrId("procam-filter-whiteboard")
        case CameraImageProcessing.ColorFilterBlackboard:
            //% "Blackboard"
            return qsTrId("procam-filter-blackboard")
        case CameraImageProcessing.ColorFilterAqua:
            //% "Aqua"
            return qsTrId("procam-filter-aqua")
        default:
            return "" // not supported
        }
    }

    function viewfinderGridIcon(grid) {
        switch (grid) {
        case "none": return "image://theme/icon-camera-grid-none"
        case "thirds": return "image://theme/icon-camera-grid-thirds"
        default: return ""
        }
    }

    function lensCorrectionText(on) {
        if (on) {
            //% "Lens fix on: straight lines"
            return qsTrId("procam-lens-fix-on")
        }
        //% "Lens fix off"
        return qsTrId("procam-lens-fix-off")
    }

    function viewfinderGridText(grid) {
        switch (grid) {
        case "none":
            //% "No grid"
            return qsTrId("procam-grid-none")
        case "thirds":
            //% "Thirds grid"
            return qsTrId("procam-grid-thirds")
        default: return ""
        }
    }
}
