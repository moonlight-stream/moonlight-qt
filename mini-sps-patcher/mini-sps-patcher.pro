QT       -= core gui

TARGET = mini-sps-patcher
TEMPLATE = lib

# Build a static library
CONFIG += staticlib

# Include global qmake defs
include(../globaldefs.pri)

# Older GCC versions defaulted to GNU89
*-g++ {
    QMAKE_CFLAGS += -std=gnu99
}

SRC_DIR = $$PWD/mini-sps-patcher

SOURCES += \
    $$SRC_DIR/sps_patcher.c \
    $$SRC_DIR/h264bitstream/h264_nal.c \
    $$SRC_DIR/h264bitstream/h264_stream.c

HEADERS += \
    $$SRC_DIR/sps_patcher.h \
    $$SRC_DIR/h264bitstream/bs.h \
    $$SRC_DIR/h264bitstream/h264_stream.h

INCLUDEPATH += $$SRC_DIR
