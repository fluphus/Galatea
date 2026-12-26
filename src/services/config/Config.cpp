// Wallpaper project — services/config/Config.cpp
#include "config/Config.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "common/Utf8Path.h"

namespace wp::config {
namespace {

using power::PowerUiState;

struct StateNameEntry {
    const char* key;
    PowerUiState state;
};

constexpr StateNameEntry kStateNames[] = {
    {"suspended", PowerUiState::Suspended},
    {"displayOff", PowerUiState::DisplayOff},
    {"locked", PowerUiState::Locked},
    {"bossKey", PowerUiState::BossKey},
    {"otherFullscreen", PowerUiState::OtherFullscreen},
    {"energySaver", PowerUiState::EnergySaver},
    {"onBattery", PowerUiState::OnBattery},
    {"occluded", PowerUiState::Occluded},
    {"partialOccluded", PowerUiState::PartialOccluded},
    {"activeVisible", PowerUiState::ActiveVisible},
};

int64_t ClampInt64(int64_t value, int64_t lo, int64_t hi) { return std::clamp(value, lo, hi); }

double ClampDouble(double value, double lo, double hi) {
    if (!std::isfinite(value)) return lo;
    return std::clamp(value, lo, hi);
}

json::Value PolicyToJson(const audio::AudioPolicyConfig& policy) {
    json::Value value = json::Value::MakeObject();
    value["enabled"] = json::Value(policy.enabled);
    value["duckVolume"] = json::Value(policy.duckVolume);
    value["preferMuteOverDuck"] = json::Value(policy.preferMuteOverDuck);
    value["fadeMs"] = json::Value(policy.fadeMs);
    value["fadeSteps"] = json::Value(policy.fadeSteps);
    value["muteFadeMs"] = json::Value(policy.muteFadeMs);
    value["userMuteFadeMs"] = json::Value(policy.userMuteFadeMs);
    value["muteWhenSuspended"] = json::Value(policy.muteWhenSuspended);
    value["muteWhenDisplayOff"] = json::Value(policy.muteWhenDisplayOff);
    value["muteWhenLocked"] = json::Value(policy.muteWhenLocked);
    value["muteWhenBossKey"] = json::Value(policy.muteWhenBossKey);
    value["muteWhenOtherFullscreen"] = json::Value(policy.muteWhenOtherFullscreen);
    value["muteWhenOnBattery"] = json::Value(policy.muteWhenOnBattery);
    value["muteWhenEnergySaver"] = json::Value(policy.muteWhenEnergySaver);
    value["muteWhenOccluded"] = json::Value(policy.muteWhenOccluded);
    value["restoreOnInteraction"] = json::Value(policy.restoreOnInteraction);
    return value;
}

void PolicyFromJson(const json::Value& value, audio::AudioPolicyConfig& policy) {
    policy.enabled = json::GetBool(value, "enabled", policy.enabled);
    policy.duckVolume = static_cast<float>(ClampDouble(
        json::GetDouble(value, "duckVolume", policy.duckVolume), 0.0, 1.0));
    policy.preferMuteOverDuck = json::GetBool(value, "preferMuteOverDuck", policy.preferMuteOverDuck);
    policy.fadeMs = static_cast<int>(ClampInt64(json::GetInt(value, "fadeMs", policy.fadeMs), 0, 5000));
    policy.fadeSteps =
        static_cast<int>(ClampInt64(json::GetInt(value, "fadeSteps", policy.fadeSteps), 0, 64));
    policy.muteFadeMs =
        static_cast<int>(ClampInt64(json::GetInt(value, "muteFadeMs", policy.muteFadeMs), 0, 2000));
    policy.userMuteFadeMs = static_cast<int>(
        ClampInt64(json::GetInt(value, "userMuteFadeMs", policy.userMuteFadeMs), 0, 2000));
    policy.muteWhenSuspended = json::GetBool(value, "muteWhenSuspended", policy.muteWhenSuspended);
    policy.muteWhenDisplayOff = json::GetBool(value, "muteWhenDisplayOff", policy.muteWhenDisplayOff);
    policy.muteWhenLocked = json::GetBool(value, "muteWhenLocked", policy.muteWhenLocked);
    policy.muteWhenBossKey = json::GetBool(value, "muteWhenBossKey", policy.muteWhenBossKey);
    policy.muteWhenOtherFullscreen =
        json::GetBool(value, "muteWhenOtherFullscreen", policy.muteWhenOtherFullscreen);
    policy.muteWhenOnBattery = json::GetBool(value, "muteWhenOnBattery", policy.muteWhenOnBattery);
    policy.muteWhenEnergySaver = json::GetBool(value, "muteWhenEnergySaver", policy.muteWhenEnergySaver);
    policy.muteWhenOccluded = json::GetBool(value, "muteWhenOccluded", policy.muteWhenOccluded);
    policy.restoreOnInteraction =
        json::GetBool(value, "restoreOnInteraction", policy.restoreOnInteraction);
}

json::Value DetectorToJson(const audio::OtherAudioDetectorConfig& detector) {
    json::Value value = json::Value::MakeObject();
    value["peakThreshold"] = json::Value(static_cast<double>(detector.peakThreshold));
    value["attackSamples"] = json::Value(detector.attackSamples);
    value["releaseMs"] = json::Value(static_cast<int64_t>(detector.releaseMs));
    value["pollIntervalMs"] = json::Value(detector.pollIntervalMs);
    return value;
}

void DetectorFromJson(const json::Value& value, audio::OtherAudioDetectorConfig& detector) {
    detector.peakThreshold = static_cast<float>(
        ClampDouble(json::GetDouble(value, "peakThreshold", detector.peakThreshold), 0.0, 1.0));
    detector.attackSamples = static_cast<int>(
        ClampInt64(json::GetInt(value, "attackSamples", detector.attackSamples), 1, 100));
    detector.releaseMs =
        ClampInt64(json::GetInt(value, "releaseMs", detector.releaseMs), 0, 60000);
    detector.pollIntervalMs = static_cast<int>(
        ClampInt64(json::GetInt(value, "pollIntervalMs", detector.pollIntervalMs), 0, 10000));
}

json::Value RuleToJson(const AppRule& rule) {
    json::Value value = json::Value::MakeObject();
    value["exe"] = json::Value(rule.exe);
    value["enabled"] = json::Value(rule.enabled);
    value["muteWhenOtherAudio"] = json::Value(rule.muteWhenOtherAudio);
    value["muteWhenOtherFullscreen"] = json::Value(rule.muteWhenOtherFullscreen);
    value["muteWhenLocked"] = json::Value(rule.muteWhenLocked);
    value["pauseCaptureWhenOtherFullscreen"] = json::Value(rule.pauseCaptureWhenOtherFullscreen);
    value["pauseCaptureWhenOccluded"] = json::Value(rule.pauseCaptureWhenOccluded);
    return value;
}

AppRule RuleFromJson(const json::Value& value, const AppRule& fallback) {
    AppRule rule = fallback;
    rule.exe = json::GetString(value, "exe", rule.exe);
    rule.enabled = json::GetBool(value, "enabled", rule.enabled);
    rule.muteWhenOtherAudio = json::GetBool(value, "muteWhenOtherAudio", rule.muteWhenOtherAudio);
    rule.muteWhenOtherFullscreen =
        json::GetBool(value, "muteWhenOtherFullscreen", rule.muteWhenOtherFullscreen);
    rule.muteWhenLocked = json::GetBool(value, "muteWhenLocked", rule.muteWhenLocked);
    rule.pauseCaptureWhenOtherFullscreen =
        json::GetBool(value, "pauseCaptureWhenOtherFullscreen", rule.pauseCaptureWhenOtherFullscreen);
    rule.pauseCaptureWhenOccluded =
        json::GetBool(value, "pauseCaptureWhenOccluded", rule.pauseCaptureWhenOccluded);
    return rule;
}

bool EqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        if (std::tolower(ca) != std::tolower(cb)) return false;
    }
    return true;
}

}  // namespace

