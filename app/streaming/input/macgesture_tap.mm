#include "macgesture_tap.h"

#ifdef HAVE_MAC_GESTURES

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>
#include "SDL_compat.h"
#include <SDL_syswm.h>
#include "macgesture_send.h"

// The streaming SDL loop pumps the main Cocoa run loop. Tear down on the same
// thread before destroying the SDL window. Never subscribe to keys or clicks.
class MacGestureTap {
    MacGestureSend m_StandaloneSender;

public:
    explicit MacGestureTap(MacGestureSend* stream = nullptr)
        : sender(stream ? *stream : m_StandaloneSender) {}

    SDL_Window* window = nullptr;
    MacGestureSend& sender;
    CFMachPortRef port = nullptr;
    CFRunLoopSourceRef source = nullptr;

    bool inStream() const
    {
        if (![NSApp isActive] || SDL_GetKeyboardFocus() != window ||
                !(SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS)) {
            return false;
        }
        SDL_SysWMinfo info = {};
        SDL_VERSION(&info.version);
        if (!SDL_GetWindowWMInfo(window, &info) || info.subsystem != SDL_SYSWM_COCOA ||
                [NSApp keyWindow] != info.info.cocoa.window) {
            return false;
        }
        return (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) || SDL_GetMouseFocus() == window;
    }

    static CGEventRef handle(CGEventTapProxy, CGEventType type, CGEventRef event, void* opaque)
    {
        auto* tap = static_cast<MacGestureTap*>(opaque);
        if (type == kCGEventTapDisabledByTimeout || type == kCGEventTapDisabledByUserInput) {
            tap->sender.cancel();
            if (type == kCGEventTapDisabledByTimeout && tap->inStream()) {
                CGEventTapEnable(tap->port, true);
            }
            return event;
        }
        if (!event || !tap->inStream()) {
            tap->sender.cancel();
            return event;
        }
        if (!tap->sender.canCapture(event)) {
            return event;
        }
        return tap->sender.forward(event, true) ? nullptr : event;
    }
};

MacGestureTap* captureMacGestures(SDL_Window* window, MacGestureSend* stream)
{
    if (![NSThread isMainThread] || !AXIsProcessTrusted()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Trackpad gestures stay local: Accessibility permission is required");
        return nullptr;
    }
    auto* tap = new MacGestureTap(stream);
    tap->window = window;
    constexpr CGEventMask mask = CGEventMaskBit(kCGEventScrollWheel) | CGEventMaskBit(mac_gesture::app) |
                                 CGEventMaskBit(mac_gesture::dock) | CGEventMaskBit(mac_gesture::fluid);
    tap->port = CGEventTapCreate(kCGSessionEventTap, kCGHeadInsertEventTap, kCGEventTapOptionDefault,
                                 mask, MacGestureTap::handle, tap);
    if (tap->port) {
        tap->source = CFMachPortCreateRunLoopSource(nullptr, tap->port, 0);
    }
    if (!tap->source) {
        SDL_LogWarn(SDL_LOG_CATEGORY_INPUT, "Trackpad gestures stay local: unable to create event tap");
        releaseMacGestures(tap);
        return nullptr;
    }
    CFRunLoopAddSource(CFRunLoopGetMain(), tap->source, kCFRunLoopCommonModes);
    CGEventTapEnable(tap->port, true);
    return tap;
}

void releaseMacGestures(MacGestureTap*& tap)
{
    if (!tap) return;
    if (tap->port) {
        CGEventTapEnable(tap->port, false);
        CFMachPortInvalidate(tap->port);
        CFRelease(tap->port);
    }
    if (tap->source) {
        CFRunLoopRemoveSource(CFRunLoopGetMain(), tap->source, kCFRunLoopCommonModes);
        CFRelease(tap->source);
    }
    tap->sender.cancel();
    delete tap;
    tap = nullptr;
}

#endif
