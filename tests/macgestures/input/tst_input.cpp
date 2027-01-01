// Runs the real SdlInputHandler focus and capture code. SDL, the rest of the
// input handling and the event tap are replaced, so no device is opened.
#include <QtTest>

#include "streaming/session.h"
#include "settings/mappingmanager.h"
#include "streaming/input/macgesture_tap.h"
#include "isolatedsettings.h"
#include "utils.h"

#if EXPECT_MAC_GESTURES
#include "fakehost.h"
#endif

namespace Fake {
    static SDL_Window* const window = reinterpret_cast<SDL_Window*>(0x1000);
    static SDL_Window* keyboardFocus;
    static Uint32 windowFlags;
    static SDL_bool relativeMouse;

    // The event tap
    static bool tapAvailable;
    static int captures;
    static int releases;
    static bool armed;
#if EXPECT_MAC_GESTURES
    static MacGestureSend* sender;
#endif
}

#if EXPECT_MAC_GESTURES
MacGestureTap* captureMacGestures(SDL_Window* window, MacGestureSend* stream)
{
    Fake::captures++;
    Fake::sender = stream;
    Fake::armed = Fake::tapAvailable && window == Fake::window;
    return Fake::armed ? reinterpret_cast<MacGestureTap*>(0x2000) : nullptr;
}

void releaseMacGestures(MacGestureTap*& tap)
{
    if (tap) {
        Fake::releases++;
        Fake::armed = false;
        tap = nullptr;
    }
}
#endif

class TestMacGestureInput : public QObject
{
    Q_OBJECT

private:
    IsolatedSettings m_Settings;
    StreamingPreferences* m_Prefs = nullptr;
    QScopedPointer<SdlInputHandler> m_Handler;

    void startStream(bool enabled = true)
    {
        m_Prefs->macGestures = enabled;
        m_Handler.reset(new SdlInputHandler(*m_Prefs, 1920, 1080));
        m_Handler->setWindow(Fake::window);
    }

    void setFocus(bool focused)
    {
        Fake::keyboardFocus = focused ? Fake::window : nullptr;
        if (focused) {
            m_Handler->notifyFocusGained();
        }
        else {
            m_Handler->notifyFocusLost();
        }
    }

private slots:
    void initTestCase()
    {
        QVERIFY(m_Settings.isValid());
        m_Prefs = StreamingPreferences::get();
    }

    void init()
    {
#if EXPECT_MAC_GESTURES
        FakeHost::reset();
#endif
        Fake::keyboardFocus = Fake::window;
        Fake::windowFlags = SDL_WINDOW_INPUT_FOCUS | SDL_WINDOW_FULLSCREEN;
        Fake::relativeMouse = SDL_FALSE;
        Fake::tapAvailable = true;
        Fake::captures = 0;
        Fake::releases = 0;
        Fake::armed = false;
    }

    void cleanup()
    {
        m_Handler.reset();
        QVERIFY(!Fake::armed);
    }

#if !EXPECT_MAC_GESTURES
    void neverCapturesWithoutExtension()
    {
        startStream();
        m_Handler->setCaptureActive(true);
        setFocus(false);
        setFocus(true);
        QCOMPARE(Fake::captures, 0);
    }
#else
    void neverCapturesUnlessEnabled()
    {
        startStream(false);
        m_Handler->setCaptureActive(true);
        setFocus(false);
        setFocus(true);
        QCOMPARE(Fake::captures, 0);
    }

    void neverCapturesForUnsupportedHost()
    {
        FakeHost::supported = false;
        startStream();
        m_Handler->setCaptureActive(true);
        setFocus(true);
        QCOMPARE(Fake::captures, 0);
    }

    void needsInputCapture()
    {
        startStream();
        setFocus(true);
        QCOMPARE(Fake::captures, 0);

        m_Handler->setCaptureActive(true);
        QCOMPARE(Fake::captures, 1);
        QVERIFY(Fake::armed);

        m_Handler->setCaptureActive(false);
        QVERIFY(!Fake::armed);
        QCOMPARE(Fake::releases, 1);
    }

    void needsFocus()
    {
        startStream();
        Fake::keyboardFocus = nullptr;
        m_Handler->setCaptureActive(true);
        QCOMPARE(Fake::captures, 0);

        setFocus(true);
        QVERIFY(Fake::armed);
    }

    void needsWindow()
    {
        startStream();
        m_Handler->setWindow(nullptr);
        Fake::keyboardFocus = nullptr;
        m_Handler->setCaptureActive(true);
        QCOMPARE(Fake::captures, 0);
    }

    // Full-screen keeps the mouse captured when focus is lost
    void releasesOnFocusLoss()
    {
        startStream();
        m_Handler->setCaptureActive(true);
        QVERIFY(Fake::armed);

        const auto sender = Fake::sender;
        QVERIFY(sender);
        setFocus(false);
        QVERIFY(!Fake::armed);
        QVERIFY(m_Handler->isCaptureActive());

        setFocus(true);
        QVERIFY(Fake::armed);
        QCOMPARE(Fake::captures, 2);
        QCOMPARE(Fake::sender, sender);
    }

