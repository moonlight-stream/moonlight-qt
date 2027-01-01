#include "streaming/session.h"

#include <Limelight.h>
#include "SDL_compat.h"
#include "settings/mappingmanager.h"
#include "utils.h"

#include <QtMath>
#include <QRegularExpression>

#include <algorithm>
#include <stdlib.h>
#include <string.h>

// How long the Start button must be pressed to toggle mouse emulation
#define MOUSE_EMULATION_LONG_PRESS_TIME 750

// How long between polling the gamepad to send virtual mouse input
#define MOUSE_EMULATION_POLLING_INTERVAL 50

// Determines how fast the mouse will move each interval
#define MOUSE_EMULATION_MOTION_MULTIPLIER 4

// Determines the maximum motion amount before allowing movement
#define MOUSE_EMULATION_DEADZONE 2

// Haptic capabilities (in addition to those from SDL_HapticQuery())
#define ML_HAPTIC_GC_RUMBLE         (1U << 16)
#define ML_HAPTIC_SIMPLE_RUMBLE     (1U << 17)
#define ML_HAPTIC_GC_TRIGGER_RUMBLE (1U << 18)

const int SdlInputHandler::k_ButtonMap[] = {
    A_FLAG, B_FLAG, X_FLAG, Y_FLAG,
    BACK_FLAG, SPECIAL_FLAG, PLAY_FLAG,
    LS_CLK_FLAG, RS_CLK_FLAG,
    LB_FLAG, RB_FLAG,
    UP_FLAG, DOWN_FLAG, LEFT_FLAG, RIGHT_FLAG,
    MISC_FLAG,
    PADDLE1_FLAG, PADDLE2_FLAG, PADDLE3_FLAG, PADDLE4_FLAG,
    TOUCHPAD_FLAG,
};

GamepadState*
SdlInputHandler::findStateForGamepad(SDL_JoystickID id)
{
    int i;

    for (i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller != nullptr && m_GamepadState[i].jsId == id) {
            SDL_assert(!m_MultiController || m_GamepadState[i].index == i);
            return &m_GamepadState[i];
        }
    }

    // We can get a spurious removal event if the device is removed
    // before or during SDL_GameControllerOpen(). This is fine to ignore.
    return nullptr;
}

static int emulatedMouseButtonForControllerButton(Uint8 button)
{
    switch (button) {
    case SDL_CONTROLLER_BUTTON_A:
        return BUTTON_LEFT;
    case SDL_CONTROLLER_BUTTON_B:
        return BUTTON_RIGHT;
    case SDL_CONTROLLER_BUTTON_X:
        return BUTTON_MIDDLE;
    case SDL_CONTROLLER_BUTTON_LEFTSHOULDER:
        return BUTTON_X1;
    case SDL_CONTROLLER_BUTTON_RIGHTSHOULDER:
        return BUTTON_X2;
    default:
        return 0;
    }
}

static void releaseEmulatedMouseButtons(GamepadState* state)
{
    for (int button = BUTTON_LEFT; button <= BUTTON_X2; button++) {
        if (state->emulatedMouseButtons & (1U << button)) {
            LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, button);
        }
    }
    state->emulatedMouseButtons = 0;
}

void SdlInputHandler::releaseAllEmulatedMouseButtons()
{
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].mouseEmulationTimer != 0) {
            releaseEmulatedMouseButtons(&m_GamepadState[i]);
        }
    }

    resetTouchState();
}

static int getGamepadButtons(GamepadState* state)
{
    // Handle Select+PS as the clickpad button on PS4/5 controllers without a clickpad mapping
    int buttons = state->buttons;
    if (state->clickpadButtonEmulationEnabled) {
        if (state->buttons == (BACK_FLAG | SPECIAL_FLAG)) {
            buttons = TOUCHPAD_FLAG;
            state->emulatedClickpadButtonDown = true;
        }
        else if (state->emulatedClickpadButtonDown) {
            buttons &= ~TOUCHPAD_FLAG;
            state->emulatedClickpadButtonDown = false;
        }
    }

    return buttons;
}

static void mergeStick(short& x, short& y, short otherX, short otherY)
{
    // Compare squared deflection in 64-bit math to avoid overflow on -32768
    // and avoid letting minor drift on one axis override larger deflection on the other.
    if ((int64_t)x * x + (int64_t)y * y < (int64_t)otherX * otherX + (int64_t)otherY * otherY) {
        x = otherX;
        y = otherY;
    }
}

void SdlInputHandler::sendGamepadState(GamepadState* state)
{
    SDL_assert(m_GamepadMask == 0x1 || m_MultiController);

    int buttons = 0;
    unsigned char lt = 0;
    unsigned char rt = 0;
    short lsX = 0;
    short lsY = 0;
    short rsX = 0;
    short rsY = 0;

    if (m_MultiController) {
        if (state->mouseEmulationTimer == 0) {
            buttons = getGamepadButtons(state);
            lt = state->lt;
            rt = state->rt;
            lsX = state->lsX;
            lsY = state->lsY;
            rsX = state->rsX;
            rsY = state->rsY;
        }
    }
    else {
        // When in single controller mode, merge all active gamepad state together
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            GamepadState* other = &m_GamepadState[i];
            if (other->controller == nullptr || other->mouseEmulationTimer != 0) {
                continue;
            }

            if (other->index == state->index) {
                buttons |= getGamepadButtons(other);
                lt = qMax(lt, other->lt);
                rt = qMax(rt, other->rt);
                mergeStick(lsX, lsY, other->lsX, other->lsY);
                mergeStick(rsX, rsY, other->rsX, other->rsY);
            }
        }
    }

    LiSendMultiControllerEvent(state->index,
                               m_GamepadMask,
                               buttons,
                               lt,
                               rt,
                               lsX,
                               lsY,
                               rsX,
                               rsY);
}

