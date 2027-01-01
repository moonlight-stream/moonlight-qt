// Builds macgesture_tap.mm with the window server, SDL and logging replaced, so
// no event tap is installed, no permission is needed and no window is opened.
#include <QtTest>

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include "SDL_compat.h"
#include <SDL_syswm.h>

#include "events.h"
#include "fakehost.h"

@interface FakeApp : NSObject
@property BOOL active;
@property(assign) id keyWindow;
@end

@implementation FakeApp
- (BOOL)isActive
{
    return self.active;
}
@end

namespace Fake {
    static SDL_Window* const window = reinterpret_cast<SDL_Window*>(0x1000);
    static const CGEventTapProxy proxy = reinterpret_cast<CGEventTapProxy>(0x3000);

    static bool trusted;
    static bool tapAvailable;
    static int tapsCreated;
    static bool tapEnabled;
    static CGEventMask mask;
    static CFMachPortRef port;
    static CGEventTapCallBack callback;
    static void* opaque;

    static FakeApp* app;
    static NSObject* cocoaWindow;
    static SDL_Window* keyboardFocus;
    static SDL_Window* mouseFocus;
    static Uint32 windowFlags;
    static QStringList log;

    static Boolean isTrusted()
    {
        return trusted;
    }

    static CFMachPortRef createTap(CGEventTapLocation, CGEventTapPlacement, CGEventTapOptions,
                                   CGEventMask eventsOfInterest, CGEventTapCallBack handler, void* userInfo)
    {
        tapsCreated++;
        mask = eventsOfInterest;
        callback = handler;
        opaque = userInfo;
        // A plain port with nothing on the other end
        port = tapAvailable ? CFMachPortCreate(nullptr, nullptr, nullptr, nullptr) : nullptr;
        return port ? (CFMachPortRef)CFRetain(port) : nullptr;
    }

    static void enableTap(CFMachPortRef tap, bool enable)
    {
        QCOMPARE(tap, port);
        tapEnabled = enable;
    }

    static SDL_Window* getKeyboardFocus()
    {
        return keyboardFocus;
    }

    static SDL_Window* getMouseFocus()
    {
        return mouseFocus;
    }

    static Uint32 getWindowFlags(SDL_Window*)
    {
        return windowFlags;
    }

    static SDL_bool getWindowWMInfo(SDL_Window*, SDL_SysWMinfo* info)
    {
        info->subsystem = SDL_SYSWM_COCOA;
        info->info.cocoa.window = (NSWindow*)cocoaWindow;
        return SDL_TRUE;
    }

    static void logMessage(int, const char* format, ...)
    {
        log.append(QString::fromUtf8(format));
    }
}

#undef SDL_GetWindowWMInfo
#define AXIsProcessTrusted Fake::isTrusted
#define CGEventTapCreate Fake::createTap
#define CGEventTapEnable Fake::enableTap
#define SDL_GetKeyboardFocus Fake::getKeyboardFocus
#define SDL_GetMouseFocus Fake::getMouseFocus
#define SDL_GetWindowFlags Fake::getWindowFlags
#define SDL_GetWindowWMInfo Fake::getWindowWMInfo
#define SDL_LogInfo Fake::logMessage
#define SDL_LogWarn Fake::logMessage
#include "macgesture_tap.mm"

class TestMacGestureTap : public QObject
{
    Q_OBJECT

private:
    MacGestureTap* m_Tap = nullptr;
    MacGestureSend m_Stream;

