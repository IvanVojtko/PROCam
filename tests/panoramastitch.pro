# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause
TEMPLATE = app
TARGET = tst_panoramastitch
QT = core gui
CONFIG += console c++14 release
CONFIG -= app_bundle
QMAKE_CXXFLAGS_RELEASE += -O3
LIBS += -lpthread
SOURCES += tst_panoramastitch.cpp ../src/panoramastitch.cpp
HEADERS += ../src/panoramastitch.h