void SdlInputHandler::sendGamepadBatteryState(GamepadState* state, SDL_JoystickPowerLevel level)
{
    uint8_t batteryPercentage;
    uint8_t batteryState;

    // SDL's battery reporting capabilities are quite limited. Notably, we cannot
    // tell the battery level while charging (or even if a battery is present).
    // We also cannot tell the percentage of charge exactly in any case.
    switch (level)
    {
    case SDL_JOYSTICK_POWER_UNKNOWN:
        batteryState = LI_BATTERY_STATE_UNKNOWN;
        batteryPercentage = LI_BATTERY_PERCENTAGE_UNKNOWN;
        break;
    case SDL_JOYSTICK_POWER_WIRED:
        batteryState = LI_BATTERY_STATE_CHARGING;
        batteryPercentage = LI_BATTERY_PERCENTAGE_UNKNOWN;
        break;
    case SDL_JOYSTICK_POWER_EMPTY:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 5;
        break;
    case SDL_JOYSTICK_POWER_LOW:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 20;
        break;
    case SDL_JOYSTICK_POWER_MEDIUM:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 50;
        break;
    case SDL_JOYSTICK_POWER_FULL:
        batteryState = LI_BATTERY_STATE_DISCHARGING;
        batteryPercentage = 90;
        break;
    default:
        return;
    }

    LiSendControllerBatteryEvent(state->index, batteryState, batteryPercentage);
}

Uint32 SdlInputHandler::mouseEmulationTimerCallback(Uint32 interval, void *param)
{
    // Push an event to the main thread to avoid racing with GamepadState updates or teardown
    SDL_Event event = {};
    event.type = SDL_USEREVENT;
    event.user.code = SDL_CODE_MOUSE_EMULATION_TICK;
    event.user.data1 = param;
    SDL_PushEvent(&event);

    return interval;
}

void SdlInputHandler::handleMouseEmulationTick(int slot)
{
    if (slot < 0 || slot >= MAX_GAMEPADS) {
        return;
    }

    GamepadState* gamepad = &m_GamepadState[slot];
    if (gamepad->controller == nullptr || gamepad->mouseEmulationTimer == 0) {
        return;
    }

    int rawX;
    int rawY;

    // Determine which analog stick is currently receiving the strongest input
    if (abs(gamepad->lsX) + abs(gamepad->lsY) > abs(gamepad->rsX) + abs(gamepad->rsY)) {
        rawX = gamepad->lsX;
        rawY = -gamepad->lsY;
    }
    else {
        rawX = gamepad->rsX;
        rawY = -gamepad->rsY;
    }

    float deltaX;
    float deltaY;

    // Produce a base vector for mouse movement with increased speed as we deviate further from center
    deltaX = qPow(rawX / 32766.0f * MOUSE_EMULATION_MOTION_MULTIPLIER, 3);
    deltaY = qPow(rawY / 32766.0f * MOUSE_EMULATION_MOTION_MULTIPLIER, 3);

    // Enforce deadzones
    deltaX = deltaX > MOUSE_EMULATION_DEADZONE ? deltaX - MOUSE_EMULATION_DEADZONE :
             deltaX < -MOUSE_EMULATION_DEADZONE ? deltaX + MOUSE_EMULATION_DEADZONE : 0;
    deltaY = deltaY > MOUSE_EMULATION_DEADZONE ? deltaY - MOUSE_EMULATION_DEADZONE :
             deltaY < -MOUSE_EMULATION_DEADZONE ? deltaY + MOUSE_EMULATION_DEADZONE : 0;

    if (deltaX != 0 || deltaY != 0) {
        LiSendMouseMoveEvent((short)deltaX, (short)deltaY);
    }
}

static void updateAnalogStickAxis(short& value, short newValue, bool& dirty)
{
#ifdef STEAM_LINK
    // Use a deadzone on Steam Link to reduce CPU usage from idle joysticks
    newValue = abs(newValue) < 1500 ? 0 : newValue;
#endif
    dirty |= (newValue != value);
    value = newValue;
}

static void updateTriggerAxis(unsigned char& value, unsigned char newValue, bool& dirty)
{
#ifdef STEAM_LINK
    // Use a deadzone on Steam Link to reduce CPU usage from idle joysticks
    newValue = newValue < 10 ? 0 : newValue;
#endif
    dirty |= (newValue != value);
    value = newValue;
}

