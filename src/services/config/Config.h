// Wallpaper project — services/config/Config.h
//
// Application configuration for the services slice: power/occlusion detection
// thresholds + debounce, audio policy, layout scene and per-exe rules.
// JSON on disk, all fields optional on
// load with documented defaults.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "audio/AudioPolicy.h"
#include "common/Json.h"
#include "layout/Scene.h"
#include "power/PowerTypes.h"

namespace wp::config {

struct PowerConfig {
    int pollIntervalMs = 250;  // 200-500 ms polling + event acceleration
    power::PowerDecisionConfig decision{};
    power::PowerDebounceConfig debounce = power::PowerDebounceConfig::Defaults();
};

struct AudioConfig {
    audio::AudioPolicyConfig policy{};
    audio::OtherAudioDetectorConfig otherAudio{};
    // Exe names that must not trigger "other app playing" (screen recorders,
    // driver audio effects, ...).  PID resolution is done by
    // the caller (this slice never opens other processes).
    std::vector<std::string> ignoreExeNames;
    // Empty => %LOCALAPPDATA%\<app>\audio-session-restore.json via
    // AudioSessionController::DefaultRestoreStatePath().
    std::string restoreStatePath;
};

// WE-style per-exe rule overrides.
struct AppRule {
    std::string exe;  // e.g. "Arknights.exe" (case-insensitive match by caller)
    bool enabled = true;
    bool muteWhenOtherAudio = true;
    bool muteWhenOtherFullscreen = true;
    bool muteWhenLocked = true;
    bool pauseCaptureWhenOtherFullscreen = true;
    bool pauseCaptureWhenOccluded = true;
};

struct AppConfig {
    int version = 1;
    PowerConfig power;
    AudioConfig audio;
    layout::Scene scene;
    std::vector<AppRule> appRules;

    const AppRule* FindAppRule(std::string_view exe) const;
};

AppConfig Defaults();

// Structural validation (ranges, unique app rules, scene validity).
bool Validate(const AppConfig& config, std::string* error);

json::Value ToJson(const AppConfig& config);
bool FromJson(const json::Value& value, AppConfig& config, std::string* error);

// Missing fields keep their defaults; malformed JSON/types return false with a
// human-readable message.  On success `config` is only replaced at the end.
bool LoadFromString(std::string_view text, AppConfig& config, std::string* error);
bool LoadFromFile(const std::string& path, AppConfig& config, std::string* error);
bool SaveToFile(const std::string& path, const AppConfig& config, std::string* error);

}  // namespace wp::config
