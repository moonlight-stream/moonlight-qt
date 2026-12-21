#include "input.h"

#include <Limelight.h>
#include "SDL_compat.h"

#include <QtMath>

// How long the mouse button will be pressed for a tap to click gesture
#define TAP_BUTTON_RELEASE_DELAY 100

// Maximum duration between finger down and finger up to register a tap click
#define TAP_CLICK_DELAY 250

// How long the fingers must be stationary to start a drag
#define DRAG_ACTIVATION_DELAY 650

// How far the finger can move before it cancels a drag or tap
#define DEAD_ZONE_DELTA 0.01f

// Maximum number of simultaneous fingers participating in tap/drag gestures
#define MAX_GESTURE_FINGERS 2

void SdlInputHandler::handleTapReleaseTimerExpired()
{
    SDL_assert(m_RelTouch.tapReleaseButton != 0);
    LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_RelTouch.tapReleaseButton);
    m_RelTouch.tapReleaseButton = 0;
}

void SdlInputHandler::triggerRelativeTapClick(char button)
{
    // Flush any pending tap click release before pressing again
    if (m_RelTouch.tapReleaseButton != 0) {
        cancelTouchTimer(m_RelTouch.tapReleaseTimer);
        handleTapReleaseTimerExpired();
    }

    LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, button);
    if (startTouchTimer(m_RelTouch.tapReleaseTimer, TAP_BUTTON_RELEASE_DELAY)) {
        m_RelTouch.tapReleaseButton = button;
    }
    else {
        LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, button);
    }
}

bool SdlInputHandler::hasLostRelativeTouchFinger() const
{
    for (int i = 0; i < MAX_TRACKED_FINGERS; i++) {
        if (m_RelTouch.fingers[i].active &&
                isTouchFingerLost(m_RelTouch.fingers[i].touchId, m_RelTouch.fingers[i].fingerId)) {
            return true;
        }
    }
    return false;
}

void SdlInputHandler::handleDragTimerExpired()
{
    SDL_assert(m_RelTouch.gestureState == RelTouchGestureState::PendingTapOrDrag);
    SDL_assert(m_RelTouch.activeFingerCount == 1 || m_RelTouch.activeFingerCount == 2);

    if (hasLostRelativeTouchFinger()) {
        resetTouchState();
        return;
    }

    // Flush any pending tap release before starting a drag
    if (m_RelTouch.tapReleaseButton != 0) {
        cancelTouchTimer(m_RelTouch.tapReleaseTimer);
        handleTapReleaseTimerExpired();
    }

    // Check how many fingers are down now to decide which button to hold down
    m_RelTouch.dragButton = (m_RelTouch.activeFingerCount == 2) ? BUTTON_RIGHT : BUTTON_LEFT;
    m_RelTouch.gestureState = RelTouchGestureState::Dragging;
    LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, m_RelTouch.dragButton);
}

