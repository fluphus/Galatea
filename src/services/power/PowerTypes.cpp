// Wallpaper project — services/power/PowerTypes.cpp
#include "power/PowerTypes.h"

namespace wp::power {
namespace {

constexpr int Idx(PowerUiState state) noexcept { return static_cast<int>(state); }

// PARTIAL_OCCLUDED follows
// the main plan (v0.5: 60/60, "DWM still has to composite"); perf/08 suggests
// 30/30 — integrators can override via config, the default stays with v0.5.
constexpr StateActions kActions[kPowerStateCount] = {
    /* Suspended        */ {false, 0, false, 0, true, false, 4, true},
    /* DisplayOff       */ {false, 0, false, 0, true, false, 3, true},
    /* Locked           */ {false, 0, false, 0, true, false, 2, true},
    /* BossKey          */ {false, 0, false, 0, true, true, 1, false},
    /* OtherFullscreen  */ {false, 0, false, 0, true, false, 2, true},
    /* EnergySaver      */ {true, 30, true, 30, true, false, 1, true},
    /* OnBattery        */ {true, 30, true, 30, true, false, 1, true},
    /* Occluded         */ {false, 0, false, 0, false, false, 2, true},
    /* PartialOccluded  */ {true, 60, true, 60, false, false, 1, false},
    /* ActiveVisible    */ {true, 60, true, 60, false, false, 0, false},
};

}  // namespace

const char* ToString(PowerUiState state) noexcept {
    switch (state) {
        case PowerUiState::Suspended: return "SUSPENDED";
        case PowerUiState::DisplayOff: return "DISPLAY_OFF";
        case PowerUiState::Locked: return "LOCKED";
        case PowerUiState::BossKey: return "BOSS_KEY";
        case PowerUiState::OtherFullscreen: return "OTHER_FULLSCREEN";
        case PowerUiState::EnergySaver: return "ENERGY_SAVER";
        case PowerUiState::OnBattery: return "ON_BATTERY";
        case PowerUiState::Occluded: return "OCCLUDED";
        case PowerUiState::PartialOccluded: return "PARTIAL_OCCLUDED";
        case PowerUiState::ActiveVisible: return "ACTIVE_VISIBLE";
    }
    return "UNKNOWN";
}

bool IsPausedState(PowerUiState state) noexcept { return kActions[Idx(state)].presentFps <= 0; }

bool IsPowerSaverState(PowerUiState state) noexcept {
    return state == PowerUiState::EnergySaver || state == PowerUiState::OnBattery;
}

const char* ToString(TriggerSource source) noexcept {
    switch (source) {
        case TriggerSource::None: return "none";
        case TriggerSource::Suspended: return "suspended";
        case TriggerSource::DisplayOff: return "display_off";
        case TriggerSource::SessionLocked: return "session_locked";
        case TriggerSource::RemoteSession: return "remote_session";
        case TriggerSource::BossKey: return "boss_key";
        case TriggerSource::NotificationFullscreen: return "notification_fullscreen";
        case TriggerSource::ForegroundGeometry: return "foreground_geometry";
        case TriggerSource::EnergySaver: return "energy_saver";
        case TriggerSource::OnBattery: return "on_battery";
        case TriggerSource::WallpaperOccluded: return "wallpaper_occluded";
        case TriggerSource::WallpaperPartiallyOccluded: return "wallpaper_partially_occluded";
    }
    return "none";
}

const char* ToString(DisplayState state) noexcept {
    switch (state) {
        case DisplayState::Unknown: return "unknown";
        case DisplayState::Off: return "off";
        case DisplayState::On: return "on";
        case DisplayState::Dim: return "dim";
    }
    return "unknown";
}

const char* ToString(UserNotificationState state) noexcept {
    switch (state) {
        case UserNotificationState::Unknown: return "unknown";
        case UserNotificationState::NotPresent: return "QUNS_NOT_PRESENT";
        case UserNotificationState::Busy: return "QUNS_BUSY";
        case UserNotificationState::RunningD3DFullScreen: return "QUNS_RUNNING_D3D_FULL_SCREEN";
        case UserNotificationState::PresentationMode: return "QUNS_PRESENTATION_MODE";
        case UserNotificationState::AcceptsNotifications: return "QUNS_ACCEPTS_NOTIFICATIONS";
        case UserNotificationState::QuietTime: return "QUNS_QUIET_TIME";
        case UserNotificationState::App: return "QUNS_APP";
    }
    return "unknown";
}

PowerDebounceConfig PowerDebounceConfig::Defaults() {
    PowerDebounceConfig config;
    // Default power policies:
    // fullscreen enter 1.5 s / exit 1 s; lock, display-off and suspend are
    // immediate (DWM may already be blocked, we must stop presenting at once).
    config.Set(PowerUiState::Suspended, 0, 0);
    config.Set(PowerUiState::DisplayOff, 0, 0);
    config.Set(PowerUiState::Locked, 0, 0);
    config.Set(PowerUiState::BossKey, 0, 0);
    config.Set(PowerUiState::OtherFullscreen, 1500, 1000);
    config.Set(PowerUiState::EnergySaver, 1000, 1500);
    config.Set(PowerUiState::OnBattery, 1000, 1500);
    config.Set(PowerUiState::Occluded, 1500, 1000);
    config.Set(PowerUiState::PartialOccluded, 500, 1000);
    config.Set(PowerUiState::ActiveVisible, 0, 0);
    return config;
}

const StateActions& ActionsFor(PowerUiState state) noexcept { return kActions[Idx(state)]; }

bool IsRawTriggered(PowerUiState state, const PowerSignals& signals,
                    const PowerDecisionConfig& decision) noexcept {
    switch (state) {
        case PowerUiState::Suspended:
            return signals.suspended;
        case PowerUiState::DisplayOff:
            return signals.display == DisplayState::Off;
        case PowerUiState::Locked:
            return signals.sessionLocked || signals.remoteSession ||
                   signals.notification == UserNotificationState::NotPresent;
        case PowerUiState::BossKey:
            return signals.bossKeyActive;
        case PowerUiState::OtherFullscreen:
            if (signals.foregroundFullscreen) return true;
            if (decision.treatMaximizedAsFullscreen && signals.foregroundMaximizedOnly) return true;
            switch (signals.notification) {
                case UserNotificationState::Busy:
                case UserNotificationState::RunningD3DFullScreen:
                case UserNotificationState::PresentationMode:
                    return true;
                default:
                    return false;
            }
        case PowerUiState::EnergySaver:
            return signals.energySaver;
        case PowerUiState::OnBattery:
            return signals.onBattery;
        case PowerUiState::Occluded:
            return signals.occlusionKnown &&
                   signals.wallpaperVisibleFraction <= decision.occludedMaxVisibleFraction;
        case PowerUiState::PartialOccluded:
            return signals.occlusionKnown &&
                   signals.wallpaperVisibleFraction > decision.occludedMaxVisibleFraction &&
                   signals.wallpaperVisibleFraction < decision.partialMaxVisibleFraction;
        case PowerUiState::ActiveVisible:
            return false;
    }
    return false;
}

TriggerSource TriggerForState(PowerUiState state, const PowerSignals& signals) noexcept {
    switch (state) {
        case PowerUiState::Suspended:
            return signals.suspended ? TriggerSource::Suspended : TriggerSource::None;
        case PowerUiState::DisplayOff:
            return signals.display == DisplayState::Off ? TriggerSource::DisplayOff : TriggerSource::None;
        case PowerUiState::Locked:
            if (signals.sessionLocked) return TriggerSource::SessionLocked;
            if (signals.remoteSession) return TriggerSource::RemoteSession;
            if (signals.notification == UserNotificationState::NotPresent) {
                return TriggerSource::SessionLocked;
            }
            return TriggerSource::None;
        case PowerUiState::BossKey:
            return signals.bossKeyActive ? TriggerSource::BossKey : TriggerSource::None;
        case PowerUiState::OtherFullscreen:
            if (signals.foregroundFullscreen) return TriggerSource::ForegroundGeometry;
            switch (signals.notification) {
                case UserNotificationState::Busy:
                case UserNotificationState::RunningD3DFullScreen:
                case UserNotificationState::PresentationMode:
                    return TriggerSource::NotificationFullscreen;
                default:
                    break;
            }
            if (signals.foregroundMaximizedOnly) return TriggerSource::ForegroundGeometry;
            return TriggerSource::None;
        case PowerUiState::EnergySaver:
            return signals.energySaver ? TriggerSource::EnergySaver : TriggerSource::None;
        case PowerUiState::OnBattery:
            return signals.onBattery ? TriggerSource::OnBattery : TriggerSource::None;
        case PowerUiState::Occluded:
            return TriggerSource::WallpaperOccluded;
        case PowerUiState::PartialOccluded:
            return TriggerSource::WallpaperPartiallyOccluded;
        case PowerUiState::ActiveVisible:
            return TriggerSource::None;
    }
    return TriggerSource::None;
}

}  // namespace wp::power
