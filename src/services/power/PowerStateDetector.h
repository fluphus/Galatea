// Wallpaper project — services/power/PowerStateDetector.h
//
// Read-only Win32 detection layer for the power state machine.  It never
// changes system state: no window creation, no power requests, no display
// settings, no process manipulation.  It only queries documented APIs and
// registers window notifications; the caller owns the (message-only or real)
// window and forwards WM_WTSSESSION_CHANGE / WM_POWERBROADCAST.
//
// APIs:
//  * SHQueryUserNotificationState       fullscreen / lock-screen / presentation
//  * GetForegroundWindow + DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)
//    + MonitorFromWindow/GetMonitorInfo  -> geometric fullscreen/maximized check
//  * GetTopWindow/GW_HWNDNEXT z-order   -> occlusion of our wallpaper rect
//  * WTSRegisterSessionNotification     -> lock/unlock + RDP connect/disconnect
//  * RegisterPowerSettingNotification(GUID_CONSOLE_DISPLAY_STATE)
//  * RegisterPowerSettingNotification(GUID_POWER_SAVING_STATUS)
//  * RegisterPowerSettingNotification(GUID_ENERGY_SAVER_STATUS)   [24H2+, optional]
//  * GetSystemPowerStatus               -> AC/battery + SystemStatusFlag fallback
//  * PBT_APMSUSPEND / PBT_APMRESUMEAUTOMATIC broadcast
//  * optional SetWinEventHook(EVENT_SYSTEM_FOREGROUND) acceleration
#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/Geometry.h"
#include "power/ForegroundClassifier.h"
#include "power/OcclusionMath.h"
#include "power/PowerStateMachine.h"
#include "power/PowerTypes.h"

namespace wp::power {

struct OcclusionTarget {
    // Our wallpaper host window on the monitor, in physical pixels.  Empty rect
    // => occlusion unknown.
    RectI wallpaperRect;
    // Our own host HWND, always excluded from the occluder list.
    HWND wallpaperWindow = nullptr;
    // Additional windows to ignore (e.g. the boss-key overlay).
    std::vector<HWND> exclusions;
};

struct OcclusionInfo {
    bool known = false;
    float visibleFraction = 1.0f;
    int occluderCount = 0;
};

class PowerStateDetector {
public:
    struct RegistrationStatus {
        bool wtsSession = false;        // WTSRegisterSessionNotification
        bool displayState = false;      // GUID_CONSOLE_DISPLAY_STATE
        bool powerSavingStatus = false; // GUID_POWER_SAVING_STATUS
        bool energySaverStatus = false; // GUID_ENERGY_SAVER_STATUS (24H2, optional)
        std::string lastError;
    };

    struct Config {
        ForegroundClassifierConfig foreground;
        OcclusionThresholds occlusion;
    };

    PowerStateDetector();
    ~PowerStateDetector();
    PowerStateDetector(const PowerStateDetector&) = delete;
    PowerStateDetector& operator=(const PowerStateDetector&) = delete;

    // Registers notifications on `notifyWindow` (must have a message loop that
    // forwards the two messages above).  Returns false when the window is null.
    bool Initialize(HWND notifyWindow);
    void Shutdown();
    bool initialized() const;
    HWND notifyWindow() const;

    void SetConfig(const Config& config);
    Config config() const;

    // Samples all raw signals. When `target` is non-null the z-order occlusion
    // of the wallpaper rect is computed too (occlusionKnown=true).
    PowerSignals Poll(const OcclusionTarget* target = nullptr);

    // Z-order occlusion only (no other OS polling).
    OcclusionInfo ComputeOcclusion(const OcclusionTarget& target) const;

    // Poll + state machine update. `nowMs` must be monotonic (e.g. QPC/steady).
    PowerEvaluation Evaluate(int64_t nowMs, const OcclusionTarget* target = nullptr);
    PowerStateMachine& stateMachine() noexcept;
    const PowerStateMachine& stateMachine() const noexcept;

    // WndProc forwarding.
    void OnSessionChange(WPARAM wParam, LPARAM lParam);
    void OnPowerBroadcast(WPARAM wParam, LPARAM lParam);
    void OnPowerSettingChange(const POWERBROADCAST_SETTING& setting);

    void SetBossKeyActive(bool active);
    bool bossKeyActive() const;

    // Optional: post `message` to `window` on every foreground change.  The
    // polling interval remains the source of truth; this only lowers latency.
    bool InstallForegroundWatcher(HWND window, UINT message);
    void UninstallForegroundWatcher();

    RegistrationStatus registration() const;
    std::string Diagnostics() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wp::power
