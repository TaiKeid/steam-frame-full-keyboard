#pragma once
#include "framekeyboard/placement.hpp"
#include <cmath>

namespace framekeyboard::pc {
// A streamed controller can expose a working render model with a permanently
// neutral thumbstick. SteamVR still routes its scroll binding to the panel.
class DragScroll {
  public:
    bool wanted(const MoveCapture& capture) const {
        return !model_live_ &&
               (capture.source() == MoveSource::Laser || capture.source() == MoveSource::Grip);
    }
    void scroll(const MoveCapture& capture, unsigned device, unsigned cursor, double x, double y,
                bool discrete, double now) {
        if (!wanted(capture) || device != capture.device() ||
            (!capture.by_grip() && !capture.owns_pointer(device, cursor)) || !std::isfinite(x) ||
            !std::isfinite(y) || std::abs(y) <= std::abs(x)) {
            return;
        }
        // A tick drives normal, time-limited depth motion for about one
        // repeat interval. Never accumulate distance from queued events.
        direction_ = std::copysign(1., y);
        until_ = now + (discrete ? .115 : .035);
    }
    double tilt(double model, double now) {
        // Once real tilt arrives, trust that hand's analog input (including
        // its return to rest) for the rest of this drag. Never add both.
        model_live_ |= std::abs(model) > .2;
        return !model_live_ && now < until_ ? direction_ : model;
    }

  private:
    bool model_live_{};
    double direction_{}, until_{};
};
} // namespace framekeyboard::pc
