# Shared by all gesture tests. Nothing here builds or starts Moonlight itself.
QT += testlib
CONFIG += testcase no_testcase_installs c++17 cmdline
CONFIG -= debug_and_release

ROOT = $$clean_path($$PWD/../..)

# Override to test against another moonlight-common-c checkout
isEmpty(COMMON_C_SRC): COMMON_C_SRC = $$ROOT/moonlight-common-c/moonlight-common-c/src

legacy_common_c {
    DEFINES += EXPECT_MAC_GESTURES=0
    INCLUDEPATH += $$PWD/include/legacy
} else {
    DEFINES += EXPECT_MAC_GESTURES=1
    INCLUDEPATH += $$PWD/include/current
}

INCLUDEPATH += \
    $$COMMON_C_SRC \
    $$PWD \
    $$ROOT/app \
    $$ROOT/app/streaming/input \
    $$ROOT/libs/mac/include \
    $$ROOT/libs/mac/include/SDL2
