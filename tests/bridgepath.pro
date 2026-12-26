TEMPLATE = app
TARGET = tst_bridgepath
QT = core
CONFIG += console c++14
CONFIG -= app_bundle
SOURCES += bridgepath.cpp
HEADERS += ../src/bridgepath.h ../sfos-camera2-bridge/android/preview_commands.h
