// Wallpaper project — services/audio/AudioPolicy.h
//
// Pure audio policy: maps (power state, "other apps playing", interaction mode)
// to the target for the *game* audio session.  Only session-level volume/mute
// is ever decided here; endpoint volume is never touched.
//
// Behaviour table:
//   wallpaper visible + nobody else playing  -> user volume (no modification)
//   other application playing audio          -> duck to 0.1-0.2 (or mute), 200-400 ms
//   interaction mode                         -> user volume (you are playing)
//   boss key / lock / display off / other fullscreen / suspend -> mute
//   battery / energy saver                   -> mute by default (configurable)
//   occluded                                 -> keep by default (configurable)
#pragma once

#include <cstdint>
#include <string>

#include "power/PowerTypes.h"

namespace wp::audio {

enum class AudioTargetMode : int {
    UserVolume = 0,  // restore the user's original session volume/mute
    Duck,            // lower session volume to duckVolume
    Mute,            // session mute
};

const char* ToString(AudioTargetMode mode) noexcept;

struct AudioPolicyConfig {
    bool enabled = true;
    float duckVolume = 0.15f;           // default duck to 0.1-0.2
    bool preferMuteOverDuck = false;    // recommended for headphone users
    int fadeMs = 300;                   // 200-400 ms ramp for duck
    int fadeSteps = 10;                 // 8-12 steps
    int muteFadeMs = 80;                // short fade-out before SetMute(true)
    int userMuteFadeMs = 80;

    // Per-state mute switches.
    bool muteWhenSuspended = true;
    bool muteWhenDisplayOff = true;
    bool muteWhenLocked = true;
    bool muteWhenBossKey = true;
    bool muteWhenOtherFullscreen = true;
    bool muteWhenOnBattery = true;
    bool muteWhenEnergySaver = true;
    bool muteWhenOccluded = false;  // "保持/静音可配" -> keep by default

    // Interaction focus mode restores the game volume even if another app is
    // playing audio.
    bool restoreOnInteraction = true;
};

struct AudioPolicyInput {
    power::PowerUiState powerState = power::PowerUiState::ActiveVisible;
    bool otherAppsPlaying = false;  // debounced L2 detector result
    bool interactionMode = false;   // hotkey focus mode is active
    bool userMuted = false;         // global "mute wallpaper audio" switch
};

struct AudioDecision {
    AudioTargetMode mode = AudioTargetMode::UserVolume;
    // Only meaningful for Duck (target volume); 1.0 for UserVolume, 0.0 for Mute.
    float targetVolume = 1.0f;
    int fadeMs = 0;
    int fadeSteps = 0;
    const char* reason = "user_volume";
};

// Deterministic table.  Precedence:
//   disabled > global user mute > paused states > interaction > other audio > user volume.
AudioDecision EvaluatePolicy(const AudioPolicyConfig& config, const AudioPolicyInput& input);

// ---------------------------------------------------------------------------
// "Other application is playing audio" detector.
//
// The WASAPI session scanner feeds it one aggregated peak per poll: the maximum
// GetPeakValue() over qualifying sessions (active, not system sounds, not the
// game, not ignored exes).  Debounce: 3 consecutive samples above threshold
// (~100-250 ms poll) => playing; 800-1200 ms below threshold => not playing.
// ---------------------------------------------------------------------------
struct OtherAudioDetectorConfig {
    float peakThreshold = 0.003f;  // needs calibration on real hardware
    int attackSamples = 3;
    int64_t releaseMs = 1000;
    int pollIntervalMs = 200;  // informational; the caller owns the poll loop
};

class OtherAudioDetector {
public:
    OtherAudioDetector() = default;
    explicit OtherAudioDetector(OtherAudioDetectorConfig config);

    void SetConfig(const OtherAudioDetectorConfig& config) noexcept { config_ = config; }
    const OtherAudioDetectorConfig& config() const noexcept { return config_; }

    // Feeds one aggregated peak sample taken at `nowMs` (monotonic ms).
    void AddSample(float peak, int64_t nowMs) noexcept;

    bool playing() const noexcept { return playing_; }
    float lastPeak() const noexcept { return lastPeak_; }
    int consecutiveAbove() const noexcept { return consecutiveAbove_; }
    int64_t playingSinceMs() const noexcept { return playingSinceMs_; }
    int64_t lastSampleMs() const noexcept { return lastSampleMs_; }
    bool hasSamples() const noexcept { return hasSamples_; }

    void Reset() noexcept;

private:
    OtherAudioDetectorConfig config_{};
    bool playing_ = false;
    bool hasSamples_ = false;
    float lastPeak_ = 0.0f;
    int consecutiveAbove_ = 0;
    int64_t playingSinceMs_ = 0;
    int64_t belowSinceMs_ = 0;
    int64_t lastSampleMs_ = 0;
};

}  // namespace wp::audio
