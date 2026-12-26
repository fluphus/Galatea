// Wallpaper project — services/audio/AudioSessionStore.h
//
// Crash-safe bookkeeping of the session values we changed.
// mute/volume changes persist on the session and can
// poison the user's system if the app crashes before restoring them, therefore
// every modification must first remember {mute, volume}; the app restores on
// exit and re-checks at startup.
//
// Keys: GetSessionInstanceIdentifier() is the primary key (per the plan).
// Because a new process instance normally gets a new instance identifier,
// GetSessionIdentifier() is also stored and used as a fallback when matching
// after a crash/restart.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace wp::audio {

struct SessionVolumeSnapshot {
    std::string instanceIdentifier;
    std::string sessionIdentifier;
    uint32_t processId = 0;
    bool originalMute = false;
    float originalVolume = 1.0f;
    bool modified = false;  // we applied a non-user value and still owe a restore
};

class SessionRestoreStore {
public:
    static constexpr size_t kMaxEntries = 256;

    // Records the original values unless an entry for this instance already
    // exists.  Volumes are clamped to [0,1] and NaN is replaced with 1.0.
    void RememberIfAbsent(std::string instanceIdentifier, std::string sessionIdentifier,
                          uint32_t processId, bool originalMute, float originalVolume);

    const SessionVolumeSnapshot* FindByInstance(std::string_view instanceIdentifier) const;
    const SessionVolumeSnapshot* FindBySession(std::string_view sessionIdentifier) const;
    SessionVolumeSnapshot* FindByInstance(std::string_view instanceIdentifier);

    void MarkModified(std::string_view instanceIdentifier);
    void Forget(std::string_view instanceIdentifier);
    void Clear();

    size_t size() const noexcept { return entries_.size(); }
    size_t modifiedCount() const noexcept;
    const std::vector<SessionVolumeSnapshot>& entries() const noexcept { return entries_; }

    std::string ToJson() const;
    bool FromJson(std::string_view text, std::string* error = nullptr);

    bool SaveToFile(const std::string& path, std::string* error = nullptr) const;
    bool LoadFromFile(const std::string& path, std::string* error = nullptr);

private:
    void EvictIfNeeded();
    std::vector<SessionVolumeSnapshot> entries_;
};

}  // namespace wp::audio
