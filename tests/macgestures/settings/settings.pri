include(../common.pri)

QT += quick quickcontrols2
SOURCES += \
    $$PWD/tst_settings.cpp \
    $$ROOT/app/settings/streamingpreferences.cpp
HEADERS += \
    $$PWD/../isolatedsettings.h \
    $$ROOT/app/settings/streamingpreferences.h

DEFINES += SETTINGS_VIEW=\\\"$$ROOT/app/gui/SettingsView.qml\\\"