void SdlInputHandler::handleControllerAxisEvent(SDL_ControllerAxisEvent* event)
{
    SDL_JoystickID gameControllerId = event->which;
    GamepadState* state = findStateForGamepad(gameControllerId);
    if (state == NULL) {
        return;
    }

    // Batch all pending axis motion events for this gamepad to save CPU time
    SDL_Event nextEvent;
    bool dirty = false;
    for (;;) {
        switch (event->axis)
        {
            case SDL_CONTROLLER_AXIS_LEFTX:
                updateAnalogStickAxis(state->lsX, event->value, dirty);
                break;
            case SDL_CONTROLLER_AXIS_LEFTY:
                // Signed values have one more negative value than
                // positive value, so inverting the sign on -32768
                // could actually cause the value to overflow and
                // wrap around to be negative again. Avoid that by
                // capping the value at 32767.
                updateAnalogStickAxis(state->lsY, -qMax(event->value, (short)-32767), dirty);
                break;
            case SDL_CONTROLLER_AXIS_RIGHTX:
                updateAnalogStickAxis(state->rsX, event->value, dirty);
                break;
            case SDL_CONTROLLER_AXIS_RIGHTY:
                updateAnalogStickAxis(state->rsY, -qMax(event->value, (short)-32767), dirty);
                break;
            case SDL_CONTROLLER_AXIS_TRIGGERLEFT:
                updateTriggerAxis(state->lt, (unsigned char)(event->value * 255UL / 32767), dirty);
                break;
            case SDL_CONTROLLER_AXIS_TRIGGERRIGHT:
                updateTriggerAxis(state->rt, (unsigned char)(event->value * 255UL / 32767), dirty);
                break;
            default:
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Unhandled controller axis: %d",
                            event->axis);
                break;
        }

        // Only batch consecutive axis motion events for this gamepad so we don't
        // reorder axis updates past intervening button or device events.
        if (SDL_PeepEvents(&nextEvent, 1, SDL_PEEKEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) <= 0 ||
                nextEvent.type != SDL_CONTROLLERAXISMOTION) {
            break;
        }

        event = &nextEvent.caxis;
        if (event->which != gameControllerId) {
            // Stop batching if a different gamepad interrupts us
            break;
        }

        // Remove the next event to batch
        SDL_PeepEvents(&nextEvent, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT);
    }

    // Only send the gamepad state to the host if it's not in mouse emulation mode
    if (state->mouseEmulationTimer == 0 && dirty) {
        sendGamepadState(state);
    }
}

void SdlInputHandler::handleControllerButtonEvent(SDL_ControllerButtonEvent* event)
{
    if (event->button >= SDL_arraysize(k_ButtonMap)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No mapping for gamepad button: %u",
                    event->button);
        return;
    }

    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    if (m_SwapFaceButtons) {
        switch (event->button) {
        case SDL_CONTROLLER_BUTTON_A:
            event->button = SDL_CONTROLLER_BUTTON_B;
            break;
        case SDL_CONTROLLER_BUTTON_B:
            event->button = SDL_CONTROLLER_BUTTON_A;
            break;
        case SDL_CONTROLLER_BUTTON_X:
            event->button = SDL_CONTROLLER_BUTTON_Y;
            break;
        case SDL_CONTROLLER_BUTTON_Y:
            event->button = SDL_CONTROLLER_BUTTON_X;
            break;
        }
    }

    if (event->state == SDL_PRESSED) {
        state->buttons |= k_ButtonMap[event->button];

        if (event->button == SDL_CONTROLLER_BUTTON_START) {
            state->lastStartDownTime = SDL_GetTicks();
        }
        else if (state->mouseEmulationTimer != 0) {
            int emulatedButton = emulatedMouseButtonForControllerButton(event->button);
            if (emulatedButton != 0) {
                state->emulatedMouseButtons |= (1U << emulatedButton);
                LiSendMouseButtonEvent(BUTTON_ACTION_PRESS, emulatedButton);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_UP) {
                LiSendScrollEvent(1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_DOWN) {
                LiSendScrollEvent(-1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_RIGHT) {
                LiSendHScrollEvent(1);
            }
            else if (event->button == SDL_CONTROLLER_BUTTON_DPAD_LEFT) {
                LiSendHScrollEvent(-1);
            }
        }
    }
    else {
        state->buttons &= ~k_ButtonMap[event->button];

        if (event->button == SDL_CONTROLLER_BUTTON_START) {
            if (SDL_GetTicks() - state->lastStartDownTime > MOUSE_EMULATION_LONG_PRESS_TIME) {
                if (state->mouseEmulationTimer != 0) {
                    releaseEmulatedMouseButtons(state);
                    SDL_RemoveTimer(state->mouseEmulationTimer);
                    state->mouseEmulationTimer = 0;

                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Mouse emulation deactivated");
                    Session::get()->notifyMouseEmulationMode(false);
                }
                else if (m_GamepadMouse) {
                    void* slotParam = (void*)(uintptr_t)(state - m_GamepadState);
                    state->mouseEmulationTimer = SDL_AddTimer(MOUSE_EMULATION_POLLING_INTERVAL, SdlInputHandler::mouseEmulationTimerCallback, slotParam);

                    // Send a neutral state for this gamepad before suppressing updates
                    sendGamepadState(state);

                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "Mouse emulation active");
                    Session::get()->notifyMouseEmulationMode(true);
                }
            }
        }
        else if (state->mouseEmulationTimer != 0) {
            int emulatedButton = emulatedMouseButtonForControllerButton(event->button);
            if (emulatedButton != 0 && (state->emulatedMouseButtons & (1U << emulatedButton))) {
                state->emulatedMouseButtons &= ~(1U << emulatedButton);
                LiSendMouseButtonEvent(BUTTON_ACTION_RELEASE, emulatedButton);
            }
        }
    }

    // Handle Start+Select+L1+R1 as a gamepad quit combo
    if (state->buttons == (PLAY_FLAG | BACK_FLAG | LB_FLAG | RB_FLAG) && qgetenv("NO_GAMEPAD_QUIT") != "1") {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Detected quit gamepad button combo");

        // Push a quit event to the main loop
        SDL_Event event;
        event.type = SDL_QUIT;
        event.quit.timestamp = SDL_GetTicks();
        SDL_PushEvent(&event);

        // Clear buttons down on this gamepad
        LiSendMultiControllerEvent(state->index, m_GamepadMask,
                                   0, 0, 0, 0, 0, 0, 0);
        return;
    }

    // Handle Select+L1+R1+X as a gamepad overlay combo
    if (state->buttons == (BACK_FLAG | LB_FLAG | RB_FLAG | X_FLAG)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Detected stats toggle gamepad combo");

        // Toggle the stats overlay
        Session::get()->getOverlayManager().setOverlayState(Overlay::OverlayDebug,
                                                            !Session::get()->getOverlayManager().isOverlayEnabled(Overlay::OverlayDebug));

        // Clear buttons down on this gamepad
        LiSendMultiControllerEvent(state->index, m_GamepadMask,
                                   0, 0, 0, 0, 0, 0, 0);
        return;
    }

    // Only send the gamepad state to the host if it's not in mouse emulation mode
    if (state->mouseEmulationTimer == 0) {
        sendGamepadState(state);
    }
}

