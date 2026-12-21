#include "input.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include <SDL_syswm.h>
#include "streaming/streamutils.h"

#include <QtMath>

// How long the fingers must be stationary to start a right click
#define LONG_PRESS_ACTIVATION_DELAY 650

// How far the finger can move before it cancels a right click
#define LONG_PRESS_ACTIVATION_DELTA 0.01f

// How long the double tap deadzone stays in effect between touch up and touch down
#define DOUBLE_TAP_DEAD_ZONE_DELAY 250

// How far the finger can move before it can override the double tap deadzone
#define DOUBLE_TAP_DEAD_ZONE_DELTA 0.025f

static void sendAbsoluteTouchPosition(SDL_Window* window, int streamWidth, int streamHeight, SDL_TouchFingerEvent* event)
{
    SDL_Rect src, dst;
    int windowWidth, windowHeight;

    SDL_GetWindowSize(window, &windowWidth, &windowHeight);

    src.x = src.y = 0;
    src.w = streamWidth;
    src.h = streamHeight;

    dst.x = dst.y = 0;
    dst.w = windowWidth;
    dst.h = windowHeight;

    // Use the stream and window sizes to determine the video region
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    // Scale window-relative events to be video-relative and clamp to video region
    short x = qMin(qMax((int)(event->x * windowWidth), dst.x), dst.x + dst.w);
    short y = qMin(qMax((int)(event->y * windowHeight), dst.y), dst.y + dst.h);

    // Update the cursor position relative to the video region
    LiSendMousePositionEvent(x - dst.x, y - dst.y, dst.w, dst.h);
}

void SdlInputHandler::handleLongPressTimerExpired()
{
    SDL_assert(m_AbsTouch.active && m_AbsTouch.pressedButton == BUTTON_LEFT);

    if (isTouchFingerLost(m_AbsTouch.touchId, m_AbsTouch.fingerId)) {
        resetTouchState();
        return;
    }

    // Raise the left click and start a right click
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, BUTTON_LEFT);
    LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_RIGHT);
    m_AbsTouch.pressedButton = BUTTON_RIGHT;
}

void SdlInputHandler::disableTouchFeedback()
{
    SDL_SysWMinfo info;

    SDL_VERSION(&info.version);
    SDL_GetWindowWMInfo(m_Window, &info);

#ifdef Q_OS_WIN32
    if (info.subsystem == SDL_SYSWM_WINDOWS) {
        constexpr FEEDBACK_TYPE feedbackTypes[] = {
            FEEDBACK_TOUCH_CONTACTVISUALIZATION,
            FEEDBACK_PEN_BARRELVISUALIZATION,
            FEEDBACK_PEN_TAP,
            FEEDBACK_PEN_DOUBLETAP,
            FEEDBACK_PEN_PRESSANDHOLD,
            FEEDBACK_PEN_RIGHTTAP,
            FEEDBACK_TOUCH_TAP,
            FEEDBACK_TOUCH_DOUBLETAP,
            FEEDBACK_TOUCH_PRESSANDHOLD,
            FEEDBACK_TOUCH_RIGHTTAP,
            FEEDBACK_GESTURE_PRESSANDTAP,
        };

        for (FEEDBACK_TYPE ft : feedbackTypes) {
            BOOL val = FALSE;
            SetWindowFeedbackSetting(info.info.win.window, ft, 0, sizeof(val), &val);
        }
    }
#endif
}

void SdlInputHandler::handleAbsoluteFingerEvent(SDL_TouchFingerEvent* event)
{
    SDL_Rect src, dst;
    int windowWidth, windowHeight;

    SDL_GetWindowSize(m_Window, &windowWidth, &windowHeight);

    src.x = src.y = 0;
    src.w = m_StreamWidth;
    src.h = m_StreamHeight;

    dst.x = dst.y = 0;
    dst.w = windowWidth;
    dst.h = windowHeight;

    // Scale window-relative events to be video-relative and clamp to video region
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);
    float vidrelx = qMin(qMax((int)(event->x * windowWidth), dst.x), dst.x + dst.w) - dst.x;
    float vidrely = qMin(qMax((int)(event->y * windowHeight), dst.y), dst.y + dst.h) - dst.y;

    uint8_t eventType;
    switch (event->type) {
    case SDL_FINGERDOWN:
        eventType = LI_TOUCH_EVENT_DOWN;
        break;
    case SDL_FINGERMOTION:
        eventType = LI_TOUCH_EVENT_MOVE;
        break;
    case SDL_FINGERUP:
        eventType = LI_TOUCH_EVENT_UP;
        break;
    default:
        return;
    }

    uint32_t pointerId;

    // If the pointer ID is larger than we can fit, just CRC it and use that as the ID.
    if ((uint64_t)event->fingerId > UINT32_MAX) {
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
        QByteArrayView bav((char*)&event->fingerId, sizeof(event->fingerId));
        pointerId = qChecksum(bav);
#else
        pointerId = qChecksum((char*)&event->fingerId, sizeof(event->fingerId));
#endif
    }
    else {
        pointerId = (uint32_t)event->fingerId;
    }

    // Try to send it as a native pen/touch event, otherwise fall back to our touch emulation
    if (LiGetHostFeatureFlags() & LI_FF_PEN_TOUCH_EVENTS) {
#if SDL_VERSION_ATLEAST(2, 0, 22)
        bool isPen = false;

        int numTouchDevices = SDL_GetNumTouchDevices();
        for (int i = 0; i < numTouchDevices; i++) {
            if (event->touchId == SDL_GetTouchDevice(i)) {
                const char* touchName = SDL_GetTouchName(i);

                // SDL will report "pen" as the name of pen input devices on Windows.
                // https://github.com/libsdl-org/SDL/pull/5926
                isPen = touchName && SDL_strcmp(touchName, "pen") == 0;
                break;
            }
        }

        if (isPen) {
            LiSendPenEvent(eventType, LI_TOOL_TYPE_PEN, 0, vidrelx / dst.w, vidrely / dst.h, event->pressure,
                           0.0f, 0.0f, LI_ROT_UNKNOWN, LI_TILT_UNKNOWN);
        }
        else
#endif
        {
            LiSendTouchEvent(eventType, pointerId, vidrelx / dst.w, vidrely / dst.h, event->pressure,
                             0.0f, 0.0f, LI_ROT_UNKNOWN);
        }

        if (!m_DisabledTouchFeedback) {
            // Disable touch feedback when passing touch natively
            disableTouchFeedback();
            m_DisabledTouchFeedback = true;
        }
    }
    else {
        emulateAbsoluteFingerEvent(event);
    }
}

