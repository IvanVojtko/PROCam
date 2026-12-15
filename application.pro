# SPDX-FileCopyrightText: 2013 - 2021 Jolla Ltd.
# SPDX-FileCopyrightText: 2025 Jolla Mobile Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

TEMPLATE = app
TARGET = procam
TARGETPATH = /usr/bin

QT += qml quick dbus
CONFIG += link_pkgconfig

SOURCES += camera.cpp

OTHER_FILES += \
        camera.qml \
        settings.qml \
        cover \
        pages \
        pages/*.qml \
        pages/gallery/*.qml \
        icons/procam-sfos.png \
        icons/172x172/procam-sfos.png \
        dconf/00-procam.txt

target.path = $$TARGETPATH

desktop.path = /usr/share/applications
desktop.files = \
            procam.desktop

icons500.path = /usr/share/icons/hicolor/500x500/apps
icons500.files = icons/procam-sfos.png

icons172.path = /usr/share/icons/hicolor/172x172/apps
icons172.files = icons/172x172/procam-sfos.png

DEPLOYMENT_PATH = /usr/share/$$TARGET
DEFINES *= DEPLOYMENT_PATH=\"\\\"\"$${DEPLOYMENT_PATH}/\"\\\"\"
qml.path = $$DEPLOYMENT_PATH
qml.files = *.qml cover pages

service.files = com.procam.camera.service
service.path  = /usr/share/dbus-1/services

oneshot.files = camera-enable-hints
oneshot.path  = /usr/lib/oneshot.d

schema.files = dconf/00-procam.txt
schema.path  = /etc/dconf/db/vendor.d/

# The sandboxed launch booster procam.desktop starts through.
usersession.path = /usr/lib/systemd/user/user-session.target.d
usersession.files = 50-procam.conf

INSTALLS += target desktop icons500 icons172 qml service schema usersession

packagesExist(qdeclarative5-boostable) {
    message("Building with qdeclarative-boostable support")
    DEFINES += HAS_BOOSTER
    PKGCONFIG += qdeclarative5-boostable
} else {
    warning("qdeclarative-boostable not available; startup times will be slower")
}