#if SDL_VERSION_ATLEAST(2, 0, 14)

void SdlInputHandler::handleControllerSensorEvent(SDL_ControllerSensorEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    switch (event->sensor) {
    case SDL_SENSOR_ACCEL:
        if (state->accelReportPeriodMs &&
                SDL_TICKS_PASSED(event->timestamp, state->lastAccelEventTime + state->accelReportPeriodMs) &&
                memcmp(event->data, state->lastAccelEventData, sizeof(event->data)) != 0) {
            memcpy(state->lastAccelEventData, event->data, sizeof(event->data));
            state->lastAccelEventTime = event->timestamp;

            LiSendControllerMotionEvent((uint8_t)state->index, LI_MOTION_TYPE_ACCEL, event->data[0], event->data[1], event->data[2]);
        }
        break;
    case SDL_SENSOR_GYRO:
        if (state->gyroReportPeriodMs &&
                SDL_TICKS_PASSED(event->timestamp, state->lastGyroEventTime + state->gyroReportPeriodMs) &&
                memcmp(event->data, state->lastGyroEventData, sizeof(event->data)) != 0) {
            memcpy(state->lastGyroEventData, event->data, sizeof(event->data));
            state->lastGyroEventTime = event->timestamp;

            // Convert rad/s to deg/s
            LiSendControllerMotionEvent((uint8_t)state->index, LI_MOTION_TYPE_GYRO,
                                        event->data[0] * 57.2957795f,
                                        event->data[1] * 57.2957795f,
                                        event->data[2] * 57.2957795f);
        }
        break;
    }
}

void SdlInputHandler::handleControllerTouchpadEvent(SDL_ControllerTouchpadEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    uint8_t eventType;
    switch (event->type) {
    case SDL_CONTROLLERTOUCHPADDOWN:
        eventType = LI_TOUCH_EVENT_DOWN;
        break;
    case SDL_CONTROLLERTOUCHPADUP:
        eventType = LI_TOUCH_EVENT_UP;
        break;
    case SDL_CONTROLLERTOUCHPADMOTION:
        eventType = LI_TOUCH_EVENT_MOVE;
        break;
    default:
        return;
    }

    LiSendControllerTouchEvent2((uint8_t)state->index, eventType,
                                (uint8_t)event->touchpad, event->finger,
                                event->x, event->y, event->pressure);
}

#endif

#if SDL_VERSION_ATLEAST(2, 24, 0)

void SdlInputHandler::handleJoystickBatteryEvent(SDL_JoyBatteryEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state == NULL) {
        return;
    }

    sendGamepadBatteryState(state, event->level);
}

#endif

void SdlInputHandler::reconcileGamepadMask()
{
    if (!m_MultiController) {
        return;
    }

    // Wait until all queued controller arrival events have been processed before
    // pruning any pre-populated bits from m_GamepadMask.
    SDL_Event pendingAdd;
    if (SDL_PeepEvents(&pendingAdd, 1, SDL_PEEKEVENT, SDL_CONTROLLERDEVICEADDED, SDL_CONTROLLERDEVICEADDED) != 0) {
        return;
    }

    int actualMask = 0;
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller != nullptr) {
            actualMask |= (1 << m_GamepadState[i].index);
        }
    }

    int staleMask = m_GamepadMask & ~actualMask;
    if (staleMask != 0) {
        m_GamepadMask = actualMask;
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            if (staleMask & (1 << i)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Clearing stale gamepad %d from mask",
                            i);
                LiSendMultiControllerEvent(i, m_GamepadMask,
                                           0, 0, 0, 0, 0, 0, 0);
            }
        }
    }
}