AppConfig Defaults() {
    AppConfig config;
    config.version = 1;
    config.scene.name = "default";
    config.scene.canvas = SizeI{0, 0};  // 0 => monitor physical size
    // No tiles by default: the app should build its first layout with
    // layout::DefaultScene(monitorPhysicalSize) once the monitor is known.
    config.appRules.clear();
    return config;
}

const AppRule* AppConfig::FindAppRule(std::string_view exe) const {
    for (const auto& rule : appRules) {
        if (rule.enabled && EqualsIgnoreCase(rule.exe, exe)) return &rule;
    }
    return nullptr;
}

bool Validate(const AppConfig& config, std::string* error) {
    if (config.version < 0) {
        if (error) *error = "config.version must be >= 0";
        return false;
    }
    if (config.power.pollIntervalMs < 16 || config.power.pollIntervalMs > 60000) {
        if (error) *error = "power.pollIntervalMs must be in [16, 60000]";
        return false;
    }
    const auto& decision = config.power.decision;
    if (decision.fullscreenCoverageThreshold < 0.0f || decision.fullscreenCoverageThreshold > 1.0f) {
        if (error) *error = "power.fullscreenCoverageThreshold must be in [0,1]";
        return false;
    }
    if (decision.occludedMaxVisibleFraction < 0.0f || decision.partialMaxVisibleFraction > 1.0f ||
        decision.occludedMaxVisibleFraction > decision.partialMaxVisibleFraction) {
        if (error) *error = "power occlusion thresholds must satisfy 0 <= occluded <= partial <= 1";
        return false;
    }
    for (int i = 0; i < power::kPowerStateCount; ++i) {
        const auto& debounce = config.power.debounce;
        if (debounce.enterMs[i] < 0 || debounce.enterMs[i] > 60000 || debounce.exitMs[i] < 0 ||
            debounce.exitMs[i] > 60000) {
            if (error) *error = "power.debounce values must be in [0, 60000] ms";
            return false;
        }
    }
    if (config.audio.policy.duckVolume < 0.0f || config.audio.policy.duckVolume > 1.0f) {
        if (error) *error = "audio.duckVolume must be in [0,1]";
        return false;
    }
    if (config.audio.policy.fadeMs < 0 || config.audio.policy.fadeSteps < 0) {
        if (error) *error = "audio fade must be non-negative";
        return false;
    }
    if (config.audio.otherAudio.attackSamples < 1 ||
        config.audio.otherAudio.peakThreshold < 0.0f ||
        config.audio.otherAudio.peakThreshold > 1.0f ||
        config.audio.otherAudio.releaseMs < 0) {
        if (error) *error = "audio.otherAudio fields are out of range";
        return false;
    }
    std::vector<std::string> ruleNames;
    for (size_t i = 0; i < config.appRules.size(); ++i) {
        const AppRule& rule = config.appRules[i];
        if (rule.exe.empty()) {
            if (error) *error = "appRules[" + std::to_string(i) + "].exe must not be empty";
            return false;
        }
        for (const auto& name : ruleNames) {
            if (EqualsIgnoreCase(name, rule.exe)) {
                if (error) *error = "appRules: duplicate exe '" + rule.exe + "'";
                return false;
            }
        }
        ruleNames.push_back(rule.exe);
    }
    return layout::ValidateScene(config.scene, error);
}

