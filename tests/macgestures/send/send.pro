include(../common.pri)

TARGET = tst_macgesture_send
QT -= gui
SOURCES += tst_send.cpp
HEADERS += ../fakehost.h ../events.h
LIBS += -framework ApplicationServices
