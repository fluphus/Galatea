// Wallpaper project — services/power/PowerStateMachine.cpp
#include "power/PowerStateMachine.h"

#include <algorithm>

namespace wp::power {
namespace {
constexpr int Idx(PowerUiState state) noexcept { return static_cast<int>(state); }
}

PowerStateMachine::PowerStateMachine(PowerDebounceConfig debounce, PowerDecisionConfig decision)
    : debounce_(debounce), decision_(decision) {}

PowerEvaluation PowerStateMachine::Update(const PowerSignals& signals, int64_t nowMs) {
    if (nowMs < lastUpdateMs_) nowMs = lastUpdateMs_;
    lastUpdateMs_ = nowMs;

    // 1) Update every gate (and remember the latest trigger for diagnostics).
    for (int i = 0; i < kPowerStateCount; ++i) {
        const auto state = static_cast<PowerUiState>(i);
        if (state == PowerUiState::ActiveVisible) continue;
        const bool raw = IsRawTriggered(state, signals, decision_);
        if (raw) lastTrigger_[i] = TriggerForState(state, signals);
        gates_[i].Update(raw, nowMs, debounce_.EnterMs(state), debounce_.ExitMs(state));
    }

    // 2) Highest-priority confirmed state wins; ActiveVisible is the fallback.
    PowerUiState chosen = PowerUiState::ActiveVisible;
    for (int i = 0; i < kPowerStateCount; ++i) {
        if (static_cast<PowerUiState>(i) == PowerUiState::ActiveVisible) break;
        if (gates_[i].state()) {
            chosen = static_cast<PowerUiState>(i);
            break;
        }
    }

    PowerEvaluation evaluation;
    evaluation.nowMs = nowMs;
    evaluation.occlusionKnown = signals.occlusionKnown;
    evaluation.wallpaperVisibleFraction = signals.wallpaperVisibleFraction;

    const bool changed = chosen != state_;
    if (changed) {
        const TriggerSource trigger =
            chosen == PowerUiState::ActiveVisible ? TriggerSource::None : lastTrigger_[Idx(chosen)];
        if (transitions_.size() >= kMaxTransitionLog) {
            transitions_.erase(transitions_.begin());
        }
        transitions_.push_back(PowerTransition{state_, chosen, trigger, nowMs});
        state_ = chosen;
        stateSinceMs_ = nowMs;
    }

    evaluation.state = state_;
    evaluation.trigger = state_ == PowerUiState::ActiveVisible ? TriggerSource::None : lastTrigger_[Idx(state_)];
    if (evaluation.trigger == TriggerSource::None && state_ != PowerUiState::ActiveVisible) {
        evaluation.trigger = TriggerForState(state_, signals);
    }
    evaluation.changed = changed;
    evaluation.stateSinceMs = stateSinceMs_;
    evaluation.actions = ActionsFor(state_);
    return evaluation;
}

void PowerStateMachine::Reset(int64_t nowMs) {
    for (int i = 0; i < kPowerStateCount; ++i) {
        gates_[i].Reset(false);
        lastTrigger_[i] = TriggerSource::None;
    }
    state_ = PowerUiState::ActiveVisible;
    stateSinceMs_ = nowMs;
    lastUpdateMs_ = nowMs;
    transitions_.clear();
}

}  // namespace wp::power
