/**
 * @file macgesture_filter.h
 * @brief Quartz gesture events exchanged between two Macs. No key or button events.
 */
#ifndef MGT1_MAC_GESTURE_FILTER_H
#define MGT1_MAC_GESTURE_FILTER_H
#include <CoreGraphics/CoreGraphics.h>
#include <cmath>
#include <iterator>
#include <cstdint>

namespace mac_gesture {
  constexpr std::uint32_t magic = 0x3154474D;  ///< "MGT1", never reused as a touch or gamepad packet.
  constexpr std::int64_t replay_tag = 0x4D475431;  ///< Prevent recapture on loopback streams.
  constexpr CGEventField subtype_field = static_cast<CGEventField>(110);  ///< WindowServer HID kind (undocumented).
  constexpr CGEventField phase_field = static_cast<CGEventField>(132);  ///< WindowServer gesture phase (undocumented).
  constexpr int app = 29, dock = 30, fluid = 31;  ///< Native Quartz event families, not public SDK enums.

  /** @brief Return a stream slot, or -1 for a non-gesture. Exclude raw single contacts, force and key events. */
  inline int slot(CGEventRef event) {
    const auto type = static_cast<int>(CGEventGetType(event));
    if (type == kCGEventScrollWheel) {
      const bool precise = CGEventGetIntegerValueField(event, kCGScrollWheelEventIsContinuous) != 0;
      const auto phase = CGEventGetIntegerValueField(event, kCGScrollWheelEventScrollPhase);
      const auto momentum = CGEventGetIntegerValueField(event, kCGScrollWheelEventMomentumPhase);
      return precise && (phase || momentum) ? 0 : -1;
    }
    const auto subtype = CGEventGetIntegerValueField(event, subtype_field);
    if (type == app) {
      switch (subtype) {
        case 5: return 1;   // Rotation
        case 8: return 2;   // Pinch
        case 22: return 3;  // Smart magnify
        case 23: return 4;  // Companion to a Dock swipe
        case 16: return 5;  // Navigation swipe
        case 27: return 6;  // Fluid gesture
        default: return -1;
      }
    }
    if (type == dock && (subtype == 23 || subtype == 8 || subtype == 22)) {
      return 7;
    }
    return type == fluid && subtype == 27 ? 8 : -1;
  }

  // Fixed-size numeric representation, little endian like every Mac. Do not
  // deserialize an opaque Quartz archive supplied by a remote device. The field
  // lists also preserve fractional deltas lost by CGEventCreateData on macOS 27.
  constexpr int integer_ids[] = {110, 115, 117, 121, 122, 123, 132, 133, 134, 135, 136, 138};
  constexpr int real_ids[] = {113, 114, 116, 118, 119, 120, 124, 125, 126, 129, 130, 131, 139, 140, 142};
  constexpr CGEventField scroll_ids[] = {
    kCGScrollWheelEventDeltaAxis1, kCGScrollWheelEventDeltaAxis2,
    kCGScrollWheelEventFixedPtDeltaAxis1, kCGScrollWheelEventFixedPtDeltaAxis2,
    kCGScrollWheelEventPointDeltaAxis1, kCGScrollWheelEventPointDeltaAxis2,
    kCGScrollWheelEventScrollPhase, kCGScrollWheelEventMomentumPhase,
    kCGScrollWheelEventIsContinuous
  };
  struct record {
    std::uint32_t kind;
    std::uint32_t reserved;
    std::int64_t integers[12];
    double reals[15];
    double scroll[9];
  };
  static_assert(sizeof(record) == 296, "MGT1 record layout mismatch");

  inline record extract(CGEventRef event) {
    record out {};
    out.kind = CGEventGetType(event);
    if (out.kind == kCGEventScrollWheel) {
      for (unsigned n = 0; n < std::size(scroll_ids); ++n) {
        out.scroll[n] = n == 2 || n == 3 ? CGEventGetDoubleValueField(event, scroll_ids[n]) :
                        static_cast<double>(CGEventGetIntegerValueField(event, scroll_ids[n]));
      }
    } else {
      for (unsigned n = 0; n < std::size(integer_ids); ++n) {
        out.integers[n] = CGEventGetIntegerValueField(event, static_cast<CGEventField>(integer_ids[n]));
      }
      for (unsigned n = 0; n < std::size(real_ids); ++n) {
        out.reals[n] = CGEventGetDoubleValueField(event, static_cast<CGEventField>(real_ids[n]));
      }
    }
    return out;
  }

  inline bool supported(const record &r) {
    if (r.reserved != 0 || (r.kind != kCGEventScrollWheel && r.kind != app && r.kind != dock && r.kind != fluid)) {
      return false;
    }
    for (double x : r.reals) {
      if (!std::isfinite(x) || std::abs(x) > 1e9) return false;
    }
    for (double x : r.scroll) {
      if (!std::isfinite(x) || std::abs(x) > 1e6) return false;
    }
    if (r.kind == kCGEventScrollWheel) {
      const auto p = r.scroll[6];
      return r.scroll[8] == 1 && (p == 0 || p == 1 || p == 2 || p == 4 || p == 8 || p == 128) &&
             r.scroll[7] >= 0 && r.scroll[7] <= 3 && std::trunc(r.scroll[7]) == r.scroll[7] && (p || r.scroll[7]);
    }
    const auto phase = r.integers[6];
    return phase == 0 || phase == 1 || phase == 2 || phase == 4 || phase == 8 || phase == 128;
  }

}  // namespace mac_gesture
#endif
