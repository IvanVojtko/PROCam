// SPDX-FileCopyrightText: 2013 - 2024 Jolla Ltd.
// SPDX-FileCopyrightText: 2019 Open Mobile Platform LLC.
// SPDX-FileCopyrightText: 2025 Jolla Mobile Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.0
import QtMultimedia 5.4
import Nemo.KeepAlive 1.2
import Sailfish.Silica 1.0
import Sailfish.Media 1.0
import Sailfish.Policy 1.0
import com.procam.camera 1.0
import com.jolla.settings.system 1.0
import "capture"
import "gallery"

Page {
    id: page

    property QtObject camera2Viewfinder
    property QtObject videoViewfinder
    property real camera2TopInset: 0
    property bool galleryActive
    property url galleryView
    readonly property bool captureModeActive: switcherView.currentIndex === 1
    readonly property bool galleryVisible: galleryLoader.visible
    readonly property int galleryIndex: galleryLoader.item ? galleryLoader.item.currentIndex : 0
    readonly property QtObject captureModel: galleryLoader.item ? galleryLoader.item.captureModel : null

    function resetZoom() {
        switcherView.resetZoom()
    }

    function returnToCaptureMode() {
        switcherView.returnToCaptureMode()
    }

    // The shutter button's action: a photo, or starting/stopping a recording.
    function triggerCapture() {
        captureView._triggerCapture()
    }

    palette.colorScheme: Theme.LightOnDark

    _opaqueBackground: true

    allowedOrientations: captureView.inButtonLayout ? page.orientation : Orientation.All
    cutoutMode: CutoutMode.FullScreen

    Item {
        parent: page.parent

        width: page.width
        height: page.height
        rotation: page.rotation

        anchors.centerIn: parent
        z: -1

        Rectangle {
            x: galleryItem.x
            y: galleryItem.y
            width: galleryItem.width
            height: galleryItem.height
            color: "black"
            visible: galleryItem.PagedView.exposed
        }
    }

    PagedView {
        id: switcherView

        readonly property bool transitioning: moving || returnToCaptureModeTimeout.running

        function resetZoom() {
            captureView.resetZoom()
        }

        function returnToCaptureMode() {
            if (Qt.application.active) {
                if (pageStack.currentPage === page) {
                    returnToCaptureModeTimeout.restart()
                    switcherView.currentIndex = 1
                }
            } else {
                pageStack.pop(page, PageStackAction.Immediate)
                moveTo(1, PagedView.Immediate)
            }
        }

        Timer {
            id: returnToCaptureModeTimeout

            interval: 300 //switcherView.highlightMoveDuration
        }

        width: page.width
        height: page.height
        wrapMode: PagedView.NoWrap

        // The viewfinder's horizontal swipe switches photo/video (Android
        // style); the gallery opens from the thumbnail and swipes back.
        interactive: (!galleryLoader.item || !galleryLoader.item.positionLocked)
                     && !captureView.recording
                     && page.galleryActive
        currentIndex: 1
        focus: true

        Keys.onPressed: {
            if (!event.isAutoRepeat && event.key == Qt.Key_Camera) {
                switcherView.returnToCaptureMode()
            }
        }

        model: VisualItemModel {
            Item {
                id: galleryItem

                width: page.width
                height: page.height

                Loader {
                    id: galleryLoader

                    anchors.fill: parent

                    asynchronous: true
                    visible: switcherView.moving || page.galleryActive || returnToCaptureModeTimeout.running
                }

                BusyIndicator {
                    anchors.centerIn: parent
                    size: BusyIndicatorSize.Large
                    running: galleryLoader.status == Loader.Loading
                }
            }

            CaptureView {
                id: captureView

                readonly property real _viewfinderPosition: orientation == Orientation.Portrait
                                                            || orientation == Orientation.Landscape
                                                            ? parent.x + x
                                                            : -parent.x - x
                width: page.width
                height: page.height

                active: true

                viewfinder: page.videoViewfinder
                camera2Viewfinder: page.camera2Viewfinder
                camera2TopInset: page.camera2TopInset
                orientation: page.orientation
                pageRotation: page.rotation
                captureModel: page.captureModel
                orientationTransitionRunning: page.orientationTransitionRunning

                visible: switcherView.moving || captureView.active

                onGalleryRequested: switcherView.moveTo(0)

                onLoaded: {
                    if (galleryLoader.source == "") {
                        galleryLoader.setSource(galleryView, { page: page })
                    }
                }

                CameraRollHint { z: 2 }
                CameraModeHint { z: 2 }

                Binding {
                    target: captureView.viewfinder
                    property: "x"
                    value: captureView.isPortrait
                           ? captureView._viewfinderPosition
                           : 0
                }

                Binding {
                    target: captureView.viewfinder
                    property: "y"
                    // Both viewfinders fill the screen; only the slide
                    // towards the gallery moves them.
                    value: captureView._camera2ViewfinderActive
                           ? captureView.camera2TopInset
                           : !captureView.isPortrait
                             ? captureView._viewfinderPosition
                             : 0
                }
            }
        }

        onCurrentItemChanged: {
            if (!transitioning) {
                page.galleryActive = galleryItem.PagedView.isCurrentItem
                captureView.active = captureView.PagedView.isCurrentItem
            }
        }

        onTransitioningChanged: {
            if (!transitioning) {
                page.galleryActive = galleryItem.PagedView.isCurrentItem
                captureView.active = captureView.PagedView.isCurrentItem
            } else if (captureView.active) {
                if (galleryLoader.source == "") {
                    galleryLoader.setSource("gallery/GalleryView.qml", { page: page })
                } else if (galleryLoader.item) {
                    galleryLoader.item._positionViewAtBeginning()
                }
            }
        }
    }

    DisabledByMdmView {
        //% "Camera"
        activity: qsTrId("procam-camera-activity")
        enabled: !AccessPolicy.cameraEnabled
    }

    DisplayBlanking {
        // ProCam's own (Camera2) recorder is not the QtMultimedia one: its
        // state comes from the viewfinder.
        preventBlanking: (galleryLoader.item && galleryLoader.item.playing)
                         || captureView.camera.videoRecorder.recorderState == CameraRecorder.RecordingState
                         || captureView._camera2Recording
                         // Aiming a panorama's next photo can take a while.
                         || captureView.panorama.started
    }
}