void SdlInputHandler::handleControllerDeviceAdded(SDL_ControllerDeviceEvent* event)
{
    GamepadState* state;
    int i;
    const char* name;
    SDL_GameController* controller;
    const char* mapping;
    char guidStr[33];
    uint32_t hapticCaps;

    controller = SDL_GameControllerOpen(event->which);
    if (controller == NULL) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Failed to open gamepad: %s",
                     SDL_GetError());
        return;
    }

    // SDL_CONTROLLERDEVICEADDED can be reported multiple times for the same
    // gamepad in rare cases, because SDL doesn't fixup the device index in
    // the SDL_CONTROLLERDEVICEADDED event if an unopened gamepad disappears
    // before we've processed the add event.
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller == controller) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Received duplicate add event for controller index: %d",
                        event->which);
            SDL_GameControllerClose(controller);
            return;
        }
    }

    // We used to use SDL_GameControllerGetPlayerIndex() here but that
    // can lead to strange issues due to bugs in Windows where an Xbox
    // controller will join as player 2, even though no player 1 controller
    // is connected at all. This pretty much screws any attempt to use
    // the gamepad in single player games, so just assign them in order from 0.
    i = 0;

    for (; i < MAX_GAMEPADS; i++) {
        SDL_assert(m_GamepadState[i].controller != controller);
        if (m_GamepadState[i].controller == NULL) {
            // Found an empty slot
            break;
        }
    }

    if (i == MAX_GAMEPADS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "No open gamepad slots found!");
        SDL_GameControllerClose(controller);
        return;
    }

    SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(SDL_GameControllerGetJoystick(controller)),
                              guidStr, sizeof(guidStr));
    if (m_IgnoreDeviceGuids.contains(guidStr, Qt::CaseInsensitive))
    {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Skipping ignored device with GUID: %s",
                    guidStr);
        SDL_GameControllerClose(controller);
        return;
    }

    state = &m_GamepadState[i];
    if (m_MultiController) {
        state->index = i;

#if SDL_VERSION_ATLEAST(2, 0, 12)
        // This will change indicators on the controller to show the assigned
        // player index. For Xbox 360 controllers, that means updating the LED
        // ring to light up the corresponding quadrant for this player.
        SDL_GameControllerSetPlayerIndex(controller, state->index);
#endif
    }
    else {
        // Always player 1 in single controller mode
        state->index = 0;
    }

    state->controller = controller;
    state->jsId = SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(state->controller));

    hapticCaps = 0;
#if SDL_VERSION_ATLEAST(2, 0, 18)
    hapticCaps |= SDL_GameControllerHasRumble(controller) ? ML_HAPTIC_GC_RUMBLE : 0;
    hapticCaps |= SDL_GameControllerHasRumbleTriggers(controller) ? ML_HAPTIC_GC_TRIGGER_RUMBLE : 0;
#elif SDL_VERSION_ATLEAST(2, 0, 9)
    // Perform a tiny rumbles to see if haptics are supported.
    // NB: We cannot use zeros for rumble intensity or SDL will not actually call the JS driver
    // and we'll get a (potentially false) success value returned.
    hapticCaps |= SDL_GameControllerRumble(controller, 1, 1, 1) == 0 ? ML_HAPTIC_GC_RUMBLE : 0;
#if SDL_VERSION_ATLEAST(2, 0, 14)
    hapticCaps |= SDL_GameControllerRumbleTriggers(controller, 1, 1, 1) == 0 ? ML_HAPTIC_GC_TRIGGER_RUMBLE : 0;
#endif
#else
    state->haptic = SDL_HapticOpenFromJoystick(SDL_GameControllerGetJoystick(state->controller));
    state->hapticEffectId = -1;
    state->hapticMethod = GAMEPAD_HAPTIC_METHOD_NONE;
    if (state->haptic != nullptr) {
        // Query for supported haptic effects
        hapticCaps = SDL_HapticQuery(state->haptic);
        hapticCaps |= SDL_HapticRumbleSupported(state->haptic) ?
                        ML_HAPTIC_SIMPLE_RUMBLE : 0;

        if ((SDL_HapticQuery(state->haptic) & SDL_HAPTIC_LEFTRIGHT) == 0) {
            if (SDL_HapticRumbleSupported(state->haptic)) {
                if (SDL_HapticRumbleInit(state->haptic) == 0) {
                    state->hapticMethod = GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE;
                }
            }
            if (state->hapticMethod == GAMEPAD_HAPTIC_METHOD_NONE) {
                SDL_HapticClose(state->haptic);
                state->haptic = nullptr;
            }
        } else {
            state->hapticMethod = GAMEPAD_HAPTIC_METHOD_LEFTRIGHT;
        }
    }
    else {
        hapticCaps = 0;
    }
#endif

    mapping = SDL_GameControllerMapping(state->controller);
    name = SDL_GameControllerName(state->controller);

    uint16_t vendorId = SDL_GameControllerGetVendor(state->controller);
    uint16_t productId = SDL_GameControllerGetProduct(state->controller);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Gamepad %d (player %d) is: %s (VID/PID: 0x%.4x/0x%.4x) (haptic capabilities: 0x%x) (mapping: %s -> %s)",
                i,
                state->index,
                name != nullptr ? name : "<null>",
                vendorId,
                productId,
                hapticCaps,
                guidStr,
                mapping != nullptr ? mapping : "<null>");
    if (mapping != nullptr) {
        SDL_free((void*)mapping);
    }

    // Add this gamepad to the gamepad mask
    if (m_MultiController) {
        // NB: Don't assert that it's unset here because we will already
        // have the mask set for initially attached gamepads to avoid confusing
        // apps running on the host.
        m_GamepadMask |= (1 << state->index);
    }
    else {
        SDL_assert(m_GamepadMask == 0x1);
    }

    SDL_JoystickPowerLevel powerLevel = SDL_JoystickCurrentPowerLevel(SDL_GameControllerGetJoystick(state->controller));

