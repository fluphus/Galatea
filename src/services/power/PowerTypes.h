// Wallpaper project — services/power/PowerTypes.h
//
// Pure (Win32-free) power/occlusion state model shared by the state machine,
// the Win32 detector and the audio policy.  The state order determines priority.
//
// Design note — "paused means 0 fps": states whose action table has
// presentFps == 0 are pause states.  The pipeline must stop presenting and must
// not run a fallback low-fps loop; our capture does not keep the game alive
// (the game renders independently), so 0 fps is the only
// correct value and the module merely reports the state + actions.
#pragma once

#include <cstdint>
#include <string_view>

namespace wp::power {

enum class PowerUiState : int {
    // Priority order: index 0 is the highest priority.  The machine picks the
    // highest-priority confirmed state; ActiveVisible is the fallback.
    Suspended = 0,
    DisplayOff,
    Locked,
    BossKey,
    OtherFullscreen,
    EnergySaver,
    OnBattery,
    Occluded,
    PartialOccluded,
    ActiveVisible,
};
inline constexpr int kPowerStateCount = 10;

const char* ToString(PowerUiState state) noexcept;
bool IsPausedState(PowerUiState state) noexcept;  // 0 present by design
bool IsPowerSaverState(PowerUiState state) noexcept;

enum class TriggerSource : int {
    None = 0,
    Suspended,
    DisplayOff,
    SessionLocked,
    RemoteSession,
    BossKey,
    NotificationFullscreen,
    ForegroundGeometry,
    EnergySaver,
    OnBattery,
    WallpaperOccluded,
    WallpaperPartiallyOccluded,
};
const char* ToString(TriggerSource source) noexcept;

enum class DisplayState : int { Unknown = 0, Off, On, Dim };
const char* ToString(DisplayState state) noexcept;

enum class UserNotificationState : int {
    Unknown = 0,
    NotPresent,           // QUNS_NOT_PRESENT (locked / screensaver / non-interactive)
    Busy,                 // QUNS_BUSY (fullscreen app or presentation settings)
    RunningD3DFullScreen, // QUNS_RUNNING_D3D_FULL_SCREEN (exclusive D3D)
    PresentationMode,     // QUNS_PRESENTATION_MODE
    AcceptsNotifications, // QUNS_ACCEPTS_NOTIFICATIONS
    QuietTime,            // QUNS_QUIET_TIME
    App,                  // QUNS_APP
};
const char* ToString(UserNotificationState state) noexcept;

// Raw signals sampled by PowerStateDetector::Poll().  The state machine is a
// pure function of these values, so tests can synthesise any situation.
struct PowerSignals {
    bool suspended = false;               // PBT_APMSUSPEND latched until resume
    DisplayState display = DisplayState::Unknown;
    bool sessionLocked = false;           // WTS_SESSION_LOCK latched
    bool remoteSession = false;           // RDP / WTS remote disconnect
    bool bossKeyActive = false;           // set by the boss-key controller
    UserNotificationState notification = UserNotificationState::Unknown;
    bool foregroundFullscreen = false;    // QUNS busy/d3d-fullscreen OR geometry
    bool foregroundMaximizedOnly = false; // geometry says maximized (not fullscreen)
    bool energySaver = false;             // Energy Saver / Battery Saver on
    bool onBattery = false;               // ACLineStatus == 0
    bool occlusionKnown = false;          // visibleFraction is meaningful
    float wallpaperVisibleFraction = 1.0f;  // 1 = fully visible, 0 = fully covered
};

struct PowerDebounceConfig {
    // Indexed by PowerUiState.  enterMs/exitMs are confirmation delays in ms.
    // 0 = flip immediately (used for lock / display off / suspend / boss key).
    int64_t enterMs[kPowerStateCount]{};
    int64_t exitMs[kPowerStateCount]{};

    static PowerDebounceConfig Defaults();

    int64_t EnterMs(PowerUiState state) const noexcept { return enterMs[static_cast<int>(state)]; }
    int64_t ExitMs(PowerUiState state) const noexcept { return exitMs[static_cast<int>(state)]; }
    void Set(PowerUiState state, int64_t enter, int64_t exit) noexcept {
        enterMs[static_cast<int>(state)] = enter;
        exitMs[static_cast<int>(state)] = exit;
    }
};

struct PowerDecisionConfig {
    float fullscreenCoverageThreshold = 0.95f;  // geometry >= this => fullscreen
    float occludedMaxVisibleFraction = 0.02f;   // visibleFraction <= this => OCCLUDED
    float partialMaxVisibleFraction = 0.95f;    // visibleFraction <  this => PARTIAL
    bool treatMaximizedAsFullscreen = false;    // WE has a separate "maximized" rule
};

// Per-state pipeline actions.  0 fps/present is the intended pause semantics.
struct StateActions {
    bool captureEnabled = true;
    int captureFps = 60;
    bool presentEnabled = true;
    int presentFps = 60;
    bool muteGameAudio = false;   // recommended audio default (audio policy is authoritative)
    bool keepCaptureSession = false;  // BOSS_KEY: keep session <= 10 s at <= 1 fps
    int releaseLevel = 0;         // 0 none, 1..4 = perf L1..L4 release tiers
    bool ecoQos = false;          // apply PROCESS_POWER_THROTTLING_EXECUTION_SPEED to ourselves
};

const StateActions& ActionsFor(PowerUiState state) noexcept;

struct PowerEvaluation {
    PowerUiState state = PowerUiState::ActiveVisible;
    TriggerSource trigger = TriggerSource::None;
    bool changed = false;
    int64_t stateSinceMs = 0;
    int64_t nowMs = 0;
    StateActions actions{};
    bool occlusionKnown = false;
    float wallpaperVisibleFraction = 1.0f;

    // Pause semantics: presentFps == 0 => issue no presents at all (0 fps).
    bool paused() const noexcept { return actions.presentFps <= 0 || !actions.presentEnabled; }
};

struct PowerTransition {
    PowerUiState from = PowerUiState::ActiveVisible;
    PowerUiState to = PowerUiState::ActiveVisible;
    TriggerSource trigger = TriggerSource::None;
    int64_t atMs = 0;
};

// True when `state`'s raw condition holds for the given signals.  Exposed so
// the detector, the audio policy and tests share exactly the same rules.
bool IsRawTriggered(PowerUiState state, const PowerSignals& signals,
                    const PowerDecisionConfig& decision = {}) noexcept;

// Maps the raw signal(s) that trigger `state` to a diagnostic source.  Returns
// TriggerSource::None when the state is not currently triggered.
TriggerSource TriggerForState(PowerUiState state, const PowerSignals& signals) noexcept;

}  // namespace wp::power
