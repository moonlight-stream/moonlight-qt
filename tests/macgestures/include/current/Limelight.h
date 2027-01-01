// The moonlight-common-c header with the gesture extension. Declares the
// extension itself if the submodule doesn't have it yet.
#pragma once
#include_next <Limelight.h>

#ifndef LI_MAC_GESTURE_MAX_SIZE
#ifdef __cplusplus
extern "C" {
#endif
#define LI_MAC_GESTURE_MAX_SIZE 296
bool LiSupportsMacGestureEvents(void);
int LiSendMacGestureEvent(const uint8_t* data, size_t length);
#ifdef __cplusplus
}
#endif
#endif
