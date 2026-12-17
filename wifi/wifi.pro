# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause

# procam-wifi: the Wi-Fi helper ProCam hands a scanned Wi-Fi code to. It
# holds the network permissions ProCam itself does not have (see
# wificonnector.h); the user approves them the first time they tap Connect.
TEMPLATE = app
TARGET = procam-wifi
QT = core dbus
CONFIG += c++14

# Started through the generic launch booster (Sailjail's D-Bus activation
# runs invoker --type=generic), which loads a PIE with an exported main.
QMAKE_CXXFLAGS += -fPIC -fvisibility=hidden -fvisibility-inlines-hidden
QMAKE_LFLAGS += -pie -rdynamic
QMAKE_CXXFLAGS += -Werror=return-type

SOURCES += main.cpp wificonnector.cpp
HEADERS += wificonnector.h wifilogic.h

target.path = /usr/bin

desktop.path = /usr/share/applications
desktop.files = procam-wifi.desktop

# The helper's own permissions, and procam.profile, which lets ProCam call
# the helper and nothing else (Sailjail adds <desktop file name>.profile to
# an app's sandbox by itself).
sailjail.path = /etc/sailjail/permissions
sailjail.files = \
        sailjail/ProCamWifiPower.permission \
        sailjail/ProCamWifiAdd.permission \
        sailjail/ProCamWifiConnect.permission \
        sailjail/procam.profile

INSTALLS += target desktop sailjail
