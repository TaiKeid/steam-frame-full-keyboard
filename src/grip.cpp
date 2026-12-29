#include "framekeyboard/grip.hpp"
#include <algorithm>
#include <cmath>
#include <numbers>
#include <utility>

namespace framekeyboard {
double component_rotation_degrees(const Transform& released, const Transform& current) {
    // trace(R_rest^T R_current) = 1 + 2*cos(angle). Clamp float rounding at rest.
    double trace = 0;
    for (std::size_t r = 0; r < 3; ++r) {
        for (std::size_t c = 0; c < 3; ++c) {
            trace += released[r][c] * current[r][c];
        }
    }
    return std::acos(std::clamp((trace - 1) / 2, -1.0, 1.0)) * 180 / std::numbers::pi;
}
namespace {
// Component travel stays close to neutral, where this quaternion extraction is
// well-conditioned. Reject large/invalid rotations rather than causing motion.
std::optional<std::array<double, 4>> relative_rotation(const Transform& neutral,
                                                       const Transform& current) {
    double rotation[3][3]{};
    for (std::size_t r = 0; r < 3; ++r) {
        for (std::size_t c = 0; c < 3; ++c) {
            for (std::size_t k = 0; k < 3; ++k) {
                rotation[r][c] += neutral[k][r] * current[k][c];
            }
        }
    }
    const double w = std::sqrt(std::max(0.0, 1 + rotation[0][0] + rotation[1][1] + rotation[2][2])) / 2;
    if (!std::isfinite(w) || w < .8) {
        return {};
    }
    std::array<double, 4> q{w, (rotation[2][1] - rotation[1][2]) / (4 * w),
                            (rotation[0][2] - rotation[2][0]) / (4 * w),
                            (rotation[1][0] - rotation[0][1]) / (4 * w)};
    for (double value : q) {
        if (!std::isfinite(value)) {
            return {};
        }
    }
    return q;
}
} // namespace
bool ComponentAxis::calibrate(const Transform& neutral, const Transform& positive) {
    full_angle_ = 0;
    const auto q = relative_rotation(neutral, positive);
    if (!q) {
        return false;
    }
    const double length = std::hypot((*q)[1], (*q)[2], (*q)[3]);
    const double angle = 2 * std::atan2(length, (*q)[0]);
    if (angle < .01 || angle > 1) {
        return false;
    }
    for (std::size_t i = 0; i < 3; ++i) {
        axis_[i] = (*q)[i + 1] / length;
    }
    neutral_ = neutral;
    full_angle_ = angle;
    return true;
}
double ComponentAxis::read(const Transform& current) const {
    if (full_angle_ <= 0) {
        return 0;
    }
    const auto q = relative_rotation(neutral_, current);
    if (!q) {
        return 0;
    }
    double projection = 0;
    for (std::size_t i = 0; i < 3; ++i) {
        projection += (*q)[i + 1] * axis_[i];
    }
    // Extract twist about the up/down axis. Sideways stick tilt is the other
    // rotation axis and cancels from this ratio, including diagonal movement.
    return std::clamp(2 * std::atan2(projection, (*q)[0]) / full_angle_, -1.0, 1.0);
}
void StickScrollDirection::learn(double x, double y, double step) {
    const std::size_t axis = std::abs(x) >= std::abs(y) ? 0 : 1;
    const double tilt = axis == 0 ? x : y;
    if (step == 0 || std::abs(tilt) < .3) {
        return; // Too little tilt to be the stick that stepped.
    }
    forward_[axis] = (step > 0) == (tilt > 0) ? 1 : -1;
}
int StickScrollDirection::predict(double x, double y, int leaning) const {
    // Below SteamVR's own step threshold, so the switch comes before a step;
    // a stick already leaning must come back further before it counts as
    // centered, so one resting near the threshold does not flip every frame.
    const double lean = leaning ? .05 : .1;
    const std::size_t axis = std::abs(x) >= std::abs(y) ? 0 : 1;
    const double tilt = axis == 0 ? x : y;
    if (std::abs(tilt) < lean) {
        return 0;
    }
    return tilt > 0 ? forward_[axis] : -forward_[axis];
}
bool StickStepRate::step(double now, double tilt) {
    const auto last = std::exchange(last_, now);
    // Repeats of one held, nearly full push; the first step of a push comes
    // at once, so it says nothing about the rate.
    if (std::abs(tilt) < .8 || !last || now - *last > .6 || now - *last < .01) {
        return false;
    }
    const double sample = 1 / (now - *last);
    rate_ = rate_ ? .8 * *rate_ + .2 * sample : sample;
    return ++samples_ == 8;
}
double StickStepRate::steps_per_second(double tilt) const {
    constexpr double dead_zone = .1;
    const double magnitude = std::abs(tilt);
    if (magnitude < dead_zone) {
        return 0;
    }
    return std::copysign(rate() * (magnitude - dead_zone) / (1 - dead_zone), tilt);
}
bool wants_scroll_steps(ScrollRoom room, int direction) {
    return direction > 0 ? room.forward : direction < 0 ? room.back : room.back || room.forward;
}
GripTransition GripLatch::update(std::optional<double> angle_degrees) {
    if (!angle_degrees || !std::isfinite(*angle_degrees)) {
        reset();
        return {};
    }
    if (!armed_) {
        armed_ = *angle_degrees < .5;
        return {};
    }
    const bool held = *angle_degrees >= (held_ ? .5 : 1.0);
    const GripTransition state{held, held && !held_};
    held_ = held;
    return state;
}
void GripLatch::reset() {
    held_ = false;
    armed_ = false;
}
void TriggerReleaseGuard::begin(double now, bool require_observed_hold) {
    *this = {};
    started_ = now;
    require_observed_hold_ = require_observed_hold;
}
bool TriggerReleaseGuard::update(std::optional<double> angle_degrees, double now) {
    if (!angle_degrees || !std::isfinite(*angle_degrees) || !std::isfinite(now) || now < started_) {
        released_since_.reset();
        sampled_at_.reset();
        return false;
    }
    // A delayed frame is not evidence of continuously released input.
    if (sampled_at_ && (now < *sampled_at_ || now - *sampled_at_ > .1)) {
        released_since_.reset();
    }
    sampled_at_ = now;
    if (*angle_degrees >= 1) {
        seen_held_ = true;
    }
    if (*angle_degrees >= .5) {
        released_since_.reset();
        return false;
    }
    // A streamed PC controller can have a usable laser but a neutral model.
    // Only trust that model after a real pull and sustained release. Native
    // mouse-up still ends the drag immediately, independent of this fallback.
    if (require_observed_hold_) {
        if (!seen_held_) {
            return false;
        }
        if (!released_since_) {
            released_since_ = now;
        }
        return now - *released_since_ >= .08;
    }
    // Preserve immediate normal-release recovery after seeing a hold,
    // including a genuine click shorter than the initial grace period.
    if (seen_held_) {
        return true;
    }
    if (now - started_ < .15) {
        released_since_.reset();
        return false;
    }
    if (!released_since_) {
        released_since_ = now;
    }
    return now - *released_since_ >= .05;
}
} // namespace framekeyboard
