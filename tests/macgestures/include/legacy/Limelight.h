// The moonlight-common-c header without the gesture extension. Any leftover use
// of the extension is a compile error, even if the submodule already has it.
#pragma once
#include_next <Limelight.h>

#undef LI_MAC_GESTURE_MAX_SIZE
#pragma GCC poison LiSupportsMacGestureEvents LiSendMacGestureEvent
