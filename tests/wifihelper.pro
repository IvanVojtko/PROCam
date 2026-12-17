# SPDX-FileCopyrightText: 2026 ProCam Contributors
# SPDX-License-Identifier: BSD-3-Clause
TEMPLATE = app
TARGET = tst_wifihelper
QT = core
CONFIG += console c++14
CONFIG -= app_bundle
SOURCES += wifihelper.cpp
HEADERS += ../wifi/wifilogic.h
