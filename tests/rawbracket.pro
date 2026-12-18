TEMPLATE = app
TARGET = tst_rawbracket
QT += core gui testlib
CONFIG += testcase console c++14 object_parallel_to_source
SOURCES += rawbracket.cpp ../src/rawbracket.cpp ../src/imageadjustments.cpp ../src/lenscorrection.cpp
HEADERS += ../src/rawbracket.h ../src/rawbracketmath.h ../src/imageadjustments.h \
        ../src/lenscorrection.h ../src/lensremap.h ../src/lensdist.h ../src/viewfield.h