json::Value ToJson(const AppConfig& config) {
    json::Value root = json::Value::MakeObject();
    root["version"] = json::Value(config.version);

    json::Value power = json::Value::MakeObject();
    power["pollIntervalMs"] = json::Value(config.power.pollIntervalMs);
    power["fullscreenCoverageThreshold"] =
        json::Value(static_cast<double>(config.power.decision.fullscreenCoverageThreshold));
    power["occludedMaxVisibleFraction"] =
        json::Value(static_cast<double>(config.power.decision.occludedMaxVisibleFraction));
    power["partialMaxVisibleFraction"] =
        json::Value(static_cast<double>(config.power.decision.partialMaxVisibleFraction));
    power["treatMaximizedAsFullscreen"] =
        json::Value(config.power.decision.treatMaximizedAsFullscreen);
    json::Value debounce = json::Value::MakeObject();
    for (const auto& entry : kStateNames) {
        json::Value item = json::Value::MakeObject();
        item["enterMs"] = json::Value(config.power.debounce.EnterMs(entry.state));
        item["exitMs"] = json::Value(config.power.debounce.ExitMs(entry.state));
        debounce[entry.key] = std::move(item);
    }
    power["debounce"] = std::move(debounce);
    root["power"] = std::move(power);

    json::Value audio = json::Value::MakeObject();
    json::Value policy = PolicyToJson(config.audio.policy);
    for (auto& member : *policy.object()) {
        audio[member.first] = member.second;
    }
    audio["otherAudio"] = DetectorToJson(config.audio.otherAudio);
    json::Value ignore = json::Value::MakeArray();
    for (const auto& name : config.audio.ignoreExeNames) ignore.push_back(json::Value(name));
    audio["ignoreExeNames"] = std::move(ignore);
    audio["restoreStatePath"] = json::Value(config.audio.restoreStatePath);
    root["audio"] = std::move(audio);

    root["scene"] = layout::SceneToJson(config.scene);

    json::Value rules = json::Value::MakeArray();
    for (const auto& rule : config.appRules) rules.push_back(RuleToJson(rule));
    root["appRules"] = std::move(rules);
    return root;
}

