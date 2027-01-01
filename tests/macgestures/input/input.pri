include(../common.pri)

QT += quick network svg
SOURCES += \
    $$PWD/tst_input.cpp \
    $$ROOT/app/streaming/input/input.cpp \
    $$ROOT/app/settings/streamingpreferences.cpp
HEADERS += \
    $$PWD/../fakehost.h \
    $$PWD/../isolatedsettings.h \
    $$ROOT/app/settings/streamingpreferences.h

INCLUDEPATH += \
    $$ROOT/qmdnsengine/qmdnsengine/src/include \
    $$ROOT/qmdnsengine

LIBS += -framework ApplicationServices
