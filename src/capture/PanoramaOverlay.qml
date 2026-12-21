// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.0
import Sailfish.Silica 1.0
import "PanoramaMath.js" as PanoramaMath

// Panorama mode's guides over the viewfinder: a ring in the middle to aim
// with, and once the first photo is taken, a dot where each next photo is to
// be taken (left and right). Turning the phone moves the dots; with one in
// the ring and the phone held still, that photo is taken. When the phone is
// not upright and level, a note says so and the ring shows which way to
// turn or tilt it.
Item {
    id: root

    property var session
    property var viewfinder

    // The session's state, safe before the session is set.
    readonly property var targets: session ? session.targets : ({ "left": null, "right": null })
    readonly property var levelState: session ? session.levelState : ({ "level": true, "rotate": "", "tilt": "" })
    readonly property real yaw: session ? session.yaw : 0
    readonly property real pitch: session ? session.pitch : 0
    readonly property real roll: session ? session.roll : 0
    readonly property int photoCount: session ? session.frames.length : 0
    readonly property bool capturing: !!session && session.capturing

    // The picture's frame on screen (the viewfinder's drawn content).
    readonly property rect content: viewfinder && viewfinder.contentRect && viewfinder.contentRect.width > 0
                                    ? viewfinder.contentRect : Qt.rect(0, 0, width, height)
    readonly property real centreX: content.x + content.width / 2
    readonly property real centreY: content.y + content.height / 2
    // Across the viewfinder in portrait: the sensor's short side.
    readonly property real pixelsPerDegree: content.width / Math.max(1, session ? session.fieldOfView["short"] : 50)
    // The dot lies wholly inside the ring exactly when it is aimed at
    // (PanoramaMath.AimTolerance from the centre).
    readonly property real dotSize: Math.round(Math.max(Theme.itemSizeExtraSmall,
                                                        2 * PanoramaMath.AimTolerance * pixelsPerDegree))
    readonly property real ringSize: dotSize + Math.round(2 * PanoramaMath.AimTolerance * pixelsPerDegree)
    readonly property bool levelShown: !!session && session.levelValid && !session.level
    // "Not yet": the ring while not level, a dot once aimed at.
    readonly property color cueColor: "#ffcc00"

    // Aiming ring.
    Rectangle {
        id: ring

        x: root.centreX - width / 2
        y: root.centreY - height / 2
        width: root.ringSize
        height: width
        radius: width / 2
        color: "transparent"
        border.width: Math.max(2, Math.round(Theme.paddingSmall / 2))
        border.color: root.levelShown ? root.cueColor : Theme.lightPrimaryColor

        // Which way to turn the phone: rotate (roll) first, then tilt.
        Image {
            anchors.centerIn: parent
            width: parent.width * 0.55
            height: width
            sourceSize: Qt.size(width, height)
            visible: root.levelShown && root.levelState.rotate !== ""
            source: root.levelState.rotate === "cw" ? "panorama-rotate-cw.svg" : "panorama-rotate-ccw.svg"
        }
        Image {
            anchors.centerIn: parent
            width: parent.width * 0.5
            height: width
            sourceSize: Qt.size(width, height)
            visible: root.levelShown && root.levelState.rotate === "" && root.levelState.tilt !== ""
            rotation: root.levelState.tilt === "down" ? 180 : 0
            source: "panorama-tilt.svg"
        }
    }

    // The next photos' places.
    Repeater {
        model: [root.targets.left, root.targets.right]

        Rectangle {
            readonly property var target: modelData
            readonly property var offset: target ? PanoramaMath.targetOffset(root.yaw, root.pitch, target.yaw,
                                                                              root.pixelsPerDegree)
                                                 : ({ "x": 0, "y": 0 })
            readonly property bool aimed: !!target && PanoramaMath.aimed(root.yaw, root.pitch, target.yaw)
            readonly property real margin: width / 2 + Theme.paddingMedium

            visible: !!target && !root.capturing
            width: root.dotSize
            height: width
            radius: width / 2
            // Kept on screen at the edge while far away, so the way to turn
            // is always shown.
            x: Math.max(margin, Math.min(root.width - margin, root.centreX + offset.x)) - width / 2
            y: Math.max(margin, Math.min(root.height - margin, root.centreY + offset.y)) - height / 2
            // The ambience's colour, the ring's yellow once aimed at.
            color: aimed ? Theme.rgba(root.cueColor, 0.75) : Theme.rgba(Theme.highlightBackgroundColor, 0.7)
        }
    }

    // Notes under the ring.
    Label {
        anchors {
            horizontalCenter: parent.horizontalCenter
            top: ring.bottom
            topMargin: Theme.paddingLarge
        }
        width: Math.min(parent.width - 2 * Theme.horizontalPageMargin, implicitWidth)
        wrapMode: Text.Wrap
        horizontalAlignment: Text.AlignHCenter
        font.pixelSize: Theme.fontSizeMedium
        color: Theme.lightPrimaryColor
        style: Text.Outline
        styleColor: Theme.rgba("black", 0.6)
        visible: text !== ""
        text: {
            if (root.session && root.session.holdStill) {
                //% "Hold still, capturing…"
                return qsTrId("procam-panorama-hold-still")
            }
            if (root.levelShown) {
                //% "Keep the phone in portrait orientation and level"
                return qsTrId("procam-panorama-keep-level")
            }
            if (root.photoCount === 0 && !root.capturing) {
                //% "Take the first photo, then turn to the dots"
                return qsTrId("procam-panorama-first-photo")
            }
            return ""
        }
    }

    // How many photos the panorama has.
    Label {
        anchors {
            horizontalCenter: parent.horizontalCenter
            bottom: ring.top
            bottomMargin: Theme.paddingMedium
        }
        visible: root.photoCount > 0
        font.pixelSize: Theme.fontSizeSmall
        color: Theme.lightPrimaryColor
        style: Text.Outline
        styleColor: Theme.rgba("black", 0.6)
        //% "%n photo(s)"
        text: qsTrId("procam-panorama-photo-count", root.photoCount)
    }
}