bool FromJson(const json::Value& value, AppConfig& config, std::string* error) {
    if (!value.is_object()) {
        if (error) *error = "config: root must be an object";
        return false;
    }
    AppConfig parsed = config;

    const json::Value* power = value.find("power");
    if (power) {
        if (!power->is_object()) {
            if (error) *error = "config.power must be an object";
            return false;
        }
        parsed.power.pollIntervalMs = static_cast<int>(
            ClampInt64(json::GetInt(*power, "pollIntervalMs", parsed.power.pollIntervalMs), 16, 60000));
        auto& decision = parsed.power.decision;
        decision.fullscreenCoverageThreshold = static_cast<float>(
            ClampDouble(json::GetDouble(*power, "fullscreenCoverageThreshold",
                                        decision.fullscreenCoverageThreshold),
                        0.0, 1.0));
        decision.occludedMaxVisibleFraction = static_cast<float>(
            ClampDouble(json::GetDouble(*power, "occludedMaxVisibleFraction",
                                        decision.occludedMaxVisibleFraction),
                        0.0, 1.0));
        decision.partialMaxVisibleFraction = static_cast<float>(
            ClampDouble(json::GetDouble(*power, "partialMaxVisibleFraction",
                                        decision.partialMaxVisibleFraction),
                        0.0, 1.0));
        decision.treatMaximizedAsFullscreen =
            json::GetBool(*power, "treatMaximizedAsFullscreen", decision.treatMaximizedAsFullscreen);
        if (const json::Value* debounce = power->find("debounce")) {
            if (!debounce->is_object()) {
                if (error) *error = "config.power.debounce must be an object";
                return false;
            }
            for (const auto& entry : kStateNames) {
                const json::Value* item = debounce->find(entry.key);
                if (!item) continue;
                if (!item->is_object()) {
                    if (error) *error = "config.power.debounce." + std::string(entry.key) + " must be an object";
                    return false;
                }
                const int64_t enter =
                    ClampInt64(json::GetInt(*item, "enterMs", parsed.power.debounce.EnterMs(entry.state)),
                               0, 60000);
                const int64_t exit =
                    ClampInt64(json::GetInt(*item, "exitMs", parsed.power.debounce.ExitMs(entry.state)),
                               0, 60000);
                parsed.power.debounce.Set(entry.state, enter, exit);
            }
        }
    }

    const json::Value* audio = value.find("audio");
    if (audio) {
        if (!audio->is_object()) {
            if (error) *error = "config.audio must be an object";
            return false;
        }
        PolicyFromJson(*audio, parsed.audio.policy);
        if (const json::Value* detector = audio->find("otherAudio")) {
            if (!detector->is_object()) {
                if (error) *error = "config.audio.otherAudio must be an object";
                return false;
            }
            DetectorFromJson(*detector, parsed.audio.otherAudio);
        }
        if (const json::Value* ignore = audio->find("ignoreExeNames")) {
            if (!ignore->is_array()) {
                if (error) *error = "config.audio.ignoreExeNames must be an array";
                return false;
            }
            parsed.audio.ignoreExeNames.clear();
            for (size_t i = 0; i < ignore->size(); ++i) {
                if (!ignore->at(i).is_string()) {
                    if (error) *error = "config.audio.ignoreExeNames[" + std::to_string(i) + "] must be a string";
                    return false;
                }
                parsed.audio.ignoreExeNames.push_back(ignore->at(i).as_string());
            }
        }
        parsed.audio.restoreStatePath =
            json::GetString(*audio, "restoreStatePath", parsed.audio.restoreStatePath);
    }

    const json::Value* scene = value.find("scene");
    if (scene) {
        if (!layout::SceneFromJson(*scene, parsed.scene, error)) return false;
    }

    const json::Value* rules = value.find("appRules");
    if (rules) {
        if (!rules->is_array()) {
            if (error) *error = "config.appRules must be an array";
            return false;
        }
        std::vector<AppRule> parsedRules;
        parsedRules.reserve(rules->size());
        for (size_t i = 0; i < rules->size(); ++i) {
            const json::Value& item = rules->at(i);
            if (!item.is_object()) {
                if (error) *error = "config.appRules[" + std::to_string(i) + "] must be an object";
                return false;
            }
            parsedRules.push_back(RuleFromJson(item, AppRule{}));
        }
        parsed.appRules = std::move(parsedRules);
    }

    if (!Validate(parsed, error)) return false;
    config = std::move(parsed);
    return true;
}