void SdlInputHandler::emulateAbsoluteFingerEvent(SDL_TouchFingerEvent* event)
{
    // Observations on Windows 10: x and y appear to be relative to 0,0 of the window client area.
    // Although SDL documentation states they are 0.0 - 1.0 float values, they can actually be higher
    // or lower than those values as touch events continue for touches started within the client area that
    // leave the client area during a drag motion.
    // dx and dy are deltas from the last touch event, not the first touch down.

    switch (event->type) {
    case SDL_FINGERDOWN:
        // Recover if the previous finger vanished from SDL without delivering SDL_FINGERUP
        // (e.g. OS gesture cancellation, device reset, or reused finger ID).
        if (m_AbsTouch.active &&
                ((m_AbsTouch.touchId == event->touchId && m_AbsTouch.fingerId == event->fingerId) ||
                 isTouchFingerLost(m_AbsTouch.touchId, m_AbsTouch.fingerId))) {
            resetTouchState();
        }

        // Ignore touch down events if a primary finger is already active
        if (m_AbsTouch.active) {
            return;
        }

        // Don't reposition for finger down events within the deadzone. This makes double-clicking easier.
        if (!m_AbsTouch.hasLastUp ||
                event->timestamp - m_AbsTouch.lastUpTime > DOUBLE_TAP_DEAD_ZONE_DELAY ||
                qSqrt(qPow(event->x - m_AbsTouch.lastUpX, 2) + qPow(event->y - m_AbsTouch.lastUpY, 2)) > DOUBLE_TAP_DEAD_ZONE_DELTA) {
            sendAbsoluteTouchPosition(m_Window, m_StreamWidth, m_StreamHeight, event);
        }

        m_AbsTouch.active = true;
        m_AbsTouch.touchId = event->touchId;
        m_AbsTouch.fingerId = event->fingerId;
        m_AbsTouch.downX = event->x;
        m_AbsTouch.downY = event->y;
        m_AbsTouch.pressedButton = BUTTON_LEFT;

        // Start/restart the long press timer
        startTouchTimer(m_AbsTouch.longPressTimer, LONG_PRESS_ACTIVATION_DELAY);

        // Left button down on finger down
        LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, BUTTON_LEFT);
        break;

    case SDL_FINGERMOTION:
        if (!m_AbsTouch.active ||
                event->touchId != m_AbsTouch.touchId ||
                event->fingerId != m_AbsTouch.fingerId) {
            return;
        }

        if (qSqrt(qPow(event->x - m_AbsTouch.downX, 2) + qPow(event->y - m_AbsTouch.downY, 2)) > LONG_PRESS_ACTIVATION_DELTA) {
            // Moved too far since touch down. Cancel the long press timer.
            cancelTouchTimer(m_AbsTouch.longPressTimer);
        }

        sendAbsoluteTouchPosition(m_Window, m_StreamWidth, m_StreamHeight, event);
        break;

    case SDL_FINGERUP:
        if (!m_AbsTouch.active ||
                event->touchId != m_AbsTouch.touchId ||
                event->fingerId != m_AbsTouch.fingerId) {
            return;
        }

        sendAbsoluteTouchPosition(m_Window, m_StreamWidth, m_StreamHeight, event);

        m_AbsTouch.hasLastUp = true;
        m_AbsTouch.lastUpTime = event->timestamp;
        m_AbsTouch.lastUpX = event->x;
        m_AbsTouch.lastUpY = event->y;
        m_AbsTouch.active = false;

        // Cancel the long press timer
        cancelTouchTimer(m_AbsTouch.longPressTimer);

        // Release whichever button is currently held
        SDL_assert(m_AbsTouch.pressedButton != 0);
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_AbsTouch.pressedButton);
        m_AbsTouch.pressedButton = 0;
        break;
    }
}