#if SDL_VERSION_ATLEAST(2, 0, 14)
    // On SDL 2.0.14 and later, we can provide enhanced controller information to the host PC
    // for it to use as a hint for the type of controller to emulate.
    uint32_t supportedButtonFlags = 0;
    for (int i = 0; i < (int)SDL_arraysize(k_ButtonMap); i++) {
        if (SDL_GameControllerHasButton(state->controller, (SDL_GameControllerButton)i)) {
            supportedButtonFlags |= k_ButtonMap[i];
        }
    }

    uint32_t capabilities = 0;
    if (SDL_GameControllerGetBindForAxis(state->controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT).bindType == SDL_CONTROLLER_BINDTYPE_AXIS ||
        SDL_GameControllerGetBindForAxis(state->controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT).bindType == SDL_CONTROLLER_BINDTYPE_AXIS) {
        // We assume these are analog triggers if the binding is to an axis rather than a button
        capabilities |= LI_CCAP_ANALOG_TRIGGERS;
    }
    if (hapticCaps & ML_HAPTIC_GC_RUMBLE) {
        capabilities |= LI_CCAP_RUMBLE;
    }
    if (hapticCaps & ML_HAPTIC_GC_TRIGGER_RUMBLE) {
        capabilities |= LI_CCAP_TRIGGER_RUMBLE;
    }
    if (SDL_GameControllerGetNumTouchpads(state->controller) > 0) {
        capabilities |= LI_CCAP_TOUCHPAD;
        if (SDL_GameControllerGetNumTouchpads(state->controller) > 1) {
            capabilities |= LI_CCAP_DUAL_TOUCHPAD;
        }
    }
    if (SDL_GameControllerHasSensor(state->controller, SDL_SENSOR_ACCEL)) {
        capabilities |= LI_CCAP_ACCEL;
    }
    if (SDL_GameControllerHasSensor(state->controller, SDL_SENSOR_GYRO)) {
        capabilities |= LI_CCAP_GYRO;
    }
    if (powerLevel != SDL_JOYSTICK_POWER_UNKNOWN || SDL_VERSION_ATLEAST(2, 24, 0)) {
        capabilities |= LI_CCAP_BATTERY_STATE;
    }
    if (SDL_GameControllerHasLED(state->controller)) {
        capabilities |= LI_CCAP_RGB_LED;
    }

    uint8_t type;
    switch (SDL_GameControllerGetType(state->controller)) {
    case SDL_CONTROLLER_TYPE_XBOX360:
    case SDL_CONTROLLER_TYPE_XBOXONE:
        type = LI_CTYPE_XBOX;
        break;
    case SDL_CONTROLLER_TYPE_PS3:
    case SDL_CONTROLLER_TYPE_PS4:
    case SDL_CONTROLLER_TYPE_PS5:
        type = LI_CTYPE_PS;
        break;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO:
#if SDL_VERSION_ATLEAST(2, 24, 0)
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
#endif
        type = LI_CTYPE_NINTENDO;
        break;
    default:
        // These Steam Controller VID/PID combos come from SDL's controller_list.h
        // TODO: Use SDL_GAMEPAD_TYPE_STEAM on SDL 3.6+
        if (vendorId == 0x28de) {
            switch (productId) {
            case 0x1101:
            case 0x1102:
            case 0x1105:
            case 0x1106:
            case 0x1142:
            case 0x1201:
            case 0x1202:
            case 0x1205:
            case 0x1302:
            case 0x1303:
            case 0x1304:
            case 0x1305:
                type = LI_CTYPE_STEAM;
                break;
            default:
                type = LI_CTYPE_UNKNOWN;
                break;
            }
        }
        else {
            type = LI_CTYPE_UNKNOWN;
        }
        break;
    }

    // If this is a PlayStation controller that doesn't have a touchpad button mapped,
    // we'll allow the Select+PS button combo to act as the touchpad.
    state->clickpadButtonEmulationEnabled =
#if SDL_VERSION_ATLEAST(2, 0, 14)
        SDL_GameControllerGetBindForButton(state->controller, SDL_CONTROLLER_BUTTON_TOUCHPAD).bindType == SDL_CONTROLLER_BINDTYPE_NONE &&
#endif
        type == LI_CTYPE_PS;

    LiSendControllerArrivalEvent(state->index, m_GamepadMask, type, supportedButtonFlags, capabilities);
#else

    // Send an empty event to tell the PC we've arrived
    sendGamepadState(state);
#endif

    // Send a power level if it's known at this time
    if (powerLevel != SDL_JOYSTICK_POWER_UNKNOWN) {
        sendGamepadBatteryState(state, powerLevel);
    }
}

void SdlInputHandler::handleControllerDeviceRemoved(SDL_ControllerDeviceEvent* event)
{
    GamepadState* state = findStateForGamepad(event->which);
    if (state != NULL) {
        if (state->mouseEmulationTimer != 0) {
            releaseEmulatedMouseButtons(state);
            Session::get()->notifyMouseEmulationMode(false);
            SDL_RemoveTimer(state->mouseEmulationTimer);
        }

        SDL_GameControllerClose(state->controller);

#if !SDL_VERSION_ATLEAST(2, 0, 9)
        if (state->haptic != nullptr) {
            SDL_HapticClose(state->haptic);
        }
#endif

        // Remove this from the gamepad mask in MC-mode
        if (m_MultiController) {
            SDL_assert(m_GamepadMask & (1 << state->index));
            m_GamepadMask &= ~(1 << state->index);
        }
        else {
            SDL_assert(m_GamepadMask == 0x1);
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Gamepad %d is gone",
                    state->index);

        // Send a final event to let the PC know this gamepad is gone
        LiSendMultiControllerEvent(state->index, m_GamepadMask,
                                   0, 0, 0, 0, 0, 0, 0);

        // Clear all remaining state from this slot
        SDL_memset(state, 0, sizeof(*state));
    }
}

void SdlInputHandler::handleControllerDeviceEvent(SDL_ControllerDeviceEvent* event)
{
    if (event->type == SDL_CONTROLLERDEVICEADDED) {
        handleControllerDeviceAdded(event);
    }
    else if (event->type == SDL_CONTROLLERDEVICEREMOVED) {
        handleControllerDeviceRemoved(event);
    }

    reconcileGamepadMask();
}

