// Wallpaper project — services/audio/AudioSessionStore.cpp
#include "audio/AudioSessionStore.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "common/Json.h"
#include "common/Utf8Path.h"

namespace wp::audio {
namespace {

float SanitizeVolume(float volume) {
    if (!std::isfinite(volume)) return 1.0f;
    return std::clamp(volume, 0.0f, 1.0f);
}

}  // namespace

void SessionRestoreStore::EvictIfNeeded() {
    while (entries_.size() > kMaxEntries) {
        auto it = std::find_if(entries_.begin(), entries_.end(),
                               [](const SessionVolumeSnapshot& entry) { return !entry.modified; });
        if (it == entries_.end()) it = entries_.begin();
        entries_.erase(it);
    }
}

void SessionRestoreStore::RememberIfAbsent(std::string instanceIdentifier,
                                           std::string sessionIdentifier, uint32_t processId,
                                           bool originalMute, float originalVolume) {
    if (instanceIdentifier.empty()) return;
    if (FindByInstance(instanceIdentifier) != nullptr) return;
    SessionVolumeSnapshot entry;
    entry.instanceIdentifier = std::move(instanceIdentifier);
    entry.sessionIdentifier = std::move(sessionIdentifier);
    entry.processId = processId;
    entry.originalMute = originalMute;
    entry.originalVolume = SanitizeVolume(originalVolume);
    entry.modified = false;
    entries_.push_back(std::move(entry));
    EvictIfNeeded();
}

const SessionVolumeSnapshot* SessionRestoreStore::FindByInstance(
    std::string_view instanceIdentifier) const {
    for (const auto& entry : entries_) {
        if (entry.instanceIdentifier == instanceIdentifier) return &entry;
    }
    return nullptr;
}

const SessionVolumeSnapshot* SessionRestoreStore::FindBySession(
    std::string_view sessionIdentifier) const {
    if (sessionIdentifier.empty()) return nullptr;
    for (const auto& entry : entries_) {
        if (entry.sessionIdentifier == sessionIdentifier) return &entry;
    }
    return nullptr;
}

SessionVolumeSnapshot* SessionRestoreStore::FindByInstance(std::string_view instanceIdentifier) {
    for (auto& entry : entries_) {
        if (entry.instanceIdentifier == instanceIdentifier) return &entry;
    }
    return nullptr;
}

void SessionRestoreStore::MarkModified(std::string_view instanceIdentifier) {
    if (SessionVolumeSnapshot* entry = FindByInstance(instanceIdentifier)) entry->modified = true;
}

void SessionRestoreStore::Forget(std::string_view instanceIdentifier) {
    entries_.erase(std::remove_if(entries_.begin(), entries_.end(),
                                  [&](const SessionVolumeSnapshot& entry) {
                                      return entry.instanceIdentifier == instanceIdentifier;
                                  }),
                   entries_.end());
}

void SessionRestoreStore::Clear() { entries_.clear(); }

size_t SessionRestoreStore::modifiedCount() const noexcept {
    return static_cast<size_t>(std::count_if(entries_.begin(), entries_.end(),
                                             [](const SessionVolumeSnapshot& entry) {
                                                 return entry.modified;
                                             }));
}

std::string SessionRestoreStore::ToJson() const {
    json::Value root = json::Value::MakeObject();
    root["version"] = json::Value(1);
    json::Value sessions = json::Value::MakeArray();
    for (const auto& entry : entries_) {
        json::Value item = json::Value::MakeObject();
        item["instanceIdentifier"] = json::Value(entry.instanceIdentifier);
        item["sessionIdentifier"] = json::Value(entry.sessionIdentifier);
        item["processId"] = json::Value(static_cast<int64_t>(entry.processId));
        item["originalMute"] = json::Value(entry.originalMute);
        item["originalVolume"] = json::Value(static_cast<double>(entry.originalVolume));
        item["modified"] = json::Value(entry.modified);
        sessions.push_back(std::move(item));
    }
    root["sessions"] = std::move(sessions);
    return root.dump(2);
}

bool SessionRestoreStore::FromJson(std::string_view text, std::string* error) {
    std::string parseError;
    const auto parsed = json::Value::parse(text, &parseError);
    if (!parsed) {
        if (error) *error = "audio restore state: " + parseError;
        return false;
    }
    const json::Value& root = *parsed;
    if (!root.is_object()) {
        if (error) *error = "audio restore state: root must be an object";
        return false;
    }
    const json::Value* sessions = root.find("sessions");
    std::vector<SessionVolumeSnapshot> entries;
    if (sessions) {
        if (!sessions->is_array()) {
            if (error) *error = "audio restore state: 'sessions' must be an array";
            return false;
        }
        entries.reserve(sessions->size());
        for (size_t i = 0; i < sessions->size(); ++i) {
            const json::Value& item = sessions->at(i);
            if (!item.is_object()) {
                if (error) *error = "audio restore state: sessions[" + std::to_string(i) + "] must be an object";
                return false;
            }
            SessionVolumeSnapshot entry;
            entry.instanceIdentifier = json::GetString(item, "instanceIdentifier", "");
            entry.sessionIdentifier = json::GetString(item, "sessionIdentifier", "");
            if (entry.instanceIdentifier.empty()) continue;
            entry.processId = static_cast<uint32_t>(json::GetInt(item, "processId", 0));
            entry.originalMute = json::GetBool(item, "originalMute", false);
            entry.originalVolume = SanitizeVolume(
                static_cast<float>(json::GetDouble(item, "originalVolume", 1.0)));
            entry.modified = json::GetBool(item, "modified", true);
            entries.push_back(std::move(entry));
        }
    }
    entries_ = std::move(entries);
    EvictIfNeeded();
    return true;
}

bool SessionRestoreStore::SaveToFile(const std::string& path, std::string* error) const {
    std::ofstream file(Utf8Path(path), std::ios::binary | std::ios::trunc);
    if (!file) {
        if (error) *error = "cannot open for writing: " + path;
        return false;
    }
    const std::string text = ToJson();
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file) {
        if (error) *error = "write failed: " + path;
        return false;
    }
    return true;
}

bool SessionRestoreStore::LoadFromFile(const std::string& path, std::string* error) {
    std::ifstream file(Utf8Path(path), std::ios::binary);
    if (!file) {
        // Missing file is not an error: first run.
        if (error) error->clear();
        return false;
    }
    std::ostringstream buffer;
    buffer << file.rdbuf();
    return FromJson(buffer.str(), error);
}

}  // namespace wp::audio
