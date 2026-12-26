// Wallpaper project — services/power/PowerStateMachine.h
//
// Debounced/hysteretic power state machine.  Pure logic: it consumes raw
// PowerSignals + a monotonic millisecond clock and returns the state plus the
// pipeline action plan (capture/present fps, audio hint, release tier, EcoQoS).
//
// The machine evaluates every state's raw condition each Update(); each state
// has its own HysteresisGate (enter/exit confirmation).  The highest-priority
// confirmed state wins, ActiveVisible is the fallback.  Consequences:
//  * a 1.5 s fullscreen enter delay means an Alt+Tab flicker never pauses us;
//  * leaving fullscreen keeps the state for the exit delay (1 s) — hysteresis;
//  * lock/display-off/suspend/boss-key default to 0 ms and take effect on the
//    very next Update(), because DWM may already have stopped compositing.
//
// The machine is idempotent/re-entrant: calling Update() with unchanged signals
// and clock only re-evaluates and never re-emits a transition.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "common/Hysteresis.h"
#include "power/PowerTypes.h"

namespace wp::power {

class PowerStateMachine {
public:
    PowerStateMachine() = default;
    explicit PowerStateMachine(PowerDebounceConfig debounce,
                               PowerDecisionConfig decision = {});

    void SetDebounceConfig(const PowerDebounceConfig& config) noexcept { debounce_ = config; }
    const PowerDebounceConfig& debounceConfig() const noexcept { return debounce_; }
    void SetDecisionConfig(const PowerDecisionConfig& config) noexcept { decision_ = config; }
    const PowerDecisionConfig& decisionConfig() const noexcept { return decision_; }

    // Feeds a sample. `nowMs` is a monotonic millisecond timestamp; sampling
    // with an older timestamp is clamped to the last update (never goes back).
    PowerEvaluation Update(const PowerSignals& signals, int64_t nowMs);

    PowerUiState state() const noexcept { return state_; }
    int64_t stateSinceMs() const noexcept { return stateSinceMs_; }
    int64_t lastUpdateMs() const noexcept { return lastUpdateMs_; }
    bool IsConfirmed(PowerUiState state) const noexcept {
        return gates_[static_cast<int>(state)].state();
    }

    // Back to ACTIVE_VISIBLE and clear all debounce timers.
    void Reset(int64_t nowMs = 0);

    // Small bounded log of transitions, handy for diagnostics/tests.
    const std::vector<PowerTransition>& transitions() const noexcept { return transitions_; }
    void ClearTransitions() noexcept { transitions_.clear(); }

    static constexpr size_t kMaxTransitionLog = 128;

private:
    PowerDebounceConfig debounce_ = PowerDebounceConfig::Defaults();
    PowerDecisionConfig decision_{};
    HysteresisGate gates_[kPowerStateCount];
    TriggerSource lastTrigger_[kPowerStateCount]{};
    PowerUiState state_ = PowerUiState::ActiveVisible;
    int64_t stateSinceMs_ = 0;
    int64_t lastUpdateMs_ = 0;
    std::vector<PowerTransition> transitions_;
};

}  // namespace wp::power
