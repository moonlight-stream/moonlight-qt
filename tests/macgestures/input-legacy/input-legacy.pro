CONFIG += legacy_common_c
include(../input/input.pri)

# Must build to nothing without the gesture extension
SOURCES += $$ROOT/app/streaming/input/macgesture_tap.mm

TARGET = tst_macgesture_input_legacy
