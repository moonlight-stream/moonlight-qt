include(../common.pri)

TARGET = tst_macgesture_tap
QT -= gui
SOURCES += tst_tap.mm
HEADERS += ../fakehost.h ../events.h
LIBS += -framework ApplicationServices -framework AppKit
