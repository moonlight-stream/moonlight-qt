#pragma once

#include <Limelight.h>

// Only newer versions of moonlight-common-c can send gestures. Without that,
// the feature is left out of the build and not offered in the settings.
#if defined(__APPLE__) && defined(LI_MAC_GESTURE_MAX_SIZE)
#define HAVE_MAC_GESTURES
#endif

struct SDL_Window;
class MacGestureTap;
class MacGestureSend;
MacGestureTap* captureMacGestures(SDL_Window* window, MacGestureSend* stream = nullptr);
void releaseMacGestures(MacGestureTap*& tap);
