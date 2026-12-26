// Wallpaper project — services/common/Hysteresis.h
// Generic "enter/exit confirmation" gate used by the power state machine.
// Pure logic, deterministic with an externally supplied millisecond clock.
#pragma once

#include <cstdint>

namespace wp {

// Debounces a boolean signal in both directions:
//  * raw false -> true must persist for `enterMs` before state() becomes true;
//  * raw true -> false must persist for `exitMs` before state() becomes false.
// `enterMs == 0` / `exitMs == 0` means "flip immediately".
class HysteresisGate {
public:
    HysteresisGate() = default;
    explicit HysteresisGate(bool initial) noexcept : state_(initial) {}

    // Feeds one sample taken at `nowMs` (monotonic milliseconds).
    bool Update(bool raw, int64_t nowMs, int64_t enterMs, int64_t exitMs) noexcept {
        if (raw == state_) {
            pending_ = false;
            pendingSince_ = 0;
            return state_;
        }
        // A different raw value arrived; (re)start the pending timer as needed.
        if (!pending_ || pendingRaw_ != raw) {
            pending_ = true;
            pendingRaw_ = raw;
            pendingSince_ = nowMs;
        }
        const int64_t delay = raw ? (enterMs < 0 ? 0 : enterMs) : (exitMs < 0 ? 0 : exitMs);
        if (delay == 0 || nowMs - pendingSince_ >= delay) {
            state_ = raw;
            pending_ = false;
            pendingSince_ = 0;
        }
        return state_;
    }

    bool state() const noexcept { return state_; }
    bool pending() const noexcept { return pending_; }
    bool pendingRaw() const noexcept { return pendingRaw_; }
    int64_t pendingSinceMs() const noexcept { return pendingSince_; }

    void Reset(bool value) noexcept {
        state_ = value;
        pending_ = false;
        pendingRaw_ = false;
        pendingSince_ = 0;
    }

private:
    bool state_ = false;
    bool pending_ = false;
    bool pendingRaw_ = false;
    int64_t pendingSince_ = 0;
};

}  // namespace wp
