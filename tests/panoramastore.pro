# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause
TEMPLATE = app
TARGET = tst_panoramastore
QT = core
CONFIG += console c++14
CONFIG -= app_bundle
SOURCES += tst_panoramastore.cpp ../src/panoramastore.cpp
HEADERS += ../src/panoramastore.h ../src/capturenames.h
