#include "touchpad_gesture.h"

#include <algorithm>
#include <cmath>

namespace wlp::interaction::detail {
namespace {

constexpr double kMotionThreshold = 0.009;
constexpr double kMinimumSpan = 0.035;
constexpr double kNotchesPerPadWidth = 20;
constexpr double kNotchScale = 1.12;

bool SameTarget(const TouchpadTarget& a, const TouchpadTarget& b) {
    return a.tile == b.tile &&
           std::abs(static_cast<double>(a.screen.x) - b.screen.x) < 16 &&
           std::abs(static_cast<double>(a.screen.y) - b.screen.y) < 16;
}

}  // namespace

void TouchpadGesture::ResetMotion() {
    target_.reset();
    kind_ = Kind::Undecided;
}

void TouchpadGesture::Reset() {
    ResetMotion();
    expected_ = 0;
    collected_ = 0;
    scan_ = 0;
    blocked_ = false;
    contacts_ = {};
}

bool TouchpadGesture::Tracking() const {
    return target_.has_value() && kind_ != Kind::Undecided;
}

std::optional<TouchpadZoom> TouchpadGesture::Feed(const TouchpadPacket& packet,
                                                  TouchpadTarget target, TouchpadOptions options) {
    if (packet.clicked || packet.total > contacts_.size() || packet.slots.empty()) {
        Reset();
        blocked_ = true;
        return std::nullopt;
    }
    // A hybrid frame starts with its total count. Further reports for that
    // scan supply the remaining slots and have a zero count.
    if (packet.total != 0) {
        if (expected_ != 0) ResetMotion();
        scan_ = packet.scan;
        expected_ = packet.total;
        collected_ = 0;
    } else if (expected_ == 0) {
        Reset();
        return std::nullopt;
    } else if (packet.scan != scan_) {
        Reset();
        return std::nullopt;
    }

    const auto added = std::min(expected_ - collected_, packet.slots.size());
    std::copy_n(packet.slots.begin(), added, contacts_.begin() + collected_);
    collected_ += added;
    if (collected_ != expected_) return std::nullopt;
    expected_ = 0;
    const auto result = Complete(target, options);
    contacts_ = {};
    collected_ = 0;
    return result;
}

std::optional<TouchpadZoom> TouchpadGesture::Complete(TouchpadTarget target, TouchpadOptions options) {
    const TouchpadContact* first = nullptr;
    const TouchpadContact* second = nullptr;
    for (std::size_t i = 0; i < collected_; ++i) {
        const auto& item = contacts_[i];
        if (!item.tip) continue;
        if (!item.confident || !std::isfinite(item.x) || !std::isfinite(item.y) || second) {
            ResetMotion();
            blocked_ = true;
            return std::nullopt;
        }
        if (!first) first = &item;
        else second = &item;
    }
    if (!first) blocked_ = false;
    if (blocked_ || !second || first->id == second->id) {
        ResetMotion();
        return std::nullopt;
    }

    const Motion motion{std::min(first->id, second->id), std::max(first->id, second->id),
                        (first->x + second->x) / 2, (first->y + second->y) / 2,
                        std::hypot(first->x - second->x, first->y - second->y)};
    if (motion.span < kMinimumSpan) {
        ResetMotion();
        return std::nullopt;
    }
    if (!target_ || !SameTarget(*target_, target) ||
        motion.first != previous_.first || motion.second != previous_.second) {
        target_ = target;
        start_ = previous_ = motion;
        kind_ = Kind::Undecided;
        return std::nullopt;
    }

    const double step_x = motion.x - previous_.x;
    const double step_y = motion.y - previous_.y;
    const double step_pinch = motion.span / previous_.span;
    previous_ = motion;
    if (std::hypot(step_x, step_y) > 0.18 || step_pinch < 0.6 || step_pinch > 1.67) {
        ResetMotion();
        return std::nullopt;
    }

    if (kind_ == Kind::Undecided) {
        const double dx = motion.x - start_.x;
        const double dy = motion.y - start_.y;
        const double translation = std::hypot(dx, dy);
        const double spreading = std::abs(motion.span - start_.span) / 2;
        if (options.pinch && spreading >= kMotionThreshold && spreading > translation * 1.2) {
            kind_ = Kind::Pinch;
        } else if (options.pan && translation >= kMotionThreshold && translation > spreading * 1.2) {
            kind_ = std::abs(dx) > std::abs(dy) ? Kind::Horizontal : Kind::Vertical;
        }
        // Establish a baseline before applying a recognized gesture.
        return std::nullopt;
    }

    double delta = 0;
    if (kind_ == Kind::Pinch && options.pinch) {
        delta = WHEEL_DELTA * std::log(step_pinch) / std::log(kNotchScale);
    } else if (options.pan && (kind_ == Kind::Horizontal || kind_ == Kind::Vertical)) {
        const double travel = kind_ == Kind::Vertical ? step_y : -step_x;
        delta = WHEEL_DELTA * kNotchesPerPadWidth * travel;
        if (options.reversed_scroll) delta = -delta;
    }
    if (delta == 0) return std::nullopt;
    return TouchpadZoom{*target_, delta};
}

}  // namespace wlp::interaction::detail