bool LoadFromString(std::string_view text, AppConfig& config, std::string* error) {
    std::string parseError;
    const auto parsed = json::Value::parse(text, &parseError);
    if (!parsed) {
        if (error) *error = "config JSON parse error: " + parseError;
        return false;
    }
    AppConfig loaded = config;
    if (!FromJson(*parsed, loaded, error)) return false;
    config = std::move(loaded);
    return true;
}

bool LoadFromFile(const std::string& path, AppConfig& config, std::string* error) {
    std::ifstream file(Utf8Path(path), std::ios::binary);
    if (!file) {
        if (error) *error = "cannot open config file: " + path;
        return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return LoadFromString(buffer.str(), config, error);
}

bool SaveToFile(const std::string& path, const AppConfig& config, std::string* error) {
    if (!Validate(config, error)) return false;
    std::error_code ec;
    const std::filesystem::path filePath = Utf8Path(path);
    if (filePath.has_parent_path()) {
        std::filesystem::create_directories(filePath.parent_path(), ec);
    }
    std::ofstream file(filePath, std::ios::binary | std::ios::trunc);
    if (!file) {
        if (error) *error = "cannot open config for writing: " + path;
        return false;
    }
    const std::string text = ToJson(config).dump(2) + "\n";
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file) {
        if (error) *error = "write failed: " + path;
        return false;
    }
    return true;
}

}  // namespace wp::config
