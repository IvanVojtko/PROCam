# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause
TEMPLATE = app
TARGET = tst_photostage
QT = core
CONFIG += console c++14
CONFIG -= app_bundle
SOURCES += photostage.cpp
HEADERS += ../src/photostage.h
