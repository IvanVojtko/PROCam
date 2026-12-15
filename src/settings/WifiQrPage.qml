// SPDX-FileCopyrightText: 2026 ProCam Contributors
// SPDX-License-Identifier: BSD-3-Clause

import QtQuick 2.0
import Sailfish.Silica 1.0
import Sailfish.Silica.private 1.0 as SilicaPrivate
import Connman 0.2
import "../capture/WifiQr.js" as WifiQr

// A Wi-Fi network QR code: its name and security, the password behind a
// show button, Connect (adds the network the way Settings' "Add network"
// does, then connects) and Copy password. Nothing changes without Connect.
Page {
    id: root

    // WifiQr.parse() result.
    property var network
    // Optional logger (the capture log), function(text).
    property var log

    // The lock screen camera has no Connman access and must not add networks.
    readonly property bool unlocked: Qt.application.name === "procam"
    readonly property bool connectable: unlocked && WifiQr.canConnect(network)

    // "", "starting" (Wi-Fi on, scan), "connecting", "connected", "saved"
    // (out of range; connects later), "failed".
    property string phase
    property string message
    property bool _connectRequested
    property bool _showPassword

    function _log(text) {
        if (log) log("qr wifi " + text)
    }

    function _securityLabel(kind) {
        switch (kind) {
        case "none":
            //% "None (open network)"
            return qsTrId("procam-wifi-security-none")
        case "wep":
            return "WEP"
        case "wpa":
            return "WPA/WPA2"
        case "sae":
            return "WPA3"
        default:
            //% "Enterprise (EAP)"
            return qsTrId("procam-wifi-security-eap")
        }
    }

    function _visibleService() {
        for (var i = 0; i < wifiModel.count; ++i) {
            var service = wifiModel.get(i)
            if (service && service.name === network.ssid)
                return service
        }
        return null
    }

    function connectNetwork() {
        phase = "starting"
        message = ""
        _connectRequested = false
        if (!wifiModel.powered) {
            _log("power on")
            wifiModel.powered = true
            waitTimer.restart()
        } else if (!_visibleService() && !network.hidden) {
            wifiModel.requestScan()
            waitTimer.restart()
        } else {
            _addNetwork()
        }
    }

    function _addNetwork() {
        if (phase !== "starting")
            return
        waitTimer.stop()
        var visible = _visibleService()
        var security = WifiQr.connmanSecurity(network, visible ? visible.securityType : 0)
        var path = networkManager.createServiceSync(WifiQr.connmanSettings(network, security))
        _log("add security=" + security + " visible=" + (visible !== null)
             + " powered=" + wifiModel.powered + " path=" + (path !== "" ? "yes" : "no"))
        if (path === "") {
            //% "Could not add the network"
            _fail(qsTrId("procam-wifi-add-failed"))
            return
        }
        phase = "connecting"
        connectTimer.restart()
        service.path = path
        // Properties may already be known (the same service as a scanned one).
        kickTimer.restart()
    }

    function _tryConnect() {
        if (phase !== "connecting" && phase !== "saved")
            return
        if (service.connected) {
            _connected()
        } else if (!_connectRequested && (service.available || network.hidden)) {
            _connectRequested = true
            phase = "connecting"
            _log("connect available=" + service.available)
            service.requestConnect()
        }
    }

    function _connected() {
        connectTimer.stop()
        phase = "connected"
        message = ""
        _log("connected")
    }

    function _fail(text) {
        waitTimer.stop()
        connectTimer.stop()
        phase = "failed"
        message = text
    }

    NetworkManager {
        id: networkManager
    }

    TechnologyModel {
        id: wifiModel

        name: "wifi"
        filter: TechnologyModel.AvailableServices

        onPoweredChanged: {
            if (powered && root.phase === "starting") {
                requestScan()
                waitTimer.restart()
            }
        }
        onScanRequestFinished: root._addNetwork()
    }

    NetworkService {
        id: service

        onPropertiesReady: root._tryConnect()
        onAvailableChanged: root._tryConnect()
        onConnectedChanged: if (connected && root.phase !== "connected") root._connected()
        onStateChanged: {
            if (state === "failure" && root.phase === "connecting") {
                root._log("failure error=" + error)
                if (error === "invalid-key" || error === "auth-failed")
                    //% "Wrong password"
                    root._fail(qsTrId("procam-wifi-wrong-password"))
                else
                    //% "Could not connect"
                    root._fail(qsTrId("procam-wifi-connect-failed"))
            }
        }
    }

    // Waits for Wi-Fi to come on and for a scan, then adds the network anyway.
    Timer {
        id: waitTimer
        interval: 8000
        onTriggered: root._addNetwork()
    }

    Timer {
        id: kickTimer
        interval: 1000
        onTriggered: root._tryConnect()
    }

    Timer {
        id: connectTimer
        interval: 30000
        onTriggered: {
            if (service.connected) {
                root._connected()
            } else if (!service.available && !root.network.hidden) {
                root._log("not in range")
                root.phase = "saved"
                //% "Network saved. The phone connects when it is in range."
                root.message = qsTrId("procam-wifi-saved-out-of-range")
            } else {
                root._log("timeout state=" + service.state + " error=" + service.error)
                root._fail(qsTrId("procam-wifi-connect-failed"))
            }
        }
    }

    SilicaPrivate.BackgroundRectangle {
        anchors.fill: parent
    }

    SilicaFlickable {
        anchors.fill: parent
        contentHeight: column.height + Theme.paddingLarge

        Column {
            id: column

            width: parent.width

            PageHeader {
                //% "Wi-Fi network"
                title: qsTrId("procam-wifi-title")
            }

            DetailItem {
                //% "Network"
                label: qsTrId("procam-wifi-network")
                value: root.network.ssid
            }

            DetailItem {
                //% "Security"
                label: qsTrId("procam-wifi-security")
                value: root._securityLabel(root.network.kind)
            }

            DetailItem {
                visible: root.network.hidden
                //% "Hidden"
                label: qsTrId("procam-wifi-hidden")
                //% "Yes"
                value: qsTrId("procam-wifi-yes")
            }

            Item {
                visible: root.network.password !== ""
                width: parent.width
                height: Math.max(passwordItem.height, showButton.height)

                DetailItem {
                    id: passwordItem

                    anchors.verticalCenter: parent.verticalCenter
                    width: parent.width - showButton.width
                    //% "Password"
                    label: qsTrId("procam-wifi-password")
                    value: root._showPassword ? root.network.password
                                              : root.network.password.replace(/./g, "•")
                }
                IconButton {
                    id: showButton

                    anchors {
                        right: parent.right
                        rightMargin: Theme.horizontalPageMargin - Theme.paddingMedium
                        verticalCenter: parent.verticalCenter
                    }
                    icon.source: root._showPassword ? "image://theme/icon-splus-hide-password"
                                                    : "image://theme/icon-splus-show-password"
                    onClicked: root._showPassword = !root._showPassword
                }
            }

            Item {
                width: 1
                height: Theme.paddingLarge * 2
            }

            Label {
                x: Theme.horizontalPageMargin
                width: parent.width - 2 * x
                visible: text !== ""
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                color: root.phase === "failed" ? Theme.errorColor : Theme.highlightColor
                text: {
                    if (!root.unlocked)
                        //% "Unlock the phone and open ProCam to connect."
                        return qsTrId("procam-wifi-unlock-to-connect")
                    if (!WifiQr.canConnect(root.network))
                        //% "Enterprise networks are set up in Settings > WLAN."
                        return qsTrId("procam-wifi-enterprise-in-settings")
                    if (root.phase === "starting" || root.phase === "connecting")
                        //% "Connecting..."
                        return qsTrId("procam-wifi-connecting")
                    if (root.phase === "connected")
                        //% "Connected"
                        return qsTrId("procam-wifi-connected")
                    return root.message
                }
            }

            BusyIndicator {
                anchors.horizontalCenter: parent.horizontalCenter
                size: BusyIndicatorSize.Medium
                running: root.phase === "starting" || root.phase === "connecting"
                visible: running
            }

            Item {
                width: 1
                height: Theme.paddingLarge
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                preferredWidth: Theme.buttonWidthLarge
                visible: root.connectable
                enabled: root.phase === "" || root.phase === "failed"
                //% "Connect"
                text: qsTrId("procam-wifi-connect")
                onClicked: root.connectNetwork()
            }

            Item {
                width: 1
                height: Theme.paddingMedium
            }

            Button {
                anchors.horizontalCenter: parent.horizontalCenter
                preferredWidth: Theme.buttonWidthLarge
                visible: root.network.password !== ""
                //% "Copy password"
                text: qsTrId("procam-wifi-copy-password")
                onClicked: Clipboard.text = root.network.password
            }
        }

        VerticalScrollDecorator {}
    }
}