    // What the window server would do with the event: true if it's still there for the local Mac
    bool staysLocal(const Event& event)
    {
        CGEventRef out = Fake::callback(Fake::proxy, CGEventGetType(event.get()), event.get(), Fake::opaque);
        if (out != nullptr && out != event.get()) {
            QTest::qFail("event was replaced", __FILE__, __LINE__);
        }
        return out != nullptr;
    }

private slots:
    void init()
    {
        FakeHost::reset();
        m_Stream = {};

        Fake::app = [FakeApp new];
        Fake::cocoaWindow = [NSObject new];
        Fake::app.active = YES;
        Fake::app.keyWindow = Fake::cocoaWindow;
        NSApp = (id)Fake::app;

        Fake::trusted = true;
        Fake::tapAvailable = true;
        Fake::tapsCreated = 0;
        Fake::tapEnabled = false;
        Fake::mask = 0;
        Fake::port = nullptr;
        Fake::keyboardFocus = Fake::window;
        Fake::mouseFocus = Fake::window;
        Fake::windowFlags = SDL_WINDOW_INPUT_FOCUS;
        Fake::log.clear();
    }

    void cleanup()
    {
        releaseMacGestures(m_Tap);
        if (Fake::port) {
            CFRelease(Fake::port);
        }
        NSApp = nil;
        [Fake::app release];
        [Fake::cocoaWindow release];
    }

    void needsAccessibilityPermission()
    {
        Fake::trusted = false;
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(m_Tap == nullptr);
        QCOMPARE(Fake::tapsCreated, 0);
        QCOMPARE(Fake::log.size(), 1);
        QVERIFY(Fake::log[0].contains("Accessibility"));
    }

    void survivesTapCreationFailure()
    {
        Fake::tapAvailable = false;
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(m_Tap == nullptr);
        QCOMPARE(Fake::tapsCreated, 1);
        QVERIFY(FakeHost::sent.isEmpty());
    }

    void subscribesToGesturesOnly()
    {
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(m_Tap != nullptr);
        QVERIFY(Fake::tapEnabled);
        QCOMPARE(Fake::mask, CGEventMask(1) << 22 | CGEventMask(1) << 29 | CGEventMask(1) << 30 | CGEventMask(1) << 31);
    }

    void takesOnlyEventsThatWereSent()
    {
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        QVERIFY(!staysLocal(gesture(Pinch, Changed, 0.125)));
        QCOMPARE(FakeHost::sent.size(), 2);

        FakeHost::failSends = 1;
        QVERIFY(staysLocal(gesture(Pinch, Changed, 0.125)));
        QCOMPARE(FakeHost::cancels(), 1);
        QVERIFY(staysLocal(gesture(29, Began)));
    }

    void leavesEverythingLocalForUnsupportedHost()
    {
        m_Tap = captureMacGestures(Fake::window);
        FakeHost::supported = false;
        QVERIFY(staysLocal(gesture(Pinch, Began)));
        QVERIFY(FakeHost::sent.isEmpty());
    }

    void cancelsWhenStreamLosesInput_data()
    {
        QTest::addColumn<int>("reason");
        QTest::newRow("another app is active") << 0;
        QTest::newRow("another window is key") << 1;
        QTest::newRow("another SDL window has focus") << 2;
        QTest::newRow("SDL window lost input focus") << 3;
        QTest::newRow("pointer is outside the window") << 4;
    }

