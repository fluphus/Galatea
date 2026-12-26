// Wallpaper project — services/audio/AudioPolicy.cpp
#include "audio/AudioPolicy.h"

#include <algorithm>

namespace wp::audio {
namespace {

using power::PowerUiState;

AudioDecision MakeDecision(AudioTargetMode mode, float volume, int fadeMs, int fadeSteps,
                           const char* reason) {
    AudioDecision decision;
    decision.mode = mode;
    decision.targetVolume = volume;
    decision.fadeMs = std::max(0, fadeMs);
    decision.fadeSteps = std::max(0, fadeSteps);
    decision.reason = reason;
    return decision;
}

AudioDecision UserVolume() { return MakeDecision(AudioTargetMode::UserVolume, 1.0f, 0, 0, "user_volume"); }

AudioDecision Mute(const AudioPolicyConfig& config, const char* reason) {
    return MakeDecision(AudioTargetMode::Mute, 0.0f, config.muteFadeMs,
                        config.muteFadeMs > 0 ? 4 : 0, reason);
}

AudioDecision Duck(const AudioPolicyConfig& config) {
    const float volume = std::clamp(config.duckVolume, 0.0f, 1.0f);
    return MakeDecision(AudioTargetMode::Duck, volume, config.fadeMs, config.fadeSteps, "other_audio_duck");
}

bool MuteForState(const AudioPolicyConfig& config, PowerUiState state, const char** reason) {
    switch (state) {
        case PowerUiState::Suspended:
            *reason = "suspended";
            return config.muteWhenSuspended;
        case PowerUiState::DisplayOff:
            *reason = "display_off";
            return config.muteWhenDisplayOff;
        case PowerUiState::Locked:
            *reason = "locked";
            return config.muteWhenLocked;
        case PowerUiState::BossKey:
            *reason = "boss_key";
            return config.muteWhenBossKey;
        case PowerUiState::OtherFullscreen:
            *reason = "other_fullscreen";
            return config.muteWhenOtherFullscreen;
        case PowerUiState::Occluded:
            *reason = "occluded";
            return config.muteWhenOccluded;
        case PowerUiState::OnBattery:
            *reason = "on_battery";
            return config.muteWhenOnBattery;
        case PowerUiState::EnergySaver:
            *reason = "energy_saver";
            return config.muteWhenEnergySaver;
        case PowerUiState::PartialOccluded:
        case PowerUiState::ActiveVisible:
            return false;
    }
    return false;
}

}  // namespace

const char* ToString(AudioTargetMode mode) noexcept {
    switch (mode) {
        case AudioTargetMode::UserVolume: return "user_volume";
        case AudioTargetMode::Duck: return "duck";
        case AudioTargetMode::Mute: return "mute";
    }
    return "user_volume";
}

AudioDecision EvaluatePolicy(const AudioPolicyConfig& config, const AudioPolicyInput& input) {
    if (!config.enabled) return MakeDecision(AudioTargetMode::UserVolume, 1.0f, 0, 0, "disabled");
    if (input.userMuted) {
        return MakeDecision(AudioTargetMode::Mute, 0.0f, config.userMuteFadeMs,
                            config.userMuteFadeMs > 0 ? 4 : 0, "user_muted");
    }

    // Pause states mute immediately (short fade), independent of other audio.
    const char* stateReason = "";
    if (MuteForState(config, input.powerState, &stateReason)) {
        return Mute(config, stateReason);
    }

    // Focus/interaction mode wins over the duck rule: the user is playing.
    if (config.restoreOnInteraction && input.interactionMode &&
        (input.powerState == PowerUiState::ActiveVisible ||
         input.powerState == PowerUiState::PartialOccluded ||
         input.powerState == PowerUiState::OnBattery ||
         input.powerState == PowerUiState::EnergySaver)) {
        return MakeDecision(AudioTargetMode::UserVolume, 1.0f, 0, 0, "interaction");
    }

    if (input.otherAppsPlaying) {
        if (config.preferMuteOverDuck) {
            return MakeDecision(AudioTargetMode::Mute, 0.0f, config.fadeMs, config.fadeSteps,
                                "other_audio_mute");
        }
        return Duck(config);
    }
    return UserVolume();
}

OtherAudioDetector::OtherAudioDetector(OtherAudioDetectorConfig config) : config_(config) {}

void OtherAudioDetector::AddSample(float peak, int64_t nowMs) noexcept {
    lastSampleMs_ = nowMs;
    hasSamples_ = true;
    lastPeak_ = peak;
    if (peak > config_.peakThreshold) {
        belowSinceMs_ = 0;
        if (consecutiveAbove_ < 1000000) ++consecutiveAbove_;
        if (!playing_ && consecutiveAbove_ >= std::max(1, config_.attackSamples)) {
            playing_ = true;
            playingSinceMs_ = nowMs;
        }
        return;
    }

    consecutiveAbove_ = 0;
    if (!playing_) return;
    if (belowSinceMs_ == 0) {
        belowSinceMs_ = nowMs;
        return;
    }
    if (nowMs - belowSinceMs_ >= std::max<int64_t>(0, config_.releaseMs)) {
        playing_ = false;
        belowSinceMs_ = 0;
    }
}

void OtherAudioDetector::Reset() noexcept {
    playing_ = false;
    hasSamples_ = false;
    lastPeak_ = 0.0f;
    consecutiveAbove_ = 0;
    playingSinceMs_ = 0;
    belowSinceMs_ = 0;
    lastSampleMs_ = 0;
}

}  // namespace wp::audio
