// Wallpaper project — services/audio/AudioSessionController.h
//
// WASAPI session control for the game's render session(s).  Read-only detection
// (enumerate sessions, peak meters) plus session-level mute/volume via
// ISimpleAudioVolume — never endpoint volume, never recording/capture.
//
// Implementation notes:
//  * COM is initialised as MTA in Initialize(); a caller that already lives in
//    an STA gets RPC_E_CHANGED_MODE and must keep using the controller from
//    that same thread.
//  * IMMNotificationClient callbacks arrive on COM threads.  The controller
//    only latches a pending event; poll ConsumeDeviceChange() from your state
//    thread (or use SetDeviceChangeCallback and post to your own thread).
//  * Session objects are released from the thread that enumerated them; cache
//    is refreshed on Scan()/RefreshSessions(), so use one thread.
//  * ISimpleAudioVolume/IAudioMeterInformation are QI'd from the enumerated
//    session control object, which is the widely used practice.  Exclusive-mode
//    streams are not controllable nor metered; the controller reports them as
//    !controllable and the app should fall back to in-game volume (docs §8).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "audio/AudioPolicy.h"
#include "audio/AudioSessionStore.h"

namespace wp::audio {

struct AudioSessionInfo {
    std::string instanceIdentifier;  // GetSessionInstanceIdentifier()
    std::string sessionIdentifier;   // GetSessionIdentifier()
    std::string displayName;         // GetDisplayName() (best effort)
    std::string endpointId;
    uint32_t processId = 0;
    bool systemSounds = false;
    bool active = false;        // AudioSessionStateActive
    bool isGameSession = false; // PID matches SetGamePids()
    bool controllable = false;  // ISimpleAudioVolume available (shared mode)
    bool muted = false;
    float volume = 1.0f;
    float peak = 0.0f;
    bool meterAvailable = false;

    // A wallpaper can keep rendering a live audio stream with its
    // session muted. Its meter alone must not duck another game.
    bool audibleSource() const noexcept {
        return active && meterAvailable && !muted && volume > 0.0f;
    }
};

struct AudioScanResult {
    int endpointCount = 0;
    int sessionCount = 0;
    int gameSessionCount = 0;
    int activeOtherSessionCount = 0;
    bool otherAppsPlaying = false;  // debounced
    float otherAppsPeak = 0.0f;     // max qualifying peak of this scan
    std::vector<AudioSessionInfo> sessions;

    bool anyGameSessionFound() const { return gameSessionCount > 0; }
};

enum class AudioDeviceChangeKind : int {
    Unknown = 0,
    DefaultDeviceChanged,
    DeviceAdded,
    DeviceRemoved,
    DeviceStateChanged,
    PropertyValueChanged,
};

const char* ToString(AudioDeviceChangeKind kind) noexcept;

struct AudioDeviceChange {
    AudioDeviceChangeKind kind = AudioDeviceChangeKind::Unknown;
    std::string deviceId;
    bool isRender = true;
};

class AudioSessionController {
public:
    struct Config {
        // The game might render to a non-default endpoint after a device switch;
        // scanning all active render endpoints is more robust and still read-only.
        bool scanAllRenderEndpoints = true;
        bool registerDeviceNotifications = true;
        OtherAudioDetectorConfig otherAudio;
        // Optional exe-name whitelist for the "other app playing" detector.
        // The L2 scanner only sees a PID; the caller passes the ignore list it
        // resolves from these names (e.g. screen recorders).
        std::vector<std::string> ignoreExeNames;
        // Resolved PIDs of the same whitelist (0 = our own process is always ignored).
        std::vector<uint32_t> ignoredProcessIds;
    };

    AudioSessionController();
    ~AudioSessionController();
    AudioSessionController(const AudioSessionController&) = delete;
    AudioSessionController& operator=(const AudioSessionController&) = delete;

    void SetConfig(const Config& config);
    Config config() const;

    bool Initialize(std::string* error = nullptr);
    // Restores every value we still owe, unregisters notifications and
    // releases COM objects.  Safe to call multiple times.
    void Shutdown();
    bool initialized() const;

    // PID matching for the game (include launcher/child PIDs if desired; the
    // caller owns process-tree resolution so this module does no OpenProcess).
    void SetGamePids(std::vector<uint32_t> processIds);
    void AddGamePid(uint32_t processId);
    void ClearGamePids();
    std::vector<uint32_t> gamePids() const;

    // Re-enumerates sessions on all scanned render endpoints and returns the
    // number of sessions cached (also refreshes the COM references used by
    // ApplyPolicy).
    size_t RefreshSessions();

    // RefreshSessions + fill peaks/states/volume and feed the other-audio
    // detector. Returns the scan result (also available for logging/UI).
    AudioScanResult Scan();

    // Applies the target to all cached game sessions.  UserVolume restores the
    // remembered original values.  Returns true if at least one controllable
    // game session was found (false also when not initialized).
    bool ApplyPolicy(const AudioDecision& decision);

    // Direct per-game session volume for the UI (0..1), preserving mute state.
    // This does not touch endpoint volume or other applications.
    bool SetGameVolume(float volume);

    // Direct per-game session mute (preserving volume), remembered for restore
    // on exit/crash like SetGameVolume. Used by --start-muted.
    bool SetGameMuted(bool muted);

    // Stepped fade variant of ApplyPolicy (blocks the calling thread for at
    // most fadeMs + one step; shouldCancel is polled between steps).  The final
    // state is identical to ApplyPolicy.
    bool ApplyPolicyFaded(const AudioDecision& decision,
                          const std::function<bool()>& shouldCancel = {});

    // Restores all remembered originals for currently visible sessions.
    bool RestoreAllOriginal();

    std::vector<AudioSessionInfo> GameSessions() const;
    size_t gameSessionCount() const;
    const OtherAudioDetector& activityDetector() const;

    SessionRestoreStore& restoreStore();
    const SessionRestoreStore& restoreStore() const;
    bool SaveRestoreState(const std::string& path, std::string* error = nullptr) const;
    bool LoadRestoreState(const std::string& path, std::string* error = nullptr);

    // Default crash-recovery location:
    // %LOCALAPPDATA%\<appName>\audio-session-restore.json
    static std::string DefaultRestoreStatePath(std::string_view appName);

    // Thread-safe: set from any thread, invoked on a COM callback thread.
    void SetDeviceChangeCallback(std::function<void(const AudioDeviceChange&)> callback);
    // Thread-safe: returns true and fills `change` when a device event arrived.
    bool ConsumeDeviceChange(AudioDeviceChange& change);
    bool HasPendingDeviceChange() const;

    std::string Diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wp::audio