void SdlInputHandler::handleRelativeFingerEvent(SDL_TouchFingerEvent* event)
{
    // Observations on Windows 10: x and y appear to be relative to 0,0 of the window client area.
    // Although SDL documentation states they are 0.0 - 1.0 float values, they can actually be higher
    // or lower than those values as touch events continue for touches started within the client area that
    // leave the client area during a drag motion.
    // dx and dy are deltas from the last touch event, not the first touch down.

    // Find this finger in our active list, or locate the first free slot for finger down
    int fingerIndex = -1;
    int firstFreeSlot = -1;
    for (int i = 0; i < MAX_TRACKED_FINGERS; i++) {
        if (m_RelTouch.fingers[i].active &&
                m_RelTouch.fingers[i].touchId == event->touchId &&
                m_RelTouch.fingers[i].fingerId == event->fingerId) {
            fingerIndex = i;
            break;
        }
        if (firstFreeSlot < 0 && !m_RelTouch.fingers[i].active) {
            firstFreeSlot = i;
        }
    }

    switch (event->type) {
    case SDL_FINGERDOWN:
        // Recover if this finger ID is already active (prior SDL_FINGERUP was lost)
        // or if any tracked finger vanished from SDL without a pending SDL_FINGERUP.
        if (fingerIndex >= 0 || (m_RelTouch.activeFingerCount > 0 && hasLostRelativeTouchFinger())) {
            resetTouchState();
            firstFreeSlot = 0;
        }

        if (firstFreeSlot < 0) {
            // Too many simultaneous fingers; ignore this contact
            return;
        }

        fingerIndex = firstFreeSlot;
        m_RelTouch.fingers[fingerIndex].active = true;
        m_RelTouch.fingers[fingerIndex].touchId = event->touchId;
        m_RelTouch.fingers[fingerIndex].fingerId = event->fingerId;
        m_RelTouch.fingers[fingerIndex].downX = event->x;
        m_RelTouch.fingers[fingerIndex].downY = event->y;
        m_RelTouch.activeFingerCount++;

        if (m_RelTouch.gestureState == RelTouchGestureState::Idle ||
                m_RelTouch.gestureState == RelTouchGestureState::PendingTapOrDrag) {
            if (m_RelTouch.activeFingerCount <= MAX_GESTURE_FINGERS) {
                m_RelTouch.gestureState = RelTouchGestureState::PendingTapOrDrag;
                m_RelTouch.lastFingerDownTime = event->timestamp;
                startTouchTimer(m_RelTouch.dragTimer, DRAG_ACTIVATION_DELAY);
            }
            else {
                // More than 2 fingers cancels any pending tap or drag gesture
                cancelTouchTimer(m_RelTouch.dragTimer);
                m_RelTouch.gestureState = RelTouchGestureState::Completed;
            }
        }
        break;

    case SDL_FINGERMOTION:
        if (fingerIndex < 0) {
            return;
        }

        // Handle cursor motion based on the position of the primary finger on screen
        if (fingerIndex == 0) {
            // The event x and y values are relative to our window width
            // and height. However, we want to scale them to be relative
            // to the host resolution. Fortunately this is easy since we
            // already have normalized values. We'll just multiply them
            // by the stream dimensions to get real X and Y values rather
            // than the client window dimensions.
            short deltaX = static_cast<short>(event->dx * m_StreamWidth);
            short deltaY = static_cast<short>(event->dy * m_StreamHeight);
            if (deltaX != 0 || deltaY != 0) {
                LiSendMouseMoveEvent(deltaX, deltaY);
            }
        }

        // If any finger moves outside the deadzone, cancel pending drags and taps
        if (m_RelTouch.gestureState == RelTouchGestureState::PendingTapOrDrag &&
                qSqrt(qPow(event->x - m_RelTouch.fingers[fingerIndex].downX, 2) +
                      qPow(event->y - m_RelTouch.fingers[fingerIndex].downY, 2)) > DEAD_ZONE_DELTA) {
            cancelTouchTimer(m_RelTouch.dragTimer);
            m_RelTouch.gestureState = RelTouchGestureState::Completed;
        }
        break;

    case SDL_FINGERUP: {
        if (fingerIndex < 0) {
            return;
        }

        int previousFingerCount = m_RelTouch.activeFingerCount;
        m_RelTouch.fingers[fingerIndex].active = false;
        m_RelTouch.activeFingerCount--;
        SDL_assert(m_RelTouch.activeFingerCount >= 0);

        cancelTouchTimer(m_RelTouch.dragTimer);

        if (m_RelTouch.activeFingerCount > 0 && hasLostRelativeTouchFinger()) {
            resetTouchState();
            return;
        }

        if (m_RelTouch.gestureState == RelTouchGestureState::Dragging) {
            // Release a left drag when the primary finger lifts, or a right drag
            // when the primary finger lifts or fewer than two fingers remain.
            if (fingerIndex == 0 ||
                    (m_RelTouch.dragButton == BUTTON_RIGHT && m_RelTouch.activeFingerCount < 2)) {
                SDL_assert(m_RelTouch.dragButton != 0);
                LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, m_RelTouch.dragButton);
                m_RelTouch.dragButton = 0;
                m_RelTouch.gestureState = RelTouchGestureState::Completed;
            }
        }
        else if (m_RelTouch.gestureState == RelTouchGestureState::PendingTapOrDrag) {
            if (event->timestamp - m_RelTouch.lastFingerDownTime < TAP_CLICK_DELAY) {
                if (previousFingerCount == 2) {
                    triggerRelativeTapClick(BUTTON_RIGHT);
                }
                else if (previousFingerCount == 1) {
                    triggerRelativeTapClick(BUTTON_LEFT);
                }
            }
            m_RelTouch.gestureState = RelTouchGestureState::Completed;
        }

        if (m_RelTouch.activeFingerCount == 0) {
            m_RelTouch.gestureState = RelTouchGestureState::Idle;
        }
        break;
    }
    }
}