void SdlInputHandler::handleJoystickArrivalEvent(SDL_JoyDeviceEvent* event)
{
    SDL_assert(event->type == SDL_JOYDEVICEADDED);

    if (!SDL_IsGameController(event->which)) {
        char guidStr[33];
        SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(event->which),
                                  guidStr, sizeof(guidStr));
        const char* name = SDL_JoystickNameForIndex(event->which);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Joystick discovered with no mapping: %s %s",
                    name ? name : "<UNKNOWN>",
                    guidStr);
        SDL_Joystick* joy = SDL_JoystickOpen(event->which);
        if (joy != nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Number of axes: %d | Number of buttons: %d | Number of hats: %d",
                        SDL_JoystickNumAxes(joy), SDL_JoystickNumButtons(joy),
                        SDL_JoystickNumHats(joy));
            SDL_JoystickClose(joy);
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Unable to open joystick for query: %s",
                        SDL_GetError());
        }
    }
}

void SdlInputHandler::rumble(unsigned short controllerNumber, unsigned short lowFreqMotor, unsigned short highFreqMotor)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller == nullptr || m_GamepadState[i].index != controllerNumber) {
            continue;
        }

#if SDL_VERSION_ATLEAST(2, 0, 9)
        SDL_GameControllerRumble(m_GamepadState[i].controller, lowFreqMotor, highFreqMotor, 30000);
#else
        // Check if the controller supports haptics (and if the controller exists at all)
        SDL_Haptic* haptic = m_GamepadState[i].haptic;
        if (haptic == nullptr) {
            continue;
        }

        // Stop the last effect we played
        if (m_GamepadState[i].hapticMethod == GAMEPAD_HAPTIC_METHOD_LEFTRIGHT) {
            if (m_GamepadState[i].hapticEffectId >= 0) {
                SDL_HapticDestroyEffect(haptic, m_GamepadState[i].hapticEffectId);
                m_GamepadState[i].hapticEffectId = -1;
            }
        } else if (m_GamepadState[i].hapticMethod == GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE) {
            SDL_HapticRumbleStop(haptic);
        }

        // If this callback is telling us to stop both motors, don't bother queuing a new effect
        if (lowFreqMotor == 0 && highFreqMotor == 0) {
            continue;
        }

        if (m_GamepadState[i].hapticMethod == GAMEPAD_HAPTIC_METHOD_LEFTRIGHT) {
            SDL_HapticEffect effect;
            SDL_memset(&effect, 0, sizeof(effect));
            effect.type = SDL_HAPTIC_LEFTRIGHT;

            // The effect should last until we are instructed to stop or change it
            effect.leftright.length = SDL_HAPTIC_INFINITY;

            // SDL haptics range from 0-32767 but XInput uses 0-65535, so divide by 2 to correct for SDL's scaling
            effect.leftright.large_magnitude = lowFreqMotor / 2;
            effect.leftright.small_magnitude = highFreqMotor / 2;

            // Play the new effect
            m_GamepadState[i].hapticEffectId = SDL_HapticNewEffect(haptic, &effect);
            if (m_GamepadState[i].hapticEffectId >= 0) {
                SDL_HapticRunEffect(haptic, m_GamepadState[i].hapticEffectId, 1);
            }
        } else if (m_GamepadState[i].hapticMethod == GAMEPAD_HAPTIC_METHOD_SIMPLERUMBLE) {
            SDL_HapticRumblePlay(haptic,
                                 std::min(1.0, (GAMEPAD_HAPTIC_SIMPLE_HIFREQ_MOTOR_WEIGHT*highFreqMotor +
                                                GAMEPAD_HAPTIC_SIMPLE_LOWFREQ_MOTOR_WEIGHT*lowFreqMotor) / 65535.0),
                                 SDL_HAPTIC_INFINITY);
        }
#endif
    }
}

void SdlInputHandler::rumbleTriggers(uint16_t controllerNumber, uint16_t leftTrigger, uint16_t rightTrigger)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller != nullptr && m_GamepadState[i].index == controllerNumber) {
            SDL_GameControllerRumbleTriggers(m_GamepadState[i].controller, leftTrigger, rightTrigger, 30000);
        }
    }
#endif
}

void SdlInputHandler::setMotionEventState(uint16_t controllerNumber, uint8_t motionType, uint16_t reportRateHz)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

    uint16_t reportRateHzLimit;
    if (Utils::getEnvironmentVariableOverride("SENSOR_REPORT_RATE_LIMIT_HZ", &reportRateHzLimit) &&
        reportRateHz > reportRateHzLimit) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Sensor report rate limited to %u Hz by environment variable",
                    reportRateHzLimit);
        reportRateHz = reportRateHzLimit;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    SDL_SensorType sensorType;
    switch (motionType) {
    case LI_MOTION_TYPE_ACCEL:
        sensorType = SDL_SENSOR_ACCEL;
        break;
    case LI_MOTION_TYPE_GYRO:
        sensorType = SDL_SENSOR_GYRO;
        break;
    default:
        return;
    }

    uint32_t reportPeriodMs = reportRateHz ? SDL_max(1000U / reportRateHz, 1U) : 0;
    bool sensorEnabled = false;

    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller == nullptr || m_GamepadState[i].index != controllerNumber) {
            continue;
        }

        if (!SDL_GameControllerHasSensor(m_GamepadState[i].controller, sensorType)) {
            continue;
        }

        // Only enable motion sensors on a single controller per index to avoid
        // streaming conflicting interleaved sensor readings to the host.
        bool shouldEnable = reportRateHz != 0 && !sensorEnabled;
        if (shouldEnable && SDL_GameControllerSetSensorEnabled(m_GamepadState[i].controller, sensorType, SDL_TRUE) == 0) {
            if (motionType == LI_MOTION_TYPE_ACCEL) {
                m_GamepadState[i].accelReportPeriodMs = reportPeriodMs;
            }
            else {
                m_GamepadState[i].gyroReportPeriodMs = reportPeriodMs;
            }
            sensorEnabled = true;
        }
        else {
            if (motionType == LI_MOTION_TYPE_ACCEL) {
                m_GamepadState[i].accelReportPeriodMs = 0;
            }
            else {
                m_GamepadState[i].gyroReportPeriodMs = 0;
            }
            SDL_GameControllerSetSensorEnabled(m_GamepadState[i].controller, sensorType, SDL_FALSE);
        }
    }
