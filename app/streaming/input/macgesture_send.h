#pragma once
#include <Limelight.h>
#include "macgesture_filter.h"

static_assert(sizeof(mac_gesture::record) <= LI_MAC_GESTURE_MAX_SIZE, "Gesture record doesn't fit in a packet");

// Called on the event tap thread only. A failed enqueue must never eat local input.
class MacGestureSend {
public:
    // The tap sees a mixture of local and remote input. It can attach in the
    // middle of a local gesture. Only claim continuations of a sequence whose
    // beginning this stream actually enqueued, never an arbitrary local tail.
    bool canCapture(CGEventRef event) const
    {
        const int slot = mac_gesture::slot(event);
        if (slot < 0) {
            return false;
        }
        const bool scroll = CGEventGetType(event) == kCGEventScrollWheel;
        const auto phase = CGEventGetIntegerValueField(event, scroll ? kCGScrollWheelEventScrollPhase :
                                                                      mac_gesture::phase_field);
        if (begins(scroll, phase)) {
            return true;
        }
        if (!(m_InFlight & (1u << slot))) {
            return false;
        }
        if (scroll && m_ScrollLifted) {
            return CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase) != 0;
        }
        // Several kinds of Dock gestures share one cancellation slot.
        return CGEventGetType(event) != mac_gesture::dock ||
               CGEventGetIntegerValueField(event, mac_gesture::subtype_field) == m_DockSubtype;
    }

    // Returns true if the event went to the host and must not be handled locally too
    bool forward(CGEventRef event, bool active)
    {
        if (!active || !LiSupportsMacGestureEvents()) {
            cancel();
            return false;
        }
        const int slot = mac_gesture::slot(event);
        if (slot < 0 ||
            CGEventGetIntegerValueField(event, kCGEventSourceUserData) == mac_gesture::replay_tag) {
            return false;
        }

        const auto fields = mac_gesture::extract(event);
        const unsigned mask = 1u << slot;
        const bool scroll = fields.kind == kCGEventScrollWheel;
        const auto phase = scroll ? CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase) : fields.integers[6];
        if (begins(scroll, phase)) {
            m_Local &= ~mask;
        }
        if (m_Local & mask) {
            if (ends(fields)) {
                m_Local &= ~mask;
            }
            return false;
        }

        // The host has to see the last gesture end before anything new
        if (m_CancelFailed) {
            cancel();
        }
        if (!m_CancelFailed && mac_gesture::supported(fields) &&
            LiSendMacGestureEvent(reinterpret_cast<const uint8_t*>(&fields), sizeof(fields)) == 0) {
            if (scroll) {
                m_ScrollLifted = phase == kCGScrollPhaseEnded || fields.scroll[7] != 0;
            } else if (fields.kind == mac_gesture::dock) {
                m_DockSubtype = fields.integers[0];
            }
            m_Dirty = true;
            m_InFlight = ends(fields) ? m_InFlight & ~mask : m_InFlight | mask;
            return true;
        }

        m_InFlight |= mask;
        cancel();
        return false;
    }

    // Ends all gestures on the host. Whatever is left of them stays local, because
    // the host would take an update after the cancel for a gesture with no beginning.
    void cancel()
    {
        m_Local |= m_InFlight;
        m_InFlight = 0;
        if (m_Dirty) {
            m_CancelFailed = LiSendMacGestureEvent(nullptr, 0) != 0;
            m_Dirty = m_CancelFailed;
        }
    }

private:
    static bool begins(bool scroll, std::int64_t phase)
    {
        // A phase-less gesture (e.g. smart zoom) is a single event. Momentum
        // also has scroll phase zero, but belongs to a preceding scroll.
        if (scroll) {
            return phase == kCGScrollPhaseBegan || phase == kCGScrollPhaseMayBegin;
        }
        return phase == kCGGesturePhaseBegan || phase == kCGGesturePhaseMayBegin || phase == kCGGesturePhaseNone;
    }

    static bool ends(const mac_gesture::record& r)
    {
        if (r.kind == kCGEventScrollWheel) {
            // Momentum can follow after the fingers were lifted
            return r.scroll[7] == 3 || r.scroll[6] == 8;
        }
        return r.integers[6] == kCGGesturePhaseNone || r.integers[6] == kCGGesturePhaseEnded ||
               r.integers[6] == kCGGesturePhaseCancelled;
    }

    std::int64_t m_DockSubtype = 0;
    bool m_ScrollLifted = false;
    bool m_Dirty = false;        // Something was sent since the last cancel
    bool m_CancelFailed = false; // The host still has to be told to cancel
    unsigned m_InFlight = 0;     // Slots with an unfinished gesture on the host
    unsigned m_Local = 0;        // Slots where the rest of the gesture stays local
};