    void cancelsWhenStreamLosesInput()
    {
        QFETCH(int, reason);

        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        switch (reason) {
        case 0: Fake::app.active = NO; break;
        case 1: Fake::app.keyWindow = nil; break;
        case 2: Fake::keyboardFocus = nullptr; break;
        case 3: Fake::windowFlags = 0; break;
        case 4: Fake::mouseFocus = nullptr; break;
        }
        QVERIFY(staysLocal(gesture(Pinch, Changed)));
        QVERIFY(staysLocal(gesture(Pinch, Changed)));
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    void fullScreenDoesNotNeedPointerFocus()
    {
        Fake::windowFlags |= SDL_WINDOW_FULLSCREEN;
        Fake::mouseFocus = nullptr;
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
    }

    void cancelsWhenSystemDisablesTap_data()
    {
        QTest::addColumn<uint>("type");
        QTest::addColumn<bool>("focused");
        QTest::addColumn<bool>("enabledAgain");
        QTest::newRow("timeout") << uint(kCGEventTapDisabledByTimeout) << true << true;
        QTest::newRow("timeout without focus") << uint(kCGEventTapDisabledByTimeout) << false << false;
        QTest::newRow("user input") << uint(kCGEventTapDisabledByUserInput) << true << false;
    }

    void cancelsWhenSystemDisablesTap()
    {
        QFETCH(uint, type);
        QFETCH(bool, focused);
        QFETCH(bool, enabledAgain);

        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        Fake::tapEnabled = false;
        Fake::app.active = focused;
        CGEventRef none = nullptr; // These notifications carry no event
        QVERIFY(Fake::callback(Fake::proxy, static_cast<CGEventType>(type), none, Fake::opaque) == nullptr);
        QCOMPARE(FakeHost::cancels(), 1);
        QCOMPARE(Fake::tapEnabled, enabledAgain);
    }

    void releaseCancelsAndRemovesTap()
    {
        m_Tap = captureMacGestures(Fake::window);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        CFRunLoopSourceRef source = m_Tap->source;
        CFRetain(source);
        QVERIFY(CFRunLoopContainsSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes));

        releaseMacGestures(m_Tap);
        QVERIFY(m_Tap == nullptr);
        QVERIFY(!Fake::tapEnabled);
        QVERIFY(!CFMachPortIsValid(Fake::port));
        QVERIFY(!CFRunLoopContainsSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes));
        CFRelease(source);
        QCOMPARE(FakeHost::sent.size(), 2);
        QCOMPARE(FakeHost::cancels(), 1);