#endif
}

void SdlInputHandler::setControllerLED(uint16_t controllerNumber, uint8_t r, uint8_t g, uint8_t b)
{
    // Make sure the controller number is within our supported count
    if (controllerNumber >= MAX_GAMEPADS) {
        return;
    }

#if SDL_VERSION_ATLEAST(2, 0, 14)
    for (int i = 0; i < MAX_GAMEPADS; i++) {
        if (m_GamepadState[i].controller != nullptr && m_GamepadState[i].index == controllerNumber) {
            SDL_GameControllerSetLED(m_GamepadState[i].controller, r, g, b);
        }
    }
#endif
}

void SdlInputHandler::setAdaptiveTriggers(uint16_t controllerNumber, DualSenseOutputReport *report){

#if SDL_VERSION_ATLEAST(2, 0, 16)
    // Make sure the controller number is within our supported count
    if (controllerNumber < MAX_GAMEPADS) {
        for (int i = 0; i < MAX_GAMEPADS; i++) {
            if (m_GamepadState[i].controller != nullptr &&
                m_GamepadState[i].index == controllerNumber &&
                SDL_GameControllerGetType(m_GamepadState[i].controller) == SDL_CONTROLLER_TYPE_PS5) {
                SDL_GameControllerSendEffect(m_GamepadState[i].controller, report, sizeof(*report));
            }
        }
    }
#endif

    SDL_free(report);
}

QString SdlInputHandler::getUnmappedGamepads()
{
    QString ret;

    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) failed: %s",
                     SDL_GetError());
    }

    MappingManager mappingManager;
    mappingManager.applyMappings();

    int numJoysticks = SDL_NumJoysticks();
    for (int i = 0; i < numJoysticks; i++) {
        if (!SDL_IsGameController(i)) {
            char guidStr[33];
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i),
                                      guidStr, sizeof(guidStr));
            const char* name = SDL_JoystickNameForIndex(i);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Unmapped joystick: %s %s",
                        name ? name : "<UNKNOWN>",
                        guidStr);
            SDL_Joystick* joy = SDL_JoystickOpen(i);
            if (joy != nullptr) {
                int numButtons = SDL_JoystickNumButtons(joy);
                int numHats = SDL_JoystickNumHats(joy);
                int numAxes = SDL_JoystickNumAxes(joy);

                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Number of axes: %d | Number of buttons: %d | Number of hats: %d",
                            numAxes, numButtons, numHats);

                if ((numAxes >= 4 && numAxes <= 8) && numButtons >= 8 && numHats <= 1) {
                    SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                "Joystick likely to be an unmapped game controller");
                    if (!ret.isEmpty()) {
                        ret += ", ";
                    }

                    // Sanitize controller name to prevent Qt text rendering crashes
                    QString safeName = name ? QString::fromUtf8(name) : QString("<UNKNOWN>");
                    // Remove any null bytes or control characters that could cause issues
                    safeName.replace(QChar('\0'), "");
                    safeName.remove(QRegularExpression("[\\x00-\\x1F\\x7F]"));
                    // Limit length to prevent excessive memory usage
                    if (safeName.length() > 128) {
                        safeName = safeName.left(125) + "...";
                    }
                    // Fallback if sanitization resulted in empty string
                    if (safeName.isEmpty()) {
                        safeName = "<INVALID_NAME>";
                    }

                    ret += safeName;
                }

                SDL_JoystickClose(joy);
            }
            else {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "Unable to open joystick for query: %s",
                            SDL_GetError());
            }
        }
    }

    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);

    // Flush stale events so they aren't processed by the main session event loop
    SDL_FlushEvents(SDL_JOYDEVICEADDED, SDL_JOYDEVICEREMOVED);
    SDL_FlushEvents(SDL_CONTROLLERDEVICEADDED, SDL_CONTROLLERDEVICEREMAPPED);

    return ret;
}

int SdlInputHandler::getAttachedGamepadMask()
{
    int count;
    int mask;

    if (!m_MultiController) {
        // Player 1 is always present in non-MC mode
        return 0x1;
    }

    count = mask = 0;
    int numJoysticks = SDL_NumJoysticks();
    for (int i = 0; i < numJoysticks; i++) {
        if (SDL_IsGameController(i)) {
            char guidStr[33];
            SDL_JoystickGetGUIDString(SDL_JoystickGetDeviceGUID(i),
                                      guidStr, sizeof(guidStr));

            if (!m_IgnoreDeviceGuids.contains(guidStr, Qt::CaseInsensitive) && count < MAX_GAMEPADS)
            {
                mask |= (1 << count++);
            }
        }
    }

    return mask;
}
