// SPDX-FileCopyrightText: 2016 - 2024 Jolla Ltd.
// SPDX-FileCopyrightText: 2025 Jolla Mobile Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.4
import QtMultimedia 5.6
import Sailfish.Silica 1.0
import com.procam.camera 1.0
import Nemo.Configuration 1.0
import "../capture"
import "../capture/WifiQr.js" as WifiQr
import "../capture/PanoramaMath.js" as PanoramaMath

PinchArea {
    id: overlay

    property bool isPortrait
    property int deviceRotation: 90
    property real topButtonRowHeight
    property bool showCommonControls: true // any controls from here
    property bool deviceToggleEnabled
    property bool inButtonLayout

    property alias shutter: shutterContainer.children
    property alias anchorContainer: anchorContainer
    property alias container: container
    readonly property alias settingsOpacity: grid.opacity
    property bool orientationTransitionRunning
    readonly property var exposureControl: captureView ? captureView.exposureControl : null
    onDeviceRotationChanged: syncDeviceRotation()

    // Bottom edge of the floating photo-mode bar (0 when hidden).
    readonly property real floatingTopBarBottom: floatingTopBar.visible
                                                 ? floatingTopBar.y + floatingTopBar.height : 0

    // ProCam's video recorder at 60 or 120 fps or in slow motion: the camera's
    // slow-motion pipeline, which does not stabilize.
    readonly property bool videoStabilizationUnavailable: !!captureView
            && captureView._camera2VideoActive && !!captureView.camera2Viewfinder
            && captureView.camera2Viewfinder.videoFrameRateMode !== "30"
    function videoStabilizationUnavailableText() {
        var mode = captureView && captureView.camera2Viewfinder
                ? captureView.camera2Viewfinder.videoFrameRateMode : ""
        if (mode === "slow") {
            //% "No stabilization in slow motion"
            return qsTrId("procam-video-stabilization-unavailable-slow")
        } else if (mode === "120") {
            //% "No stabilization at 120 fps"
            return qsTrId("procam-video-stabilization-unavailable-120")
        }
        //% "No stabilization at 60 fps"
        return qsTrId("procam-video-stabilization-unavailable-60")
    }

    property real currentZoom: 1
    property real maximumZoom: 1
    signal zoomPresetRequested(real value)
    // A Wi-Fi network QR code was tapped (the capture overlay offers Copy
    // password and Connect).
    signal wifiCodeOpened(var network)

    // Viewfinder swipes: up/down flips front and rear (photo mode), left/right
    // switches photo and video.
    function flipCamera() {
        if (!camera2BottomDeck.active || !captureView || captureView.captureBusy || captureView.recording) return
        // Panoramas are taken with the main camera only.
        if (panoramaMode) return
        // The same flip as the deck's button, in photo and video.
        cameraSwitchButtons.flip()
    }

    // "image", "video" or "panorama" (photo mode taking a panorama).
    function selectCaptureMode(mode) {
        if (!captureView || captureView.captureBusy || captureView.recording || panoramaStarted) return
        var panorama = mode === "panorama"
        var captureMode = panorama ? "image" : mode
        if (Settings.panorama !== panorama) Settings.panorama = panorama
        if (Settings.global.captureMode !== captureMode) Settings.global.captureMode = captureMode
    }

    // The tab shown: PHOTO, VIDEO or PANORAMA.
    readonly property string captureTab: Settings.global.captureMode === "image" && Settings.panorama
                                         ? "panorama" : Settings.global.captureMode
    // Panorama mode, and a panorama under way (camera settings fixed).
    readonly property bool panoramaMode: Settings.panorama && Settings.global.captureMode === "image"
    readonly property bool panoramaStarted: !!captureView && !!captureView.panorama && captureView.panorama.started

    function evChoices() {
        if (!exposureControl) return [0]
        if (exposureControl.partial) return [-4, -3, -2, -1, 0, 1, 2, 3, 4]
        var caps = exposureControl.capabilities
        var step = Number(caps.compensation_step_ev)
        var range = caps.compensation_range || [0, 0]
        if (!(step > 0)) return [0]
        var choices = []
        // Store twice EV for compatibility with existing settings; fractions are supported.
        for (var i = Math.max(range[0], Math.ceil(-2 / step)); i <= Math.min(range[1], Math.floor(2 / step)); ++i)
            choices.push(2 * i * step)
        return choices.length ? choices : [0]
    }

    Column {
        z: 20
        anchors {
            top: parent.top
            horizontalCenter: parent.horizontalCenter
            topMargin: Theme.paddingLarge + upperHeader.labelVerticalOffset
        }
        width: parent.width * 0.8
        visible: Settings.global.showExposureStatus && overlay.exposureControl && !overlay._exposed && overlay.showCommonControls
        Label {
            width: parent.width
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            font.pixelSize: Theme.fontSizeTiny
            text: {
                if (!overlay.exposureControl)
                    return ""
                if (overlay.exposureControl.limitStatus) {
                    //% "%1 · %2 EV shortfall"
                    return qsTrId("procam-exposure-ev-shortfall")
                            .arg(overlay.exposureControl.limitStatus)
                            .arg(overlay.exposureControl.residualEv.toFixed(1))
                }
                return overlay.exposureControl.notice || overlay.exposureControl.status
            }
        }
    }

    property bool _pinchActive
    property bool topMenuOpen
    property bool _closing
    // top menu open or transitioning
    readonly property bool _exposed: topMenuOpen
                                     || _closing
                                     || verticalAnimation.running
                                     || dragArea.drag.active

    default property alias _data: container.data

    readonly property int _captureButtonLocation: overlay.isPortrait
                                                  ? Settings.global.portraitCaptureButtonLocation
                                                  : Settings.global.landscapeCaptureButtonLocation

    property real _progress: (panel.y + panel.height) / panel.height

    property real _menuItemHorizontalSpacing: Screen.sizeCategory >= Screen.Large
                                              ? Theme.paddingLarge * 2
                                              : Theme.paddingLarge
    property real _headerHeight: Screen.sizeCategory >= Screen.Large
                                 ? Theme.itemSizeMedium
                                 : Theme.itemSizeSmall + Theme.paddingMedium
    property real _safeTopMargin: Screen.hasCutouts && overlay.isPortrait
                                  ? Screen.topCutout.height + Theme.paddingMedium
                                  : 0
    property real _headerTopMargin: _safeTopMargin
                                    + (Screen.sizeCategory >= Screen.Large
                                       ? Theme.paddingLarge + Theme.paddingSmall
                                       : Theme.paddingSmall)
    readonly property real _menuWidth: Screen.sizeCategory >= Screen.Large
                                       ? Theme.iconSizeLarge + Theme.paddingMedium*2 // increase icon hitbox
                                       : Theme.iconSizeMedium + Theme.paddingMedium + Theme.paddingSmall

    property color _highlightColor: Theme.colorScheme == Theme.LightOnDark
                                    ? Theme.highlightColor
                                    : Theme.highlightFromColor(Theme.highlightColor, Theme.LightOnDark)

    property real _commonControlOpacity: showCommonControls ? 1.0 : 0.0
    Behavior on _commonControlOpacity { FadeAnimation {} }

    onShowCommonControlsChanged: {
        if (!showCommonControls) {
            closeMenus()
        }
    }

    on_CaptureButtonLocationChanged: inButtonLayout = false

    onIsPortraitChanged: {
        upperHeader.pressedMenu = null
        syncDeviceRotation()
    }


    Component.onCompleted: syncDeviceRotation()

    Connections {
        target: Settings.global
        onAdvancedModeChanged: syncDeviceRotation()
        onCaptureModeChanged: syncDeviceRotation()
    }

    function syncDeviceRotation() {
        var rotations = Settings.rawCaptureRotationModel()
        if (Settings.global.captureMode === "image"
                && Settings.mode.rawCaptureRotation !== deviceRotation
                && rotations.indexOf(deviceRotation) >= 0) {
            Settings.mode.rawCaptureRotation = deviceRotation
        }
    }

    signal clicked(var mouse)
    // Long-press on ProCam's viewfinder: lock focus there (photo taps focus
    // for a few seconds, video taps set brightness).
    signal focusLockRequested(var mouse)

    function closeMenus() {
        _closing = true
        whiteBalanceMenu.open = false
        topMenuOpen = false
        inButtonLayout = false
        _closing = false
    }

    onPinchStarted: _pinchActive = true
    onPinchFinished: _pinchActive = false

    property list<Item> _buttonAnchors
    _buttonAnchors: [
        ButtonAnchor { id: buttonAnchorTL; index: 0; anchors { left: parent.left; top: parent.top } visible: !overlay.isPortrait },
        ButtonAnchor { id: buttonAnchorCL; index: 1; anchors { left: parent.left; verticalCenter: parent.verticalCenter } visible: !overlay.isPortrait },
        ButtonAnchor { id: buttonAnchorBL; index: 2; anchors { left: parent.left; bottom: parent.bottom } },
        ButtonAnchor { id: buttonAnchorBC; index: 3; anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom } visible: overlay.isPortrait },
        ButtonAnchor { id: buttonAnchorBR; index: 4; anchors { right: parent.right; bottom: parent.bottom } },
        ButtonAnchor { id: buttonAnchorCR; index: 5; anchors { right: parent.right; verticalCenter: parent.verticalCenter } visible: !overlay.isPortrait },
        ButtonAnchor { id: buttonAnchorTR; index: 6; anchors { right: parent.right; top: parent.top } visible: !overlay.isPortrait }
    ]

    // Position of other elements given the capture button position
    property var _portraitPositions: [

        // Unused
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBR, "cameraPosition": overlayAnchorBR, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignBottom }, // buttonAnchorTL
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBR, "cameraPosition": overlayAnchorBR, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignBottom }, // buttonAnchorCL

        // Used
        { "captureMode": overlayAnchorBR, "camera2CaptureFormat": overlayAnchorBC, "cameraPosition": overlayAnchorBC, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignBottom }, // buttonAnchorBL
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBR, "cameraPosition": overlayAnchorBR, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignBottom }, // buttonAnchorBC
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBC, "cameraPosition": overlayAnchorBC, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignBottom }, // buttonAnchorBR

        // Unused
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBR, "cameraPosition": overlayAnchorBR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignBottom }, // buttonAnchorCR
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorBR, "cameraPosition": overlayAnchorBR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignBottom }, // buttonAnchorTR
    ]
    property var _landscapePositions: [
        // Used
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorCL, "cameraPosition": overlayAnchorCL, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignLeft   }, // buttonAnchorTL
        { "captureMode": overlayAnchorBL, "camera2CaptureFormat": overlayAnchorTL, "cameraPosition": overlayAnchorTL, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignLeft   }, // buttonAnchorCL
        { "captureMode": overlayAnchorCL, "camera2CaptureFormat": overlayAnchorTL, "cameraPosition": overlayAnchorTL, "exposure": Qt.AlignRight, "backCameraToggle": Qt.AlignLeft   }, // buttonAnchorBL

        // Unused
        { "captureMode": overlayAnchorBR, "camera2CaptureFormat": overlayAnchorTR, "cameraPosition": overlayAnchorTR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignRight  }, // buttonAnchorBC

        // Used
        { "captureMode": overlayAnchorCR, "camera2CaptureFormat": overlayAnchorTR, "cameraPosition": overlayAnchorTR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignRight  }, // buttonAnchorBR
        { "captureMode": overlayAnchorBR, "camera2CaptureFormat": overlayAnchorTR, "cameraPosition": overlayAnchorTR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignRight  }, // buttonAnchorCR
        { "captureMode": overlayAnchorBR, "camera2CaptureFormat": overlayAnchorCR, "cameraPosition": overlayAnchorCR, "exposure": Qt.AlignLeft,  "backCameraToggle": Qt.AlignRight  }, // buttonAnchorTR
    ]

    property var _overlayPosition: overlay.isPortrait ? _portraitPositions[overlay._captureButtonLocation]
                                                      : _landscapePositions[overlay._captureButtonLocation]

    Item {
        id: camera2BottomDeck

        // Photo and video share the floating layout; video always uses the
        // simple deck (the Pro controls are Camera2 photo controls).
        readonly property bool video: Settings.global.captureMode === "video"
        readonly property bool active: Settings.global.captureMode === "image" || video
        readonly property bool pro: Settings.global.advancedMode && !video
        // Floats over the full-screen viewfinder: the last photo, the shutter
        // and the lens, the same in Auto and Pro; Pro adds its value chips
        // (and an open dial) above, or to the left in landscape.
        readonly property real controlFraction: 0.19
        readonly property real controlHeight: Math.round(parent.height * controlFraction)
        readonly property real controlWidth: Math.round(parent.width * controlFraction)
        readonly property real sideMargin: Math.max(Theme.paddingMedium, width * 0.015)
        readonly property real proExtent: pro ? (overlay.isPortrait ? proControls.implicitHeight
                                                                    : proControls.implicitWidth)
                                                + Theme.paddingMedium
                                              : 0

        anchors {
            right: parent.right
            bottom: parent.bottom
        }
        z: 2
        width: active ? (overlay.isPortrait ? parent.width : controlWidth + proExtent) : 0
        height: active ? (overlay.isPortrait ? controlHeight + proExtent : parent.height) : 0
        visible: active

        // Taps between the controls must not refocus the viewfinder underneath.
        MouseArea {
            anchors.fill: parent
        }

        // Scrim that keeps the floating controls readable over live video.
        Rectangle {
            anchors.fill: parent
            visible: overlay.isPortrait
            gradient: Gradient {
                GradientStop { position: 0.0; color: "transparent" }
                GradientStop { position: 0.3; color: Theme.rgba("black", 0.3) }
                GradientStop { position: 1.0; color: Theme.rgba("black", 0.6) }
            }
        }
        Rectangle {
            anchors.fill: simpleCamera2Deck
            visible: !overlay.isPortrait
            color: Theme.rgba("black", 0.45)
        }

        ProControls {
            id: proControls

            x: overlay.isPortrait ? camera2BottomDeck.sideMargin : Theme.paddingMedium
            y: overlay.isPortrait ? Theme.paddingMedium : 0
            width: overlay.isPortrait ? camera2BottomDeck.width - 2 * camera2BottomDeck.sideMargin
                                      : implicitWidth
            height: overlay.isPortrait ? implicitHeight : camera2BottomDeck.height
            visible: camera2BottomDeck.pro
            vertical: !overlay.isPortrait
            exposureControl: overlay.exposureControl
            camera2Viewfinder: captureView ? captureView.camera2Viewfinder : null
            captureBusy: !!captureView && captureView.captureBusy || overlay.panoramaStarted
            evChoices: overlay.evChoices()
        }

        Item {
            id: simpleCamera2Deck

            // Pixel-style row: last capture, shutter, lens.
            readonly property real shutterWidth: Math.round((width - 2 * camera2BottomDeck.sideMargin) * 0.41)

            x: camera2BottomDeck.width - width
            y: camera2BottomDeck.height - height
            width: overlay.isPortrait ? camera2BottomDeck.width : camera2BottomDeck.controlWidth
            height: overlay.isPortrait ? camera2BottomDeck.controlHeight : camera2BottomDeck.height

            Row {
                anchors {
                    fill: parent
                    leftMargin: camera2BottomDeck.sideMargin
                    rightMargin: camera2BottomDeck.sideMargin
                    topMargin: Theme.paddingSmall
                    bottomMargin: Theme.paddingSmall
                }
                readonly property real sideWidth: (width - simpleCamera2Deck.shutterWidth) / 2

                Item {
                    width: parent.sideWidth
                    height: parent.height

                    GalleryThumbnail {
                        anchors.centerIn: parent
                        width: Math.max(0, Math.min(Theme.itemSizeMedium,
                                                    parent.width - Theme.paddingLarge,
                                                    parent.height - Theme.paddingLarge))
                        height: width
                        captureModel: captureView ? captureView.captureModel : null
                        busy: !!captureView && captureView.processing
                        pendingSource: captureView ? captureView.pendingThumbnail : ""
                        // Hidden while recording, like the camera switch.
                        visible: !captureView || !captureView.recording
                        onClicked: captureView.galleryRequested()
                    }
                }

                Item {
                    width: simpleCamera2Deck.shutterWidth
                    height: parent.height

                    Item {
                        id: simpleBottomShutterAnchor

                        width: Math.min(parent.width, parent.height, Theme.itemSizeExtraLarge * 1.18)
                        height: width
                        anchors.centerIn: parent
                    }
                }

                Item {
                    width: parent.sideWidth
                    height: parent.height

                    CameraSwitchButtons {
                        id: cameraSwitchButtons

                        anchors.centerIn: parent
                        availableWidth: parent.width
                        availableHeight: parent.height
                        captureBusy: captureView.captureBusy || !overlay.deviceToggleEnabled
                        flipOnly: camera2BottomDeck.video && !Settings.global.camera2Video
                        // Panoramas are taken with the main camera only.
                        visible: !captureView.recording && !overlay.panoramaMode
                        onSwitched: captureView.resetZoom()
                    }

                    // Panorama: the overlap between neighbouring photos where
                    // the ultra-wide button is in photo mode (fixed once the
                    // first photo is taken), and below it, once begun, the
                    // button throwing away the photos taken so far.
                    Column {
                        id: panoramaButtons

                        readonly property real buttonSize: cameraSwitchButtons.buttonSize

                        anchors.centerIn: parent
                        spacing: cameraSwitchButtons.spacing
                        visible: overlay.panoramaMode

                        MouseArea {
                            id: panoramaOverlap

                            width: panoramaButtons.buttonSize
                            height: width
                            enabled: !overlay.panoramaStarted && !!captureView && !captureView.captureBusy
                            opacity: enabled ? 1.0 : Theme.opacityLow
                            onClicked: {
                                var next = PanoramaMath.nextOverlap(Settings.global.panoramaOverlap)
                                Settings.global.panoramaOverlap = next
                                //% "%1 photo overlap"
                                videoNotice.show(qsTrId("procam-panorama-overlap").arg(PanoramaMath.overlapLabel(next)))
                            }

                            Rectangle {
                                anchors.fill: parent
                                radius: width / 2
                                color: Theme.rgba("black", panoramaOverlap.pressed ? 0.6 : 0.4)
                            }

                            Image {
                                anchors.centerIn: parent
                                width: Theme.iconSizeSmallPlus
                                height: width
                                sourceSize: Qt.size(width, height)
                                source: "../capture/" + PanoramaMath.overlapIcon(Settings.global.panoramaOverlap)
                            }
                        }

                        MouseArea {
                            id: panoramaCancel

                            width: panoramaButtons.buttonSize
                            height: width
                            enabled: overlay.panoramaStarted
                            opacity: enabled ? 1.0 : 0.0
                            onClicked: captureView.panorama.cancel()

                            Rectangle {
                                anchors.fill: parent
                                radius: width / 2
                                // As a chosen lens's button: the ambience's colour.
                                color: Theme.rgba(Theme.highlightBackgroundColor, panoramaCancel.pressed ? 0.8 : 0.6)
                            }

                            Image {
                                anchors.centerIn: parent
                                width: Theme.iconSizeSmallPlus
                                height: width
                                sourceSize: Qt.size(width, height)
                                source: "image://theme/icon-m-cancel?" + Theme.lightPrimaryColor
                            }
                        }
                    }
                }
            }
        }

    }

    // The live histogram, Pro photo mode only: below the top bar.
    Histogram {
        x: Theme.horizontalPageMargin
        y: floatingTopBar.y + floatingTopBar.height + Theme.paddingMedium
        z: 2
        width: Theme.itemSizeHuge
        height: Theme.itemSizeExtraSmall
        visible: camera2BottomDeck.pro && floatingTopBar.visible
        opacity: floatingTopBar.opacity
        values: visible && captureView && captureView.camera2Viewfinder
                ? captureView.camera2Viewfinder.histogram : []
    }

    // 1x / 2x presets just above the shutter deck (left of it in landscape).
    // Positioned with x/y: anchors toggled per orientation can briefly
    // combine right and horizontalCenter, which QML rejects, stranding the
    // pill off screen after a few rotations.
    ZoomSwitch {
        x: overlay.isPortrait ? camera2BottomDeck.x + (camera2BottomDeck.width - width) / 2
                              : camera2BottomDeck.x - width - Theme.paddingMedium
        y: overlay.isPortrait ? captureModeTabs.y - height - Theme.paddingSmall
                              : camera2BottomDeck.y + (camera2BottomDeck.height - height) / 2
        width: implicitWidth
        height: implicitHeight
        z: 2
        visible: camera2BottomDeck.active && !!captureView
                 && (captureView._camera2ViewfinderActive || camera2BottomDeck.video)
                 && overlay.maximumZoom >= 2 && overlay.settingsOpacity < 0.5
                 && !overlay.panoramaMode
        enabled: !!captureView && !captureView.captureBusy
        zoom: overlay.currentZoom
        presets: overlay.maximumZoom >= 4 ? [1, 2, 4] : [1, 2]
        onSelected: overlay.zoomPresetRequested(value)
    }

    // PHOTO | VIDEO: above the shutter deck and Pro's chips in photo mode
    // (inside the shutter column's top in landscape), near the bottom edge
    // in video mode.
    CaptureModeTabs {
        id: captureModeTabs

        x: camera2BottomDeck.active
           ? camera2BottomDeck.x + simpleCamera2Deck.x + (simpleCamera2Deck.width - width) / 2
           : (overlay.width - width) / 2
        y: camera2BottomDeck.active
           ? (overlay.isPortrait ? camera2BottomDeck.y - height - Theme.paddingSmall
                                 : camera2BottomDeck.y + Theme.paddingLarge)
           : overlay.height - height - Theme.itemSizeExtraLarge * 1.5
        z: 2
        visible: opacity > 0.0 && !!captureView && !captureView.recording && !overlay.inButtonLayout
        opacity: overlay.settingsOpacity < 0.5 ? 1.0 : 0.0
        Behavior on opacity { FadeAnimation {} }
        enabled: !!captureView && !captureView.captureBusy && !overlay.panoramaStarted
        mode: overlay.captureTab
        onSelected: overlay.selectCaptureMode(mode)
    }

    // Photo-mode controls floating along the top edge of the viewfinder.
    Item {
        id: floatingTopBar

        // Burst support depends on the selected camera's RAW capabilities.
        property bool burstAvailable
        function updateBurstAvailable() {
            burstAvailable = Settings.camera2BurstSupported()
        }
        Component.onCompleted: updateBurstAvailable()

        Connections {
            target: Settings
            onDeviceIdChanged: floatingTopBar.updateBurstAvailable()
        }

        z: 3
        anchors {
            left: parent.left
            right: parent.right
            top: parent.top
            topMargin: overlay._safeTopMargin + Theme.paddingMedium
            leftMargin: Theme.horizontalPageMargin
            // Landscape: only over the viewfinder, never over the deck column
            // on the right, whose top holds the PHOTO | VIDEO tabs.
            rightMargin: Theme.horizontalPageMargin
                         + (overlay.isPortrait || !camera2BottomDeck.active ? 0 : camera2BottomDeck.width)
        }
        height: Theme.itemSizeExtraSmall
        readonly property bool recording: !!captureView && captureView.recording
        // Recording shows its timer up here instead, and only the torch chip
        // stays, to light up dark places mid-clip.
        readonly property bool torchAvailable: camera2BottomDeck.video && captureView._camera2VideoActive
                                               && Settings.camera2FlashSupported(Settings.deviceId)
        opacity: overlay._exposed ? 0.0 : recording && torchAvailable ? 1.0 : _commonControlOpacity
        visible: camera2BottomDeck.active && opacity > 0.0 && (!recording || torchAvailable)
        Behavior on opacity { FadeAnimation {} }

        Row {
            anchors.left: parent.left
            height: parent.height
            spacing: Theme.paddingMedium
            visible: !floatingTopBar.recording

            // Opens the settings panel (formerly a tap on the strip above the viewfinder).
            FloatingChip {
                height: parent.height
                enabled: !overlay.inButtonLayout && !overlay.panoramaStarted
                opacity: enabled ? 1.0 : Theme.opacityLow
                onClicked: overlay.topMenuOpen = true
            }

            // Normal hides the histogram and exposure readouts; Pro shows them all.
            ModeSwitch {
                height: parent.height
                visible: !camera2BottomDeck.video
                enabled: !captureView.captureBusy && !overlay.panoramaStarted
                opacity: enabled ? 1.0 : Theme.opacityLow
                pro: Settings.global.advancedMode
                onSelected: Settings.global.advancedMode = pro
            }
        }

        Row {
            anchors.right: parent.right
            height: parent.height
            spacing: Theme.paddingMedium

            // Photo flash: off, auto or on. Dimmed while night mode is on,
            // which never flashes.
            FloatingChip {
                readonly property var modes: ["off", "auto", "on"]

                height: parent.height
                visible: !camera2BottomDeck.video && captureView._camera2ViewfinderActive
                         && Settings.camera2FlashSupported(Settings.deviceId)
                // Panoramas never flash.
                enabled: !captureView.captureBusy && !overlay.panoramaMode
                opacity: !enabled || Settings.nightMode ? Theme.opacityLow : 1.0
                checked: Settings.global.camera2Flash !== "off" && !Settings.nightMode && !overlay.panoramaMode
                iconSource: overlay.panoramaMode ? "image://theme/icon-camera-flash-off"
                          : Settings.global.camera2Flash === "on" ? "image://theme/icon-camera-flash-on"
                          : Settings.global.camera2Flash === "auto" ? "image://theme/icon-camera-flash-automatic"
                                                                     : "image://theme/icon-camera-flash-off"
                onClicked: Settings.global.camera2Flash =
                           modes[(modes.indexOf(Settings.global.camera2Flash) + 1) % modes.length]
            }

            // Night mode: offered when the scene is too dark, on by a tap.
            FloatingChip {
                id: nightChip

                height: parent.height
                visible: floatingTopBar.burstAvailable && !camera2BottomDeck.video && !overlay.panoramaMode
                         && (captureView.sceneDark || Settings.nightMode)
                enabled: !captureView.captureBusy
                checked: Settings.nightMode
                menuDots: false
                onClicked: Settings.nightMode = !Settings.nightMode

                MoonIcon {
                    anchors.centerIn: parent
                    lit: Settings.nightMode
                }
            }

            // Selfies saved mirrored, as the viewfinder shows them (lit), or
            // as others see the scene. Front camera only.
            FloatingChip {
                height: parent.height
                visible: !camera2BottomDeck.video && captureView._camera2ViewfinderActive
                         && captureView.camera2Viewfinder !== null
                         && captureView.camera2Viewfinder.selfieCamera
                checked: Settings.global.mirrorSelfies
                menuDots: false
                onClicked: Settings.global.mirrorSelfies = !Settings.global.mirrorSelfies

                Image {
                    anchors.centerIn: parent
                    width: Theme.iconSizeSmallPlus
                    height: width
                    sourceSize: Qt.size(width, height)
                    source: "../capture/mirror.svg"
                }
            }

            // Pro: the capture format, RAW (with the photo in the chosen
            // format) or the photo only (JPG or HEIC, Settings).
            FloatingChip {
                readonly property var formats: Settings.camera2CaptureFormatModel()

                height: parent.height
                visible: camera2BottomDeck.pro && formats.length > 1
                // A panorama is a photo only (no RAW of it).
                enabled: !captureView.captureBusy && !overlay.panoramaMode
                opacity: enabled ? 1.0 : Theme.opacityLow
                text: Settings.mode.camera2CaptureFormat === "raw" && !overlay.panoramaMode ? "RAW"
                      : Settings.global.photoFormat === "heic" ? "HEIC" : "JPG"
                checked: Settings.mode.camera2CaptureFormat === "raw" && !overlay.panoramaMode
                onClicked: Settings.mode.camera2CaptureFormat =
                           formats[(formats.indexOf(Settings.mode.camera2CaptureFormat) + 1) % formats.length]
            }

            FloatingChip {
                height: parent.height
                visible: floatingTopBar.burstAvailable && !camera2BottomDeck.video
                // Panorama photos are single frames.
                enabled: !captureView.captureBusy && !overlay.panoramaMode
                opacity: enabled ? 1.0 : Theme.opacityLow
                text: "HDR"
                checked: Settings.global.hdrBurst && !overlay.panoramaMode
                onClicked: Settings.global.hdrBurst = !Settings.global.hdrBurst
            }

            // Video torch: the flash lit while filming, also mid-clip.
            FloatingChip {
                height: parent.height
                visible: floatingTopBar.torchAvailable
                checked: Settings.torch
                iconSource: Settings.torch ? "image://theme/icon-camera-flash-on"
                                           : "image://theme/icon-camera-flash-off"
                onClicked: Settings.torch = !Settings.torch
            }

            // Electronic stabilization for ProCam's own video recorder.
            // Hidden while recording, so it never changes mid-clip (that
            // restarts the camera session). At 60 fps and in slow motion
            // the camera's slow-motion pipeline does not stabilize, though
            // its results say it does (measured on the Jolla Phone 2: the
            // frame is not cropped as at 30 fps): shown off and dimmed, a
            // tap says why, and the setting is kept for 30 fps.
            FloatingChip {
                readonly property bool unavailable: overlay.videoStabilizationUnavailable
                readonly property bool on: Settings.global.videoStabilization && !unavailable

                height: parent.height
                visible: camera2BottomDeck.video && captureView._camera2VideoActive
                         && !floatingTopBar.recording
                checked: on
                opacity: unavailable ? 0.5 : 1.0
                menuDots: false
                onClicked: {
                    if (unavailable) {
                        videoNotice.show(overlay.videoStabilizationUnavailableText())
                    } else {
                        Settings.global.videoStabilization = !Settings.global.videoStabilization
                    }
                }

                Image {
                    anchors.centerIn: parent
                    width: Theme.iconSizeSmallPlus
                    height: width
                    sourceSize: Qt.size(width, height)
                    source: parent.on ? "../capture/stabilization.svg" : "../capture/stabilization-off.svg"
                }
            }

            // Frame rate of ProCam's own video recorder, where the camera
            // has more than 30 a second: a tap goes on to the next of 30, 60,
            // 120 and slow motion (and to the size that has it). Hidden while
            // recording (a change restarts the camera session).
            FloatingChip {
                readonly property bool available: camera2BottomDeck.video
                                                  && captureView._camera2VideoActive
                readonly property var rates: available
                        ? Settings.camera2VideoFrameRates(captureView.camera2Viewfinder.cameraId, "")
                        : []
                readonly property string mode: available
                        ? captureView.camera2Viewfinder.videoFrameRateMode : "30"

                height: parent.height
                visible: available && rates.length > 1 && !floatingTopBar.recording
                checked: mode !== "30"
                text: mode === "slow" ? qsTrId("procam-video-frame-rate-slow") : mode
                onClicked: Settings.global.camera2VideoFrameRate
                           = rates[(rates.indexOf(mode) + 1) % rates.length]
            }

            FloatingChip {
                height: parent.height
                visible: !floatingTopBar.recording
                // Each shows exactly the photo's frame: "Full" photos are cropped
                // to the viewfinder's shape (Camera2Preview.capturedAspect).
                // Photos: a tap goes on from the whole screen, named by its
                // shape ("20:9"), -> 4:3 -> 16:9 (the camera's aspect ratio
                // setting); video is always 16:9, so Full <-> 16:9.
                readonly property string fullShape: Settings.global.captureMode !== "video" && captureView
                        && captureView.camera2Viewfinder ? captureView.camera2Viewfinder.fullAspectName : ""

                //% "Full"
                text: overlay.panoramaMode ? "4:3"
                      : !Settings.global.viewfinderFill ? Settings.photoAspect
                      : fullShape !== "" ? fullShape : qsTrId("procam-viewfinder-full")
                // Panoramas use the whole sensor (4:3).
                enabled: !overlay.panoramaMode
                opacity: enabled ? 1.0 : Theme.opacityLow
                onClicked: {
                    if (Settings.global.captureMode === "video") {
                        Settings.global.viewfinderFill = !Settings.global.viewfinderFill
                    } else if (Settings.global.viewfinderFill) {
                        Settings.mode.aspectRatio = CameraConfigs.AspectRatio_4_3
                        Settings.global.viewfinderFill = false
                    } else if (Settings.mode.aspectRatio !== CameraConfigs.AspectRatio_16_9) {
                        Settings.mode.aspectRatio = CameraConfigs.AspectRatio_16_9
                    } else {
                        Settings.global.viewfinderFill = true
                    }
                }
            }

        }
    }

    // Shown while focus lock holds, also while filming; a tap goes back to
    // continuous focus.
    FloatingChip {
        id: focusLockChip

        x: floatingTopBar.x + (floatingTopBar.width - width) / 2
        y: floatingTopBar.y + floatingTopBar.height + Theme.paddingMedium
        z: 3
        height: Theme.itemSizeExtraSmall
        visible: !!captureView && captureView.focusLocked && !overlay._exposed
                 && (floatingTopBar.visible || captureView.recording)
        checked: true
        //% "AF locked"
        text: qsTrId("procam-focus-af-locked")
        onClicked: captureView.unlockFocus()
    }

    // The scene has turned dark and night mode is off: says for a few
    // seconds that night mode is there (the moon in the top bar is easy to
    // miss), and switches it on by a tap. Not more than once a minute.
    FloatingChip {
        id: nightHint

        property real lastShownMs: 0
        readonly property bool shown: nightHintTimer.running && nightChip.visible && !Settings.nightMode
                                      && floatingTopBar.visible && !overlay._exposed
                                      && !!captureView && !captureView.captureBusy

        x: floatingTopBar.x + (floatingTopBar.width - width) / 2
        y: (focusLockChip.visible ? focusLockChip.y + focusLockChip.height
                                  : floatingTopBar.y + floatingTopBar.height) + Theme.paddingMedium
        z: 3
        width: nightHintRow.width + 2 * Theme.paddingLarge
        height: Theme.itemSizeExtraSmall
        menuDots: false
        enabled: shown
        opacity: shown ? 1.0 : 0.0
        visible: opacity > 0.0
        Behavior on opacity { FadeAnimator {} }
        onClicked: Settings.nightMode = true

        Row {
            id: nightHintRow

            anchors.centerIn: parent
            spacing: Theme.paddingMedium

            MoonIcon {
                anchors.verticalCenter: parent.verticalCenter
            }

            Label {
                anchors.verticalCenter: parent.verticalCenter
                //% "Dark scene: try Night mode"
                text: qsTrId("procam-night-hint-dark-scene")
                font.pixelSize: Theme.fontSizeSmall
                color: Theme.lightPrimaryColor
            }
        }

        Timer {
            id: nightHintTimer

            interval: 6000
        }

        Connections {
            target: captureView
            ignoreUnknownSignals: true
            onSceneDarkChanged: {
                if (!captureView.sceneDark) {
                    nightHintTimer.stop()
                } else if (!Settings.nightMode && Date.now() - nightHint.lastShownMs > 60000) {
                    nightHint.lastShownMs = Date.now()
                    nightHintTimer.restart()
                }
            }
        }
    }

    // A short note under the top bar, for a few seconds (no stabilization
    // at 60 fps and in slow motion, the panorama overlap just chosen).
    FloatingChip {
        id: videoNotice

        property string message
        readonly property bool shown: videoNoticeTimer.running && floatingTopBar.visible
                                      && !overlay._exposed

        function show(text) {
            message = text
            videoNoticeTimer.restart()
        }

        x: floatingTopBar.x + (floatingTopBar.width - width) / 2
        y: (focusLockChip.visible ? focusLockChip.y + focusLockChip.height
                                  : floatingTopBar.y + floatingTopBar.height) + Theme.paddingMedium
        z: 3
        width: videoNoticeLabel.width + 2 * Theme.paddingLarge
        height: Theme.itemSizeExtraSmall
        menuDots: false
        enabled: shown
        opacity: shown ? 1.0 : 0.0
        visible: opacity > 0.0
        Behavior on opacity { FadeAnimator {} }
        onClicked: videoNoticeTimer.stop()

        Label {
            id: videoNoticeLabel

            anchors.centerIn: parent
            text: videoNotice.message
            font.pixelSize: Theme.fontSizeSmall
            color: Theme.lightPrimaryColor
        }

        Timer {
            id: videoNoticeTimer

            interval: 4000
        }

        // Going to 60 fps or slow motion with stabilization on says once
        // that there is none there.
        Connections {
            target: overlay
            onVideoStabilizationUnavailableChanged: {
                if (overlay.videoStabilizationUnavailable && Settings.global.videoStabilization
                        && Settings.global.captureMode === "video") {
                    videoNotice.show(overlay.videoStabilizationUnavailableText())
                } else {
                    videoNoticeTimer.stop()
                }
            }
        }
    }

    // Panoramas stitching in the background, then that one was saved.
    FloatingChip {
        id: panoramaNotice

        property bool justSaved
        readonly property int stitching: !!captureView && !!captureView.panorama ? captureView.panorama.stitching : 0
        // Gives way to a note in the same place.
        readonly property bool shown: (stitching > 0 || justSaved) && !overlay._exposed && !videoNotice.shown
                                      && !(!!captureView && captureView.recording)

        x: floatingTopBar.x + (floatingTopBar.width - width) / 2
        y: (focusLockChip.visible ? focusLockChip.y + focusLockChip.height
                                  : floatingTopBar.y + floatingTopBar.height) + Theme.paddingMedium
        z: 3
        width: panoramaNoticeLabel.width + 2 * Theme.paddingLarge
        height: Theme.itemSizeExtraSmall
        menuDots: false
        enabled: shown
        opacity: shown ? 1.0 : 0.0
        visible: opacity > 0.0
        Behavior on opacity { FadeAnimator {} }
        onClicked: justSaved = false

        Label {
            id: panoramaNoticeLabel

            anchors.centerIn: parent
            font.pixelSize: Theme.fontSizeSmall
            color: Theme.lightPrimaryColor
            text: panoramaNotice.stitching > 0
                  //% "Saving panorama… %1%"
                  ? qsTrId("procam-panorama-saving").arg(Math.round(100 * captureView.panorama.stitchProgress))
                  //% "Panorama saved"
                  : qsTrId("procam-panorama-saved")
        }

        Timer {
            id: panoramaSavedTimer

            interval: 3000
            onTriggered: panoramaNotice.justSaved = false
        }

        Connections {
            target: !!captureView ? captureView.panorama : null
            ignoreUnknownSignals: true
            onSaved: {
                panoramaNotice.justSaved = true
                panoramaSavedTimer.restart()
            }
        }
    }

    Item {
        id: shutterContainer

        parent: camera2BottomDeck.active
                ? simpleBottomShutterAnchor
                : overlay._buttonAnchors[overlay._captureButtonLocation]
        anchors.fill: parent
    }

    CameraDeviceToggle {
        onSelected: {
            Settings.deviceId = deviceId
            captureView.resetZoom()
        }

        parent: {
            switch (_overlayPosition.backCameraToggle) {
            case Qt.AlignBottom:
                return overlayAnchorBC
            case Qt.AlignLeft:
                return overlayAnchorCL
            default:
            case Qt.AlignRight:
                return overlayAnchorCR
            }
        }

        opacity: _commonControlOpacity
        labels: Settings.global.backCameraLabels
        visible: opacity > 0.0
                 && !!model && model.length > 1
                 && labels.length > 0
                 && Settings.deviceId !== Settings.global.frontFacingDeviceId
                 && !camera2BottomDeck.active
                 && !inButtonLayout
        orientation: overlay.isPortrait ? Qt.Horizontal : Qt.Vertical
        enabled: camera.cameraStatus === Camera.ActiveStatus
                 || captureView._camera2ViewfinderActive
        model: camera.backFacingCameras
        currentDeviceId: camera.deviceId

        x: {
            if (_overlayPosition.backCameraToggle === Qt.AlignLeft) {
                return parent.width + Theme.paddingLarge
            } else if (_overlayPosition.backCameraToggle === Qt.AlignRight) {
                return -width - (isPortrait ? 1 : 2) * Theme.paddingLarge
            }

            return parent.width/2 - width/2
        }

        y: {
            if (_overlayPosition.backCameraToggle & Qt.AlignBottom) {
                return -height - (overlay.isPortrait ? 2 : 1) * Theme.paddingLarge
            }

            return parent.height/2 - height/2
        }
    }

    ToggleButton {
        parent: _overlayPosition.cameraPosition
        anchors.centerIn: parent
        icon: "image://theme/icon-camera-switch"
        opacity: _commonControlOpacity
        // Photo mode switches cameras with the lens selector in the deck.
        visible: opacity > 0.0 && camera.hasCameraOnBothSides && !camera2BottomDeck.active
        enabled: overlay.deviceToggleEnabled

        onClicked: {
            if (Settings.global.position === Camera.BackFace) {
                Settings.deviceId = Settings.global.frontFacingDeviceId
            } else {
                Settings.deviceId = Settings.global.previousBackFacingDeviceId
            }

            captureView.resetZoom()
        }
    }

    CaptureModeMenu {
        id: captureModeMenu

        property real itemStep: Theme.itemSizeExtraSmall + spacing

        parent: _overlayPosition.captureMode
        anchors.verticalCenterOffset: height/2
        alignment: (parent.anchors.left === container.left ? Qt.AlignRight
                                                           : Qt.AlignLeft) | Qt.AlignBottom
        open: true
        opacity: _commonControlOpacity
        visible: opacity > 0.0 && !camera2BottomDeck.active

        Rectangle {
            id: captureModeHighlight

            z: -1
            width: Theme.itemSizeExtraSmall
            height: Theme.itemSizeExtraSmall
            anchors.horizontalCenter: parent.horizontalCenter
            radius: width / 2
            color: Theme.rgba(_highlightColor, Theme.opacityLow)
            opacity: y < -captureModeMenu.itemStep ? 1.0 - (captureModeMenu.itemStep + y) / (-captureModeMenu.itemStep/2)
                                                   : (y > 0 ? 1.0 - y / (captureModeMenu.itemStep/2) : 1.0)
            y: captureModeMenu.currentIndex == 0 ? -captureModeMenu.itemStep : 0
            Behavior on y {
                id: captureModeBehavior

                YAnimator { duration: 400; easing.type: Easing.OutQuad }
            }
        }
    }

    Camera2CaptureFormatMenu {
        id: camera2CaptureFormatMenu

        property real itemStep: Theme.itemSizeExtraSmall + spacing

        parent: _overlayPosition.camera2CaptureFormat
        anchors.verticalCenterOffset: overlay.isPortrait
                                     ? height/2 - Theme.itemSizeMedium - Theme.paddingSmall
                                     : height/2
        anchors.horizontalCenterOffset: overlay.isPortrait
                                        ? 0
                                        : (parent.anchors.left === container.left
                                           ? Theme.itemSizeMedium + Theme.paddingSmall
                                           : -Theme.itemSizeMedium - Theme.paddingSmall)
        alignment: (parent.anchors.left === container.left ? Qt.AlignRight
                                                           : Qt.AlignLeft) | Qt.AlignBottom
        open: true
        opacity: _commonControlOpacity
        visible: opacity > 0.0
                 && Settings.global.advancedMode
                 && !camera2BottomDeck.active
                 && camera.captureMode === Camera.CaptureStillImage
                 && captureView.camera2CaptureAvailable

        Rectangle {
            z: -1
            width: Theme.itemSizeExtraSmall
            height: Theme.itemSizeExtraSmall
            anchors.horizontalCenter: parent.horizontalCenter
            radius: width / 2
            color: Theme.rgba(_highlightColor, Theme.opacityLow)
            opacity: y < -camera2CaptureFormatMenu.itemStep ? 1.0 - (camera2CaptureFormatMenu.itemStep + y) / (-camera2CaptureFormatMenu.itemStep/2)
                                                            : (y > 0 ? 1.0 - y / (camera2CaptureFormatMenu.itemStep/2) : 1.0)
            y: camera2CaptureFormatMenu.currentIndex == 0 ? -camera2CaptureFormatMenu.itemStep : 0
            Behavior on y {
                YAnimator { duration: 400; easing.type: Easing.OutQuad }
            }
        }
    }

    MouseArea {
        id: dragArea

        property real _lastPos
        property real _direction
        property int _extraDragMargin: 0

        anchors.fill: parent
        enabled: !overlay.inButtonLayout && showCommonControls
        drag {
            // The settings panel stays shut during a panorama.
            target: overlay.panoramaStarted ? null : panel
            minimumY: -panel.height
            maximumY: _extraDragMargin
            axis: Drag.YAxis
            filterChildren: true
            onActiveChanged: {
                if (!drag.active) {
                    if (panel.y - _extraDragMargin < -(panel.height / 3) && _direction <= 0) {
                        overlay.topMenuOpen = false
                    } else if (panel.y > (-panel.height * 2 / 3) && _direction >= 0) {
                        overlay.topMenuOpen = true
                    }
                    expandBehavior.enabled = true
                    panel.updateY()
                    expandBehavior.enabled = false
                }
            }
        }

        onPressed: {
            _direction = 0
            _lastPos = panel.y
        }
        onPositionChanged: {
            var pos = panel.y
            _direction = (_direction + pos - _lastPos) / 2
            _lastPos = panel.y
        }

        MouseArea {
            id: container

            property real pressX
            property real pressY
            property bool swiped

            function outOfBounds(mouseX, mouseY) {
                if (captureView && captureView._camera2ViewfinderActive) {
                    return mouseY < captureView.camera2TopInset
                }
                return mouseX < Theme.paddingLarge || mouseX > width - Theme.paddingLarge
                        || mouseY < Theme.paddingLarge || mouseY > height - Theme.paddingLarge
            }

            anchors.fill: parent
            opacity: Math.min(1 - overlay._progress, 1 - anchorContainer.opacity)
            enabled: !overlay._pinchActive && showCommonControls

            onPressed: {
                pressX = mouseX
                pressY = mouseY
                swiped = false
            }

            onReleased: {
                if (overlay.topMenuOpen || overlay.inButtonLayout || outOfBounds(pressX, pressY)) return
                var dx = mouseX - pressX, dy = mouseY - pressY
                if (Math.max(Math.abs(dx), Math.abs(dy)) < Theme.itemSizeSmall) return
                if (Math.abs(dy) > 1.5 * Math.abs(dx)) {
                    swiped = true
                    overlay.flipCamera()
                } else if (Math.abs(dx) > 1.5 * Math.abs(dy)) {
                    swiped = true
                    // Like Android: swiping left moves on to the next tab
                    // (PHOTO, VIDEO, PANORAMA).
                    var tabs = ["image", "video", "panorama"]
                    var next = tabs.indexOf(overlay.captureTab) + (dx < 0 ? 1 : -1)
                    if (next >= 0 && next < tabs.length) overlay.selectCaptureMode(tabs[next])
                }
            }

            onClicked: {
                // A swipe is not a tap (no focus point at its end).
                if (swiped) return
                if (overlay.topMenuOpen) {
                    overlay.topMenuOpen = false
                }
                // don't react near display edges
                if (outOfBounds(mouseX, mouseY))
                    return
                if (whiteBalanceMenu.expanded) {
                    whiteBalanceMenu.open = false
                } else if (overlay.inButtonLayout) {
                    overlay.inButtonLayout = false
                } else {
                    overlay.clicked(mouse)
                }
            }

            onPressAndHold: {
                // don't react near display edges
                if (outOfBounds(mouseX, mouseY)) return
                if (!overlay.topMenuOpen) {
                    var dragDistance = Math.max(Math.abs(mouseX - pressX),
                                                Math.abs(mouseY - pressY))
                    // The photo and video deck has fixed buttons: long-press
                    // locks focus instead of rearranging them.
                    if (dragDistance < Theme.startDragDistance
                            && camera2BottomDeck.active
                            && captureView && captureView._camera2PreviewActive) {
                        overlay.focusLockRequested(mouse)
                    } else if (dragDistance < Theme.startDragDistance) {
                        overlay.inButtonLayout = true
                    }
                }
            }

            MouseArea {
                anchors {
                    top: parent.top
                    left: parent.left
                    right: parent.right
                }
                height: captureView && captureView._camera2ViewfinderActive
                        ? captureView.camera2TopInset
                        : Math.max(Theme.itemSizeLarge,
                                   topRow._topRowMargin + Theme.iconSizeMedium)
                enabled: !overlay._exposed && !overlay.inButtonLayout && showCommonControls

                onClicked: overlay.topMenuOpen = true

                onPressAndHold: container.pressAndHold(mouse)
            }

            OverlayAnchor { id: overlayAnchorBL; anchors { left: parent.left; bottom: parent.bottom } }
            OverlayAnchor { id: overlayAnchorBC; anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom } }
            OverlayAnchor { id: overlayAnchorBR; anchors { right: parent.right; bottom: parent.bottom } }
            OverlayAnchor { id: overlayAnchorCL; anchors { left: parent.left; verticalCenter: parent.verticalCenter } }
            OverlayAnchor { id: overlayAnchorCR; anchors { right: parent.right; verticalCenter: parent.verticalCenter } }
            OverlayAnchor { id: overlayAnchorTL; anchors { left: parent.left; top: parent.top } }
            OverlayAnchor { id: overlayAnchorTR; anchors { right: parent.right; top: parent.top } }
        }

        MouseArea {
            anchors.fill: parent
            enabled: overlay._exposed
            onClicked: overlay.topMenuOpen = false
        }

        Item {
            id: panel

            y: -panel.height

            function updateY() {
                if (!dragArea.drag.active) {
                    if (overlay.topMenuOpen) {
                        panel.y = dragArea._extraDragMargin
                    } else {
                        panel.y = -panel.height
                    }
                }
            }

            Connections {
                target: overlay
                onIsPortraitChanged: panel.updateY()
                onTopMenuOpenChanged: {
                    expandBehavior.enabled = true
                    panel.updateY()
                    expandBehavior.enabled = false
                }
            }

            Behavior on y {
                id: expandBehavior

                enabled: false
                NumberAnimation {
                    id: verticalAnimation
                    duration: 200; easing.type: Easing.InOutQuad
                }
            }

            width: overlay.width
            height: Screen.width / 2
        }

        Rectangle {
            anchors.fill: parent
            visible: overlay._exposed
            color: "black"
            opacity: Theme.opacityHigh * (1 - container.opacity)
        }

        Item {
            id: grid

            readonly property bool camera2Still: Settings.global.captureMode === "image"
            readonly property bool rawCapture: camera2Still
                                               && Settings.mode.camera2CaptureFormat === "raw"
            readonly property bool camera2FocusSupported: Settings.camera2SelectableFocusModeModel().length > 0
            readonly property bool rawAutoFocus: rawCapture
                                                 && camera2FocusSupported
                                                 && (Settings.mode.rawCaptureFocusMode === "auto"
                                                     || Settings.mode.rawCaptureFocusMode === "continuous")
            readonly property bool filterActive: Settings.global.colorFiltersAllowed
                                                 && colorFilter.supportedFilters.length > 1
            readonly property var itemKeys: currentItemKeys()
            readonly property int count: itemKeys.length
            readonly property real spacing: overlay._menuItemHorizontalSpacing
            readonly property real contentWidth: Math.round(width * (overlay.isPortrait ? 0.88 : 0.92))
            readonly property real menuWidth: overlay._menuWidth
            readonly property real settingsAreaWidth: camera2BottomDeck.active && !overlay.isPortrait
                                                      ? Math.max(menuWidth,
                                                                 Math.round((width - camera2BottomDeck.width) * 0.90))
                                                      : contentWidth
            readonly property real sceneWidth: Math.min(settingsAreaWidth, menuWidth * 5 + spacing * 4)
            readonly property real gridMaximumHeight: settingsPager.visible ? settingsPager.height : settingsFlickable.height
            readonly property var pages: pagedItemKeys()

            width: parent.width
            height: parent.height
            anchors.centerIn: parent

            opacity: 1 - container.opacity
            enabled: overlay._exposed
            visible: overlay._exposed

            function currentItemKeys() {
                if (captureView._camera2VideoActive) {
                    // ProCam's recorder ignores gst-droid's flash, ISO and
                    // exposure modes.
                    var viewfinder = captureView.camera2Viewfinder
                    var keys = [ "timer" ]
                    if (Settings.camera2VideoResolutions(viewfinder.cameraId).length > 1)
                        keys.push("resolution")
                    // 60 fps, 120 fps and slow motion, where the camera has them at
                    // some size (choosing one takes the size along).
                    if (Settings.camera2VideoFrameRates(viewfinder.cameraId, "").length > 1)
                        keys.push("frameRate")
                    keys.push("codec", "bitrate", "grid")
                    if (lensFixAvailable) keys.push("lensFix")
                    return keys
                }
                if (camera2Still) {
                    if (!Settings.global.advancedMode) {
                        return simpleCamera2ItemKeys()
                    }
                    if (rawCapture) {
                        return rawItemKeys()
                    }
                    return camera2JpegItemKeys()
                }
                return legacyItemKeys()
            }

            function simpleCamera2ItemKeys() {
                var keys = [ "timer", "ratio" ]
                if (rawFilesAvailable) keys.push("rawSave")
                keys.push("advanced")
                keys.push("grid")
                if (lensFixAvailable) keys.push("lensFix")
                return keys
            }

            // Lens fix: offered for a camera this phone has a lens profile for.
            readonly property bool lensFixAvailable: !!captureView.camera2Viewfinder
                                                     && captureView.camera2Viewfinder.lensCorrectionAvailable === true

            // Cameras without RAW (YUV bursts) have no RAW files to keep.
            readonly property bool rawFilesAvailable: Settings.camera2BurstFormat(Settings.deviceId) !== "yuv"

            function legacyItemKeys() {
                var keys = [ "timer" ]
                if (CameraConfigs.supportedFlashModes.length > 0) {
                    keys.push("flash")
                }
                if (experimentalModes.value && CameraConfigs.supportedExposureModes.length > 0) {
                    keys.push("exposure")
                } else if (CameraConfigs.supportedIsoSensitivities.length === 0) {
                    keys.push("exposure")
                }
                if (CameraConfigs.supportedIsoSensitivities.length > 0) {
                    keys.push("iso")
                }
                keys.push("grid")
                if (filterActive) {
                    keys.push("filter")
                }
                return keys
            }

            function rawItemKeys() {
                var keys = [ "timer", "ratio" ]
                if (rawFilesAvailable) keys.push("rawSave")
                keys = keys.concat([ "advanced", "speed", "size", "quality", "timeout" ])
                if (camera2FocusSupported) {
                    keys.push("focus")
                }
                if (camera2FocusSupported && Settings.mode.rawCaptureFocusMode === "manual") {
                    keys.push("distance")
                }
                if (rawAutoFocus) {
                    keys.push("afWait")
                }
                keys.push("scene")
                keys.push("noise")
                keys.push("bracket")
                keys.push("render")
                keys.push("rawFormat")
                keys.push("progressive")
                keys.push("rawExposure")
                keys.push("wb")
                keys.push("tint")
                keys.push("grid")
                if (lensFixAvailable) keys.push("lensFix")
                return keys
            }

            function camera2JpegItemKeys() {
                var keys = [ "timer", "ratio", "advanced", "speed", "size", "quality" ]
                if (camera2FocusSupported) {
                    keys.push("focus")
                }
                if (camera2FocusSupported && Settings.mode.rawCaptureFocusMode === "manual") {
                    keys.push("distance")
                }
                keys.push("scene")
                keys.push("noise")
                keys.push("bracket")
                keys.push("rawExposure")
                keys.push("grid")
                if (lensFixAvailable) keys.push("lensFix")
                return keys
            }

            function componentForKey(key) {
                switch (key) {
                case "timer": return timerSettingComponent
                case "flash": return flashSettingComponent
                case "exposure": return exposureSettingComponent
                case "iso": return isoSettingComponent
                case "filter": return filterSettingComponent
                case "advanced": return advancedModeSettingComponent
                case "ratio": return aspectSettingComponent
                case "codec": return videoCodecSettingComponent
                case "resolution": return videoResolutionSettingComponent
                case "frameRate": return videoFrameRateSettingComponent
                case "bitrate": return videoBitrateSettingComponent
                case "rawSave": return rawSaveSettingComponent
                case "speed": return speedSettingComponent
                case "size": return sizeSettingComponent
                case "quality": return qualitySettingComponent
                case "rotate": return rotateSettingComponent
                case "timeout": return timeoutSettingComponent
                case "focus": return focusSettingComponent
                case "distance": return focusDistanceSettingComponent
                case "afWait": return focusTimeoutSettingComponent
                case "scene": return sceneSettingComponent
                case "noise": return noiseReductionSettingComponent
                case "bracket": return bracketSettingComponent
                case "render": return rawRenderEngineSettingComponent
                case "rawFormat": return rawFormatSettingComponent
                case "progressive": return progressiveJpegSettingComponent
                case "rawExposure": return rawExposureSettingComponent
                case "wb": return whiteBalanceSettingComponent
                case "tint": return tintSettingComponent
                case "lensFix": return lensFixSettingComponent
                default: return gridSettingComponent
                }
            }

            function itemWidthForKey(key) {
                return ["scene", "distance", "size"].indexOf(key) >= 0 ? sceneWidth : menuWidth
            }

            function pagedItemKeys() {
                var pages = []
                var page = []
                var pageWidth = 0
                for (var i = 0; i < itemKeys.length; ++i) {
                    var key = itemKeys[i]
                    var itemWidth = itemWidthForKey(key)
                    var nextWidth = pageWidth + (page.length > 0 ? spacing : 0) + itemWidth
                    if (page.length > 0 && nextWidth > settingsAreaWidth) {
                        pages.push(page)
                        page = []
                        pageWidth = 0
                        nextWidth = itemWidth
                    }
                    page.push(key)
                    pageWidth = nextWidth
                }
                if (page.length > 0) {
                    pages.push(page)
                }
                return pages
            }

            Flickable {
                id: settingsFlickable

                width: grid.contentWidth
                height: Math.round(parent.height * (overlay.isPortrait ? 0.58 : 0.72))
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.verticalCenter: parent.verticalCenter
                anchors.verticalCenterOffset: overlay._safeTopMargin
                contentWidth: settingsRow.width
                contentHeight: settingsRow.height
                flickableDirection: Flickable.HorizontalFlick
                interactive: contentWidth > width
                visible: overlay.isPortrait || !camera2BottomDeck.active

                Row {
                    id: settingsRow

                    x: Math.max(0, (settingsFlickable.width - width) / 2)
                    anchors.verticalCenter: parent.verticalCenter
                    height: childrenRect.height
                    spacing: grid.spacing

                    Repeater {
                        model: grid.itemKeys

                        Loader {
                            width: grid.itemWidthForKey(modelData)
                            height: item ? item.implicitHeight : Theme.itemSizeMedium
                            sourceComponent: grid.componentForKey(modelData)

                            onLoaded: item.width = width
                        }
                    }
                }
            }

            ListView {
                id: settingsPager

                width: grid.settingsAreaWidth
                height: Math.round(parent.height * 0.66)
                x: Math.round((parent.width - camera2BottomDeck.width - width) / 2)
                y: Math.round((parent.height - height) / 2 + overlay._headerHeight / 2)
                orientation: ListView.Horizontal
                model: grid.pages
                interactive: visible && count > 1
                visible: camera2BottomDeck.active && !overlay.isPortrait
                clip: true
                boundsBehavior: Flickable.StopAtBounds
                snapMode: ListView.SnapOneItem
                highlightMoveDuration: 160
                onCountChanged: currentIndex = Math.min(currentIndex, Math.max(0, count - 1))

                delegate: Item {
                    readonly property var pageKeys: modelData

                    width: settingsPager.width
                    height: settingsPager.height

                    Row {
                        id: settingsRow

                        anchors {
                            top: parent.top
                            horizontalCenter: parent.horizontalCenter
                        }
                        height: childrenRect.height
                        spacing: grid.spacing

                        Repeater {
                            model: pageKeys

                            Loader {
                                width: grid.itemWidthForKey(modelData)
                                height: item ? item.implicitHeight : Theme.itemSizeMedium
                                sourceComponent: grid.componentForKey(modelData)

                                onLoaded: item.width = width
                            }
                        }
                    }
                }
            }

            Row {
                anchors {
                    horizontalCenter: settingsPager.horizontalCenter
                    top: settingsPager.bottom
                    topMargin: Theme.paddingSmall
                }
                spacing: Theme.paddingSmall
                visible: settingsPager.visible && settingsPager.count > 1

                Repeater {
                    model: settingsPager.count

                    Rectangle {
                        width: Theme.paddingSmall
                        height: width
                        radius: width / 2
                        color: index === settingsPager.currentIndex
                               ? overlay._highlightColor : Theme.lightPrimaryColor
                        opacity: index === settingsPager.currentIndex
                                 ? Theme.opacityHigh : Theme.opacityLow
                    }
                }
            }

            Component {
                id: timerSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.timerText
                    //% "Timer"
                    caption: qsTrId("procam-settings-timer")
                    header: upperHeader
                    model: [ 0, 3, 10, 15 ]
                    delegate: SettingsMenuItem {
                        settings: Settings.mode
                        property: "timer"
                        value: modelData
                        icon: Settings.timerIcon(modelData)
                    }
                }
            }

            Component {
                id: flashSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.flashText
                    //% "Flash"
                    caption: qsTrId("procam-settings-flash")
                    header: upperHeader
                    model: CameraConfigs.supportedFlashModes.length > 0
                           ? CameraConfigs.supportedFlashModes : [Camera.FlashOff]
                    delegate: SettingsMenuItem {
                        settings: Settings.mode
                        property: "flash"
                        value: modelData
                        icon: Settings.flashIcon(modelData)
                    }
                }
            }

            Component {
                id: exposureSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.exposureModeText
                    //% "Exposure"
                    caption: qsTrId("procam-settings-exposure")
                    header: upperHeader
                    model: experimentalModes.value && CameraConfigs.supportedExposureModes.length > 0
                           ? CameraConfigs.supportedExposureModes : [Camera.ExposureManual]
                    delegate: SettingsMenuItem {
                        settings: Settings.mode
                        property: "exposureMode"
                        value: modelData
                        icon: Settings.exposureModeIcon(modelData)
                    }
                }
            }

            Component {
                id: isoSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.isoText
                    caption: "ISO"
                    header: upperHeader
                    model: CameraConfigs.supportedIsoSensitivities.length > 0
                           ? CameraConfigs.supportedIsoSensitivities : [0]
                    delegate: SettingsMenuItemBase {
                        settings: Settings.mode
                        property: "iso"
                        value: modelData

                        IsoItem {
                            anchors.centerIn: parent
                            value: modelData
                        }
                    }
                }
            }

            Component {
                id: gridSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.viewfinderGridText
                    //% "Grid"
                    caption: qsTrId("procam-settings-grid")
                    header: upperHeader
                    model: Settings.viewfinderGridValues
                    delegate: SettingsMenuItem {
                        settings: Settings.global
                        property: "viewfinderGrid"
                        value: modelData
                        icon: Settings.viewfinderGridIcon(modelData)
                    }
                }
            }

            Component {
                id: lensFixSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.lensCorrectionText
                    //% "Lens fix"
                    caption: qsTrId("procam-settings-lens-fix")
                    header: upperHeader
                    settings: Settings.global
                    property: "lensCorrection"
                    valueLabel: function(value) {
                        //% "On"
                        if (value) return qsTrId("procam-common-on")
                        //% "Off"
                        return qsTrId("procam-common-off")
                    }
                    model: [ false, true ]
                }
            }

            Component {
                id: filterSettingComponent
                SettingsMenu {
                    width: grid.menuWidth
                    title: Settings.colorFiltersEnabledText
                    //% "Filter"
                    caption: qsTrId("procam-settings-filter")
                    header: upperHeader
                    model: [false, true]
                    delegate: SettingsMenuItem {
                        settings: Settings.global
                        property: "colorFiltersEnabled"
                        value: modelData
                        icon: Settings.colorFiltersIcon(modelData)
                    }
                }
            }

            Component {
                id: aspectSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    //% "Photo aspect ratio"
                    title: qsTrId("procam-settings-photo-aspect-ratio")
                    header: upperHeader
                    settings: Settings.mode
                    property: "aspectRatio"
                    //% "Ratio"
                    caption: qsTrId("procam-settings-ratio")
                    valueLabel: function(value) { return value === CameraConfigs.AspectRatio_16_9 ? "16:9" : "4:3" }
                    model: [ CameraConfigs.AspectRatio_4_3, CameraConfigs.AspectRatio_16_9 ]
                }
            }

            Component {
                id: videoResolutionSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.global.camera2VideoResolution === "2160p" ? "4K: 3840x2160"
                         : Settings.global.camera2VideoResolution === "1440p" ? "1440p: 2560x1440"
                         : Settings.global.camera2VideoResolution === "720p" ? "720p: 1280x720"
                         : "1080p: 1920x1080"
                    header: upperHeader
                    settings: Settings.global
                    property: "camera2VideoResolution"
                    //% "Size"
                    caption: qsTrId("procam-settings-size")
                    valueLabel: function(value) {
                        return value === "2160p" ? "4K" : value === "1440p" ? "1440p"
                             : value === "720p" ? "720p" : "1080p"
                    }
                    model: Settings.camera2VideoResolutions(captureView.camera2Viewfinder.cameraId)
                }
            }

            Component {
                id: videoFrameRateSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: {
                        var viewfinder = captureView.camera2Viewfinder
                        var mode = viewfinder ? viewfinder.videoFrameRateMode : "30"
                        var size = viewfinder ? viewfinder.videoResolution : "1080p"
                        if (mode === "slow") {
                            //% "Slow motion (%1): 4 times slower, no sound, no stabilization"
                            return qsTrId("procam-video-frame-rate-slow-description").arg(size)
                        } else if (mode === "120") {
                            //% "%1 at 120 frames a second with sound, no stabilization"
                            return qsTrId("procam-video-frame-rate-120-description").arg(size)
                        } else if (mode === "60") {
                            //% "%1 at 60 frames a second, no stabilization"
                            return qsTrId("procam-video-frame-rate-60-description").arg(size)
                        } else {
                            //% "30 frames a second"
                            return qsTrId("procam-video-frame-rate-30-description")
                        }
                    }
                    header: upperHeader
                    settings: Settings.global
                    property: "camera2VideoFrameRate"
                    //% "Frame rate"
                    caption: qsTrId("procam-settings-frame-rate")
                    valueLabel: function(value) {
                        //% "Slow"
                        return value === "slow" ? qsTrId("procam-video-frame-rate-slow") : value
                    }
                    model: Settings.camera2VideoFrameRates(captureView.camera2Viewfinder.cameraId, "")
                }
            }

            Component {
                id: videoCodecSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: {
                        if (Settings.global.camera2VideoCodec === "hevc") {
                            //% "HEVC: smaller files"
                            return qsTrId("procam-video-codec-hevc-description")
                        } else {
                            //% "H.264: plays everywhere"
                            return qsTrId("procam-video-codec-h264-description")
                        }
                    }
                    header: upperHeader
                    settings: Settings.global
                    property: "camera2VideoCodec"
                    //% "Codec"
                    caption: qsTrId("procam-settings-codec")
                    valueLabel: function(value) { return value === "hevc" ? "HEVC" : "H.264" }
                    model: [ "avc", "hevc" ]
                }
            }

            // Lower bitrates for smaller files (short clips to share): shares
            // of the full rate for the current size and codec, in Mbit/s.
            Component {
                id: videoBitrateSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    function bitrate(scale) {
                        var viewfinder = captureView.camera2Viewfinder
                        return Settings.camera2VideoBitrate(viewfinder ? viewfinder.videoResolution : "1080p",
                                                            Settings.global.camera2VideoCodec, scale,
                                                            viewfinder ? viewfinder.videoFrameRateMode : "30")
                    }
                    function mbit(scale) {
                        var rate = bitrate(scale) / 1000000
                        return rate >= 10 ? Math.round(rate).toString() : (Math.round(rate * 10) / 10).toString()
                    }
                    // With the 128 kbit/s audio track.
                    title: {
                        var scale = Settings.global.camera2VideoBitrateScale
                        //% "%1 Mbit/s, about %2 MB a minute"
                        return qsTrId("procam-video-bitrate-description")
                                .arg(mbit(scale))
                                .arg(Math.round((bitrate(scale) + 128000) * 60 / 8 / 1000000))
                    }
                    header: upperHeader
                    settings: Settings.global
                    property: "camera2VideoBitrateScale"
                    //% "Bitrate"
                    caption: qsTrId("procam-settings-bitrate")
                    valueLabel: function(value) { return mbit(value) }
                    model: [ 1, 0.5, 0.25, 0.125 ]
                }
            }

            Component {
                id: rawSaveSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    //% "RAW files next to the JPEG"
                    title: qsTrId("procam-settings-raw-files-next-to-jpeg")
                    header: upperHeader
                    settings: Settings.global
                    property: "rawCaptureSaveFormat"
                    caption: "RAW"
                    valueLabel: function(value) {
                        switch (value) {
                        case "raw16": return "RAW"
                        case "dng": return "DNG"
                        case "both":
                            //% "Both"
                            return qsTrId("procam-common-both")
                        default:
                            //% "Off"
                            return qsTrId("procam-common-off")
                        }
                    }
                    model: [ "none", "dng", "raw16", "both" ]
                }
            }

            Component {
                id: advancedModeSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: {
                        if (Settings.global.advancedMode) {
                            //% "Advanced mode on"
                            return qsTrId("procam-settings-advanced-mode-on")
                        } else {
                            //% "Advanced mode off"
                            return qsTrId("procam-settings-advanced-mode-off")
                        }
                    }
                    header: upperHeader
                    settings: Settings.global
                    property: "advancedMode"
                    //% "Advanced"
                    caption: qsTrId("procam-settings-advanced")
                    valueLabel: function(value) {
                        if (value) {
                            //% "On"
                            return qsTrId("procam-common-on")
                        } else {
                            //% "Off"
                            return qsTrId("procam-common-off")
                        }
                    }
                    model: [ false, true ]
                }
            }

            Component {
                id: speedSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureSpeedText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureSpeedMode"
                    //% "Speed"
                    caption: qsTrId("procam-settings-speed")
                    valueLabel: Settings.rawCaptureSpeedLabel
                    model: Settings.camera2SpeedModel()
                }
            }

            Component {
                id: sizeSettingComponent
                GridSetting {
                    width: grid.sceneWidth
                    maximumHeight: grid.gridMaximumHeight
                    header: upperHeader
                    settings: Settings.mode
                    settingProperty: "rawCaptureSize"
                    //% "Size"
                    caption: qsTrId("procam-settings-size")
                    valueLabel: function(value) { return value.replace("x", " × ") }
                    model: Settings.camera2SizeModel(Settings.mode.camera2CaptureFormat, Settings.mode.rawCaptureRawFormat)
                }
            }

            Component {
                id: qualitySettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureJpegQualityText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureJpegQuality"
                    caption: "JPEG"
                    valueLabel: function(value) { return value }
                    model: [ 75, 85, 92, 96, 100 ]
                }
            }

            Component {
                id: rotateSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureRotationText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureRotation"
                    //% "Rotate"
                    caption: qsTrId("procam-settings-rotate")
                    valueLabel: function(value) { return value + " deg" }
                    model: Settings.rawCaptureRotationModel()
                }
            }

            Component {
                id: timeoutSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureTimeoutText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureTimeout"
                    //% "Timeout"
                    caption: qsTrId("procam-settings-timeout")
                    valueLabel: function(value) { return value + " s" }
                    model: [ 10, 30, 60 ]
                }
            }

            Component {
                id: focusSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureFocusModeText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureFocusMode"
                    //% "Focus"
                    caption: qsTrId("procam-settings-focus")
                    valueLabel: function(value) {
                        switch (value) {
                        case "auto":
                            //% "Auto"
                            return qsTrId("procam-common-auto")
                        case "continuous":
                            //% "Cont."
                            return qsTrId("procam-focus-continuous-short")
                        case "manual":
                            //% "Manual"
                            return qsTrId("procam-focus-manual")
                        case "infinity":
                            //% "Infinity"
                            return qsTrId("procam-focus-infinity")
                        default:
                            //% "None"
                            return qsTrId("procam-common-none")
                        }
                    }
                    model: Settings.camera2SelectableFocusModeModel()
                }
            }

            Component {
                id: focusDistanceSettingComponent
                GridSetting {
                    width: grid.sceneWidth
                    maximumHeight: grid.gridMaximumHeight
                    header: upperHeader
                    settings: Settings.mode
                    settingProperty: "rawCaptureFocusDistance"
                    //% "Distance"
                    caption: qsTrId("procam-settings-distance")
                    valueLabel: Settings.rawCaptureFocusDistanceLabel
                    model: Settings.camera2ManualFocusDistanceModel()
                }
            }

            Component {
                id: focusTimeoutSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureFocusTimeoutText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureFocusTimeout"
                    //% "AF wait"
                    caption: qsTrId("procam-settings-af-wait")
                    valueLabel: function(value) { return value + " s" }
                    model: Settings.rawCaptureFocusTimeoutModel()
                }
            }

            Component {
                id: sceneSettingComponent
                SceneGridSetting {
                    maximumHeight: grid.gridMaximumHeight
                    width: grid.sceneWidth
                    header: upperHeader
                }
            }

            Component {
                id: progressiveJpegSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureProgressiveJpegText
                    //% "JPEG mode"
                    caption: qsTrId("procam-settings-jpeg-mode")
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureProgressiveJpeg"
                    valueLabel: function(value) {
                        if (value) {
                            //% "Progress."
                            return qsTrId("procam-jpeg-progressive-short")
                        } else {
                            //% "Standard"
                            return qsTrId("procam-common-standard")
                        }
                    }
                    model: [ false, true ]
                }
            }

            Component {
                id: rawRenderEngineSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawRenderEngineText
                    //% "Renderer"
                    caption: qsTrId("procam-settings-renderer")
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawRenderEngine"
                    valueLabel: Settings.rawRenderEngineLabel
                    model: Settings.rawRenderEngineModel()
                }
            }

            Component {
                id: rawFormatSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureRawFormatText
                    caption: "RAW"
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureRawFormat"
                    valueLabel: Settings.rawCaptureRawFormatLabel
                    model: Settings.rawCaptureRawFormatModel()
                }
            }

            Component {
                id: noiseReductionSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureNoiseReductionText
                    //% "Noise"
                    caption: qsTrId("procam-settings-noise")
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureNoiseReduction"
                    valueLabel: Settings.rawCaptureNoiseReductionLabel
                    model: Settings.camera2NoiseReductionModel()
                }
            }

            Component {
                id: bracketSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureBracketText
                    //% "Bracket"
                    caption: qsTrId("procam-settings-bracket")
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureBracket"
                    valueLabel: Settings.rawCaptureBracketLabel
                    model: Settings.camera2BracketModel()
                }
            }

            Component {
                id: rawExposureSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureExposureText
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureExposure"
                    //% "Exposure"
                    caption: qsTrId("procam-settings-exposure")
                    valueLabel: function(value) { return "x" + value }
                    model: Settings.rawCaptureExposureModel()
                }
            }

            Component {
                id: whiteBalanceSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureColorTemperatureText
                    caption: "WB"
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureColorTemperature"
                    valueLabel: function(value) {
                        if (value > 0)
                            return value + "K"
                        //% "Auto"
                        return qsTrId("procam-common-auto")
                    }
                    model: [ 0, 2000, 3200, 4500, 5500, 6500, 7500, 9000 ]
                }
            }

            Component {
                id: tintSettingComponent
                TextSettingMenu {
                    width: grid.menuWidth
                    title: Settings.rawCaptureColorTintText
                    //% "Tint"
                    caption: qsTrId("procam-settings-tint")
                    header: upperHeader
                    settings: Settings.mode
                    property: "rawCaptureColorTint"
                    valueLabel: function(value) { return value > 0 ? "+" + value : value }
                    model: [ -200, -100, -50, 0, 50, 100, 200 ]
                }
            }

        }

        HeaderLabel {
            id: upperHeader

            anchors {
                left: parent.left
                bottom: settingsPager.visible ? settingsPager.top : settingsFlickable.top
                right: parent.right
            }
            labelVerticalOffset: (Screen.hasCutouts && overlay.isPortrait)
                                 ? Screen.topCutout.height + Theme.paddingSmall : 0
            height: overlay._headerHeight
            opacity: grid.opacity
        }
    }

    Row {
        id: topRow

        property real _topRowMargin: Math.max(overlay.topButtonRowHeight/2 - overlay._menuWidth/2,
                                              (Screen.hasCutouts && overlay.isPortrait)
                                              ? (Screen.topCutout.height + Theme.paddingSmall) : 0)

        anchors.horizontalCenter: parent.horizontalCenter
        spacing: grid.spacing
        opacity: overlay._exposed ? 0.0 : _commonControlOpacity
        // The floating top bar replaces these indicators (photo and video).
        visible: opacity > 0.0 && !camera2BottomDeck.active

        function dragY(yValue) {
            return yValue != undefined ? Math.max(topRow._topRowMargin, grid.y + yValue)
                                       : topRow._topRowMargin
        }

        Item {
            height: 1
            width: overlay._menuWidth
            visible: false
        }

        Item {
            width: overlay._menuWidth
            height: width
            visible: !grid.camera2Still && CameraConfigs.supportedFlashModes.length > 0
            y: topRow.dragY(0)

            Icon {
                anchors.centerIn: parent
                color: Theme.lightPrimaryColor
                source: Settings.flashIcon(Settings.mode.flash)
            }
        }

        Item {
            width: overlay._menuWidth
            height: width
            visible: !grid.camera2Still
                     && (experimentalModes.value ? CameraConfigs.supportedExposureModes.length > 1
                                                 : CameraConfigs.supportedIsoSensitivities.length == 0)
            y: topRow.dragY(0)

            Icon {
                anchors.centerIn: parent
                color: Theme.lightPrimaryColor
                source: Settings.exposureModeIcon(experimentalModes.value ? Settings.mode.exposureMode
                                                                          : Camera.ExposureManual)
            }
        }

        Item {
            width: overlay._menuWidth
            height: width
            y: topRow.dragY(0)
            visible: !grid.camera2Still && CameraConfigs.supportedIsoSensitivities.length > 1

            IsoItem {
                anchors.centerIn: parent
                value: Settings.mode.iso
            }
        }
    }

    Item {
        width: parent.width
        opacity: grid.opacity
        visible: overlay._exposed
        anchors.bottom: parent.bottom

        CameraButton {
            background.visible: false
            enabled: !Settings.defaultSettings && parent.opacity > 0.0
            opacity: !Settings.defaultSettings ? 1.0 : 0.0
            Behavior on opacity { FadeAnimator {}}

            width: Theme.itemSizeMedium
            height: Theme.itemSizeMedium
            anchors {
                right: parent.right
                bottom: parent.bottom
            }

            icon {
                opacity: pressed ? Theme.opacityLow : 1.0
                source: "image://theme/icon-camera-reset?" + (pressed ? _highlightColor : Theme.lightPrimaryColor)
            }

            onClicked: {
                upperHeader.pressedMenu = null
                Settings.reset()
            }
        }
    }

    Column {
        x: exposureSlider.alignment == Qt.AlignLeft ? (isPortrait ? 0 : Theme.paddingLarge)
                                                    : parent.width - width - (isPortrait ? 0 : Theme.paddingLarge)
        anchors {
            verticalCenter: parent.verticalCenter
            verticalCenterOffset: isPortrait ? (reallyWideScreen ? -Theme.itemSizeSmall : Theme.paddingMedium) : 0
        }
        spacing: Theme.paddingSmall
        opacity: _commonControlOpacity
        visible: opacity > 0.0
                 && (!grid.camera2Still || !Settings.global.advancedMode)

        WhiteBalanceMenu {
            id: whiteBalanceMenu

            anchors {
                horizontalCenter: exposureSlider.horizontalCenter
                centerIn: null
            }
            enabled: !Settings.global.colorFiltersEnabled
                     || camera.imageProcessing.colorFilter === CameraImageProcessing.ColorFilterNone

            alignment: exposureSlider.alignment
            opacity: enabled ? 1.0 - settingsOpacity : 0.0
            visible: !grid.camera2Still
            spacing: Theme.paddingMedium
        }

        ExposureSlider {
            id: exposureSlider

            alignment: _overlayPosition.exposure
            enabled: !overlay.topMenuOpen && !overlay.inButtonLayout && !whiteBalanceMenu.open
            opacity: (1.0 - settingsOpacity) * (1.0 - whiteBalanceMenu.openProgress)
            // Photo and video use the tap brightness slider instead.
            visible: !grid.camera2Still && !camera2BottomDeck.active
            height: Theme.itemSizeSmall * 5
        }
    }

    Item {
        property int paddingVector: overlay.isPortrait
                                    ? -2
                                    : _overlayPosition.exposure === Qt.AlignRight ? 2 : -2

        parent: _overlayPosition.exposure === Qt.AlignRight ? overlayAnchorBL : overlayAnchorBR
        anchors {
            centerIn: parent
            verticalCenterOffset: overlay.isPortrait ? overlayAnchorBL.width*paddingVector : 0
            horizontalCenterOffset: overlay.isPortrait ? 0 : overlayAnchorBL.height*paddingVector
        }

        opacity: qrFilter.result.length !== 0 ? 1.0 : 0.0
        visible: opacity != 0.0
        Behavior on opacity { FadeAnimation {} }

        CameraButton {
            icon.source: "image://theme/icon-camera-qr"
            background.visible: false
            anchors.centerIn: parent
            onClicked: {
                var wifi = WifiQr.parse(qrFilter.result)
                if (wifi)
                    overlay.wifiCodeOpened(wifi)
                else
                    pageStack.push("QrPage.qml", { text: qrFilter.result })
            }
        }
    }

    ColorFilterView {
        id: colorFilter

        property bool ready: CameraConfigs.supportedColorFilters.length > 0
                             && Settings.global.colorFiltersEnabled && Settings.global.colorFiltersAllowed
        property var allowedFilters: [
            CameraImageProcessing.ColorFilterNone, CameraImageProcessing.ColorFilterGrayscale,
            CameraImageProcessing.ColorFilterSepia, CameraImageProcessing.ColorFilterPosterize,
            CameraImageProcessing.ColorFilterWhiteboard, CameraImageProcessing.ColorFilterBlackboard
        ]
        property var supportedFilters: {
            var filters = []
            var supportedFilters = CameraConfigs.supportedColorFilters
            for (var i = 0; i < supportedFilters.length; i++) {
                var filter = supportedFilters[i]
                if (allowedFilters.indexOf(filter) >= 0) {
                    filters.push(filter)
                }
            }
            return filters
        }

        model: ready ? supportedFilters : undefined
        anchors.bottom: parent.bottom
        orientationTransitionRunning: overlay.orientationTransitionRunning
        x: overlay.isPortrait ? 0 : exposureSlider.width + Theme.paddingMedium

        width: {
            if (overlay.isPortrait) {
                return Screen.width
            } else {
                var leftControlWidth = x
                var rightControlWidth = buttonAnchorCR.width + buttonAnchorCR.largeMargin
                var resolution = camera.viewfinder.resolution.width
                var viewfinderWidth = Screen.width * (resolution.width > 0 ? resolution.width/resolution.height : 1.2)
                return Math.min(Screen.height - rightControlWidth, viewfinderWidth) - leftControlWidth
            }
        }

        height: overlay.isPortrait ? Screen.height/11 : Theme.itemSizeMedium
        enabled: !overlay._exposed && Settings.global.colorFiltersEnabled

        onCurrentIndexChanged: update()
        onMovingChanged: update()

        function update() {
            if (!moving && !orientationTransitionRunning) {
                camera.imageProcessing.colorFilter = colorFilter.model[colorFilter.currentIndex]
            }
        }
    }

    OpacityRampEffect {
        offset: 1 - 1 / slope
        sourceItem: colorFilter
        slope: 1 + 20 * colorFilter.width / Screen.width
        visible: Settings.global.colorFiltersEnabled

        direction: OpacityRamp.BothSides
        opacity: (1.0 - settingsOpacity) * _commonControlOpacity
    }

    Item {
        id: anchorContainer

        anchors.fill: parent
        visible: overlay.inButtonLayout || layoutAnimation.running
        opacity: overlay.inButtonLayout ? 1.0 : 0.0
        Behavior on opacity {
            FadeAnimation {
                id: layoutAnimation
            }
        }

        Rectangle {
            anchors.fill: parent
            opacity: Theme.opacityOverlay
            color: "black"
        }

        Label {
            anchors {
                centerIn: parent
                verticalCenterOffset: -Theme.paddingLarge
            }
            width: overlay.isPortrait
                   ? Screen.width - (2 * Theme.itemSizeExtraLarge)
                   : Screen.width - Theme.itemSizeExtraLarge
            font.pixelSize: Theme.fontSizeExtraLarge
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.Wrap
            textFormat: Text.AutoText
            color: _highlightColor

            text: {
                if (overlay.isPortrait) {
                    //% "Select location for the portrait capture key"
                    return qsTrId("procam-capture-key-location-portrait")
                } else {
                    //% "Select location for the landscape capture key"
                    return qsTrId("procam-capture-key-location-landscape")
                }
            }
        }
    }

    ConfigurationValue {
        id: experimentalModes

        key: "/apps/procam/enable_experimental_modes"
        defaultValue: false
    }
}