        // Every way out of the stream calls this, so it has to be harmless twice
        releaseMacGestures(m_Tap);
        QCOMPARE(FakeHost::sent.size(), 2);
    }

    // Every re-arm creates a new Mach port but belongs to the same stream.
    void rearmKeepsInterruptedGesturesLocal()
    {
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        QVERIFY(!staysLocal(scroll(Began)));
        releaseMacGestures(m_Tap);
        CFRelease(Fake::port);
        Fake::port = nullptr;
        QCOMPARE(FakeHost::cancels(), 1);

        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        QVERIFY(staysLocal(gesture(Pinch, Changed)));
        QVERIFY(staysLocal(gesture(Pinch, Ended)));
        QVERIFY(staysLocal(scroll(Ended)));
        for (int momentum : {1, 2, 3}) {
            QVERIFY(staysLocal(scroll(None, momentum)));
        }
        QCOMPARE(FakeHost::sent.size(), 3);
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        QVERIFY(!staysLocal(scroll(Began)));
        QCOMPARE(FakeHost::sent.size(), 5);
    }

    // Attaching a tap is not the beginning of a gesture. Quartz may still be
    // delivering the end of a gesture which started in another application.
    void captureDuringLocalGesture_data()
    {
        QTest::addColumn<int>("type");
        QTest::addColumn<int>("kind");
        QTest::newRow("pinch") << 29 << int(Pinch);
        QTest::newRow("rotation") << 29 << int(Rotation);
        QTest::newRow("navigation") << 29 << 16;
        QTest::newRow("companion") << 29 << int(DockSwipe);
        QTest::newRow("dock swipe") << 30 << int(DockSwipe);
        QTest::newRow("fluid") << 31 << 27;
    }

    void captureDuringLocalGesture()
    {
        QFETCH(int, type);
        QFETCH(int, kind);
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        for (int phase : {Changed, Ended, Cancelled}) {
            QVERIFY(staysLocal(gesture(kind, phase, 0.25, type)));
        }
        QVERIFY(FakeHost::sent.isEmpty());
        for (int phase : {MayBegin, Began, Changed, Ended}) {
            QVERIFY(!staysLocal(gesture(kind, phase, 0.25, type)));
        }
        QVERIFY(staysLocal(gesture(kind, Changed, 0.25, type)));
        QCOMPARE(FakeHost::sent.size(), 4);
    }

    void localScrollMomentumOnRearm()
    {
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        for (int phase : {Began, Changed, Ended}) {
            QVERIFY(!staysLocal(scroll(phase)));
        }
        for (int momentum : {1, 2, 3}) {
            QVERIFY(!staysLocal(scroll(None, momentum)));
        }
        releaseMacGestures(m_Tap);
        CFRelease(Fake::port);
        Fake::port = nullptr;
        const auto before = FakeHost::sent.size();
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        for (int momentum : {2, 2, 3, 1, 2, 3}) {
            QVERIFY(staysLocal(scroll(None, momentum)));
        }
        QVERIFY(staysLocal(scroll(Changed)));
        QVERIFY(staysLocal(scroll(Ended)));
        QCOMPARE(FakeHost::sent.size(), before);
        QVERIFY(!staysLocal(scroll(MayBegin)));
        QVERIFY(!staysLocal(scroll(Changed)));
        QVERIFY(!staysLocal(scroll(Ended)));
        QVERIFY(staysLocal(scroll(Changed)));
        QVERIFY(!staysLocal(scroll(None, 1)));
        QVERIFY(!staysLocal(scroll(None, 3)));
        QCOMPARE(FakeHost::sent.size(), before + 5);
    }

    void captureIsPerGesture()
    {
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        QVERIFY(!staysLocal(gesture(SmartZoom, None)));
        QVERIFY(!staysLocal(gesture(SmartZoom, None)));
        QVERIFY(staysLocal(gesture(SmartZoom, Changed)));
        QVERIFY(!staysLocal(gesture(DockSwipe, Began, 0, 30)));
        QVERIFY(staysLocal(gesture(Pinch, Changed, 0.1, 30)));
        QVERIFY(staysLocal(gesture(Rotation, Changed)));
        QVERIFY(staysLocal(scroll(None, 2)));
        QVERIFY(!staysLocal(gesture(DockSwipe, Ended, 0, 30)));
        QCOMPARE(FakeHost::sent.size(), 4);
    }

    void failedBeginAndInterruptedTapDoNotClaimTails()
    {
        m_Tap = captureMacGestures(Fake::window, &m_Stream);
        QVERIFY(m_Tap);
        FakeHost::failSends = 1;
        QVERIFY(staysLocal(gesture(Pinch, Began)));
        QVERIFY(staysLocal(gesture(Pinch, Changed)));
        QVERIFY(!staysLocal(gesture(Pinch, Began)));
        const auto notification = makeEvent(kCGEventScrollWheel);
        Fake::callback(Fake::proxy, kCGEventTapDisabledByTimeout, notification.get(), Fake::opaque);
        QVERIFY(staysLocal(gesture(Pinch, Changed)));
        QVERIFY(staysLocal(gesture(Rotation, Ended)));
        QVERIFY(!staysLocal(gesture(Rotation, Began)));
        QCOMPARE(FakeHost::sent.size(), 3);
        QCOMPARE(FakeHost::cancels(), 1);
    }

    void releaseWithoutGestureSendsNothing()
    {
        m_Tap = captureMacGestures(Fake::window);
        releaseMacGestures(m_Tap);
        QVERIFY(FakeHost::sent.isEmpty());
    }

    // Gestures say what the user is doing, so they don't belong in the log
    void neverLogsGestures()
    {
        m_Tap = captureMacGestures(Fake::window);
        Fake::log.clear();
        staysLocal(gesture(Pinch, Began));
        FakeHost::failSends = 1;
        staysLocal(gesture(Pinch, Changed));
        Fake::app.active = NO;
        staysLocal(gesture(Pinch, Ended));
        releaseMacGestures(m_Tap);
        QCOMPARE(Fake::log, QStringList());
    }
};

QTEST_APPLESS_MAIN(TestMacGestureTap)
#include "tst_tap.moc"
