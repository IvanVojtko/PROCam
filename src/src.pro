# SPDX-FileCopyrightText: 2014 - 2021 Jolla Ltd.
# SPDX-FileCopyrightText: 2025 Jolla Mobile Ltd
#
# SPDX-License-Identifier: BSD-3-Clause

TEMPLATE = lib
TARGET  = vividcameraplugin
TARGET = $$qtLibraryTarget($$TARGET)

MODULENAME = com/procam/camera
TARGETPATH = $$[QT_INSTALL_QML]/$$MODULENAME

QT += gui-private qml quick multimedia concurrent dbus
CONFIG += plugin link_pkgconfig c++14

PKGCONFIG += mlite5 systemsettings libtiff-4 libexif egl glesv2

# The version EXIF names as Software. The RPM build passes it
# (PROCAM_VERSION=%{version}), cut before the SDK's +branch.date.commit
# suffix; other builds say "dev".
!isEmpty(PROCAM_VERSION): DEFINES += PROCAM_VERSION=\\\"$$section(PROCAM_VERSION, +, 0, 0)\\\"

# The RAW pipeline is long, vectorizable loops: -O3 vectorizes them fully
# (GCC's -O2 only takes the cheapest cases) and maths functions that never
# set errno can vectorize too. NaN/Inf checks stay valid (no -ffast-math).
# Appended after the SDK's -O2, so it wins. About 11% faster per burst on
# the host benchmark, a third faster merge.
QMAKE_CXXFLAGS_RELEASE += -O3 -fno-math-errno
# Falling off the end of a value-returning function is undefined; with
# optimisation GCC runs on into whatever code follows.
QMAKE_CXXFLAGS += -Werror=return-type
# quirc (QR decoding, src/3rdparty/quirc) is built through quirc.c.
OTHER_FILES += 3rdparty/quirc/*

SOURCES += rawbracket.cpp \
        rawpipeline.cpp \
        rawpipelinemath.cpp \
        raisr.cpp \
        mldenoise.cpp \
        camera2preview.cpp \
        scenescan.cpp \
        quirc.c \
        previewnode.cpp \
        cameraplugin.cpp \
        capturemodel.cpp \
        declarativecameraextensions.cpp \
        exifutils.cpp \
        heicencode.cpp \
        dnglensshading.cpp \
        lenscorrection.cpp \
        imageadjustments.cpp \
        declarativesettings.cpp \
        panoramastitch.cpp \
        panoramastitcher.cpp \
        panoramastore.cpp \
        cameraconfigs.cpp

HEADERS += rawbracket.h rawbracketmath.h \
        rawpipeline.h rawpipelinemath.h rawframecheck.h raisr.h mldenoise.h photoaspect.h \
        previewsize.h previewaids.h videoencoderlimits.h storagefolders.h photostage.h bridgepath.h capturenames.h \
        camera2preview.h gyrotrace.h \
        scenescan.h \
        previewnode.h \
        capturemodel.h \
        declarativecameraextensions.h \
        exifutils.h \
        heicencode.h \
        dnglensshading.h \
        lenscorrection.h lensdist.h lensremap.h viewfield.h \
        imageadjustments.h \
        declarativesettings.h \
        panoramastitch.h panoramastitcher.h panoramastore.h \
        cameraconfigs.h

DEFINES += \
        DEPLOYMENT_PATH=\"\\\"\"$${TARGETPATH}/\"\\\"\"

import.files = \
        DisabledByMdmView.qml \
        CameraPage.qml \
        capture \
        gallery \
        qmldir \
        settings \
        settings.qml \
        calibration

import.path = $$TARGETPATH
target.path = $$TARGETPATH

INSTALLS += target import

OTHER_FILES = \
        DisabledByMdmView.qml \
        CameraPage.qml \
        capture/*.qml \
        capture/*.js \
        gallery/*.qml \
        settings/*.qml \
        settings/*.js \
        settings.qml \
        qmldir