    void capturesOnlyOnce()
    {
        startStream();
        m_Handler->setCaptureActive(true);
        m_Handler->setCaptureActive(true);
        setFocus(true);
        QCOMPARE(Fake::captures, 1);
    }

    void triesAgainAfterPermissionWasGranted()
    {
        Fake::tapAvailable = false;
        startStream();
        m_Handler->setCaptureActive(true);
        QVERIFY(!Fake::armed);

        Fake::tapAvailable = true;
        setFocus(false);
        setFocus(true);
        QVERIFY(Fake::armed);
    }

    void releasesWithHandler()
    {
        startStream();
        m_Handler->setCaptureActive(true);
        QVERIFY(Fake::armed);
        m_Handler.reset();
        QVERIFY(!Fake::armed);
        QCOMPARE(Fake::releases, 1);
    }
#endif
};

// The parts of Moonlight which input.cpp calls into
Session* Session::s_ActiveSession;
void Session::notifyMouseEmulationMode(bool) {}
MappingManager::MappingManager() {}
void MappingManager::applyMappings() {}
bool WMUtils::isRunningDesktopEnvironment() { return true; }
bool WMUtils::isRunningWayland() { return false; }
bool WMUtils::isGpuSlow() { return false; }
void SdlInputHandler::raiseAllKeys() {}
bool SdlInputHandler::isMouseInVideoRegion(int, int, int, int) { return true; }
int SdlInputHandler::getAttachedGamepadMask() { return 0; }
void SdlInputHandler::handleMouseMotionEvent(SDL_MouseMotionEvent*) {}
void SdlInputHandler::updatePointerRegionLock() {}
void SdlInputHandler::releasePendingMouseCapture() {}
void SdlInputHandler::handleAbsoluteFingerEvent(SDL_TouchFingerEvent*) {}
void SdlInputHandler::handleRelativeFingerEvent(SDL_TouchFingerEvent*) {}
void SdlInputHandler::handleLongPressTimerExpired() {}
void SdlInputHandler::handleDragTimerExpired() {}
void SdlInputHandler::handleTapReleaseTimerExpired() {}

extern "C" {
int LiSendMouseButtonEvent(char, int) { return 0; }

SDL_Window* SDL_GetKeyboardFocus(void) { return Fake::keyboardFocus; }
Uint32 SDL_GetWindowFlags(SDL_Window*) { return Fake::windowFlags; }
SDL_bool SDL_GetRelativeMouseMode(void) { return Fake::relativeMouse; }
int SDL_SetRelativeMouseMode(SDL_bool enabled) { Fake::relativeMouse = enabled; return 0; }

void SDL_GetVersion(SDL_version* version) { SDL_VERSION(version); }
SDL_bool SDL_SetHint(const char*, const char*) { return SDL_TRUE; }
SDL_bool SDL_SetHintWithPriority(const char*, const char*, SDL_HintPriority) { return SDL_TRUE; }
SDL_bool SDL_ResetHint(const char*) { return SDL_TRUE; }
const char* SDL_GetHint(const char*) { return nullptr; }
int SDL_InitSubSystem(Uint32) { return 0; }
void SDL_QuitSubSystem(Uint32) {}
Uint32 SDL_WasInit(Uint32) { return 0; }
const char* SDL_GetError(void) { return ""; }
void SDL_LogError(int, const char*, ...) {}
void* SDL_memset(void* dst, int c, size_t len) { return memset(dst, c, len); }
SDL_AssertState SDL_ReportAssertion(SDL_AssertData*, const char*, const char*, int) { abort(); }
Uint32 SDL_GetTicks(void) { return 0; }
int SDL_ShowCursor(int) { return 0; }
Uint32 SDL_GetGlobalMouseState(int* x, int* y) { *x = *y = 0; return 0; }
void SDL_GetWindowPosition(SDL_Window*, int* x, int* y) { *x = *y = 0; }
Uint32 SDL_GetWindowID(SDL_Window*) { return 1; }
void SDL_SetWindowKeyboardGrab(SDL_Window*, SDL_bool) {}
void SDL_GameControllerClose(SDL_GameController*) {}
SDL_TimerID SDL_AddTimer(Uint32, SDL_TimerCallback, void*) { return 0; }
SDL_bool SDL_RemoveTimer(SDL_TimerID) { return SDL_TRUE; }
void SDL_FlushEvent(Uint32) {}
int SDL_PushEvent(SDL_Event*) { return 0; }
int SDL_PeepEvents(SDL_Event*, int, SDL_eventaction, Uint32, Uint32) { return 0; }
int SDL_GetNumTouchFingers(SDL_TouchID) { return 0; }
SDL_Finger* SDL_GetTouchFinger(SDL_TouchID, int) { return nullptr; }
SDL_TouchDeviceType SDL_GetTouchDeviceType(SDL_TouchID) { return SDL_TOUCH_DEVICE_INVALID; }
}

QTEST_GUILESS_MAIN(TestMacGestureInput)
#include "tst_input.moc"
