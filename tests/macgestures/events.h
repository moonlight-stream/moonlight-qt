#pragma once

#include <ApplicationServices/ApplicationServices.h>
#include <memory>

// Synthetic events. They are only passed to the code under test, never posted.
using Event = std::unique_ptr<__CGEvent, decltype(&CFRelease)>;

enum Phase { None = 0, Began = 1, Changed = 2, Ended = 4, Cancelled = 8, MayBegin = 128 };
enum Kind { Rotation = 5, Pinch = 8, SmartZoom = 22, DockSwipe = 23 };

inline Event makeEvent(int type)
{
    Event event(CGEventCreate(nullptr), CFRelease);
    CGEventSetType(event.get(), static_cast<CGEventType>(type));
    return event;
}

inline Event gesture(int kind, int phase, double delta = 0, int type = 29)
{
    Event event = makeEvent(type);
    CGEventSetIntegerValueField(event.get(), static_cast<CGEventField>(110), kind);
    CGEventSetIntegerValueField(event.get(), static_cast<CGEventField>(132), phase);
    CGEventSetDoubleValueField(event.get(), static_cast<CGEventField>(114), delta);
    return event;
}

inline Event scroll(int phase, int momentum = 0)
{
    Event event(CGEventCreateScrollWheelEvent(nullptr, kCGScrollEventUnitPixel, 2, 13, -14), CFRelease);
    CGEventSetIntegerValueField(event.get(), kCGScrollWheelEventScrollPhase, phase);
    CGEventSetIntegerValueField(event.get(), kCGScrollWheelEventMomentumPhase, momentum);
    return event;
}
