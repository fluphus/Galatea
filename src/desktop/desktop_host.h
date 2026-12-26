// DesktopHost: orchestrates the raised-desktop wallpaper layer.
//
// Lifecycle:
//   Probe()  -> read-only topology observation (never mutates the desktop)
//   BuildPlan() -> pure plan for the current observation
//   Attach() -> requires explicit confirmation; optionally sends 0x052C,
//               creates the WS_CHILD host window below SHELLDLL_DefView,
//               then creates the D3D11 + DirectComposition canvas.
//   EnsureZOrder() -> 1 Hz z-order verification/correction (backoff on churn)
//   PollShellEvents() -> explorer restart / topology change / display change /
//                        unlock / wallpaper-theme change notifications
//   Rebind() -> re-probe + rebuild the layer after shell topology changes
//   Shutdown() -> remove the layer (does NOT touch the user wallpaper)
//   RestoreWallpaperOnExit() -> no-op for an independent desktop layer
//
// Threading: Probe()/BuildPlan() are read-only. Attach()/Rebind()/
// EnsureZOrder()/canvas calls must all happen on the composition thread (the
// thread that created the D3D11 device). One DesktopHost per process.
#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/error.h"
#include "desktop/topology.h"

namespace wlp::desktop {

class ComposeTarget;
class HostWindow;

enum class DesktopHostState {
  Idle = 0,
  Probed,
  Attached,
  Composing,
  Broken,
  Stopped,
};

[[nodiscard]] const wchar_t* ToString(DesktopHostState state) noexcept;

enum class ShellEventFlags : uint32_t {
  None = 0,
  ExplorerRestarted = 1u << 0,
  TopologyChanged = 1u << 1,
  DisplayChanged = 1u << 2,
  SessionUnlocked = 1u << 3,
  ThemeOrWallpaperChanged = 1u << 4,
  SessionLocked = 1u << 5,
  DisplayOff = 1u << 6,
  DisplayOn = 1u << 7,
  SystemSuspended = 1u << 8,
  SystemResumed = 1u << 9,
};

// Current session/display power state (not an event edge): the wallpaper layer
// must stop presenting while the session is locked, the console display is off
// or the system is suspending. Mirrors the Wallpaper Engine playback rules
// `locked/display sleep/suspend = stop` without touching
// the game process.
struct SessionPowerState {
  bool session_locked = false;
  bool display_off = false;
  bool system_suspended = false;

  [[nodiscard]] bool should_pause() const noexcept {
    return session_locked || display_off || system_suspended;
  }
};
[[nodiscard]] constexpr ShellEventFlags operator|(ShellEventFlags a, ShellEventFlags b) noexcept {
  return static_cast<ShellEventFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}
[[nodiscard]] constexpr ShellEventFlags operator&(ShellEventFlags a, ShellEventFlags b) noexcept {
  return static_cast<ShellEventFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}
constexpr ShellEventFlags& operator|=(ShellEventFlags& a, ShellEventFlags b) noexcept {
  a = a | b;
  return a;
}
[[nodiscard]] constexpr bool HasFlag(ShellEventFlags value, ShellEventFlags flag) noexcept {
  return (static_cast<uint32_t>(value) & static_cast<uint32_t>(flag)) != 0;
}

struct DesktopHostConfig {
  HostConfig host;        // from AppConfig
  RECT bounds_screen_px{}; // physical pixels; empty (all zero) -> monitor bounds
  bool use_window_region = false;  // SetWindowRgn(tile union) fallback / perf trim
};

struct DesktopHostStats {
  uint32_t attach_count = 0;
  uint32_t detach_count = 0;
  uint32_t force_transparent_sends = 0;
  uint32_t zorder_corrections = 0;
  uint32_t zorder_corrections_last_minute = 0;
  uint32_t rebind_count = 0;
  uint32_t rebind_failures = 0;
  uint32_t device_recoveries = 0;
  bool frame_latency_waitable_supported = false;
  std::wstring last_error;
};

class DesktopHost {
 public:
  DesktopHost();
  ~DesktopHost();

  DesktopHost(const DesktopHost&) = delete;
  DesktopHost& operator=(const DesktopHost&) = delete;
  DesktopHost(DesktopHost&&) = delete;
  DesktopHost& operator=(DesktopHost&&) = delete;

  // ---- read-only phase ----------------------------------------------------
  [[nodiscard]] Result<DesktopObservation> Probe();
  [[nodiscard]] const DesktopObservation& observation() const noexcept;
  [[nodiscard]] bool observation_valid() const noexcept;
  [[nodiscard]] HostPlan BuildPlan(const HostConfig& host_config) const;
  [[nodiscard]] const HostPlan& last_plan() const noexcept;

  // ---- mutation phase -----------------------------------------------------
  // Fails with E_ACCESSDENIED unless confirm_desktop_mutation is true. This is
  // the only method that may send 0x052C, reparent a window or create a DComp
  // target; the CLI requires two explicit flags to reach it.
  [[nodiscard]] Status Attach(const DesktopHostConfig& config, bool confirm_desktop_mutation);
  [[nodiscard]] Status Rebind();
  [[nodiscard]] Status ReconfigureDisplay();
  // Rebuilds D3D11/DComp/swapchain in place after DXGI_ERROR_DEVICE_REMOVED/RESET
  // without tearing down the Progman child HWND or shell event sink.
  [[nodiscard]] Status RecoverDevice();

  // 1 Hz tick from the UI/message loop. Only calls SetWindowPos when the
  // observed order is wrong; backs off when corrections exceed 5/minute.
  [[nodiscard]] Status EnsureZOrder(bool* corrected = nullptr, bool* backed_off = nullptr);

  // ---- canvas -------------------------------------------------------------
  [[nodiscard]] Status SetTiles(const std::vector<RECT>& tiles_window_px);
  [[nodiscard]] Status ClearCanvas(float r, float g, float b, float a);
  [[nodiscard]] Status PresentCanvas();
  [[nodiscard]] Status CommitVisuals();
  [[nodiscard]] Status ResizeCanvas(uint32_t width_px, uint32_t height_px);

  [[nodiscard]] ComposeTarget* compose_target() noexcept;
  [[nodiscard]] HostWindow* host_window() noexcept;
  [[nodiscard]] HWND host_hwnd() const noexcept;
  [[nodiscard]] RECT bounds_screen_px() const noexcept;

  // ---- shell events -------------------------------------------------------
  // Accumulated since the last call; clears the accumulator.
  [[nodiscard]] ShellEventFlags PollShellEvents();
  // Current lock/display-off/suspend state (updated by the event sink).
  [[nodiscard]] SessionPowerState session_power_state() const noexcept;
  [[nodiscard]] DesktopHostState state() const noexcept;
  [[nodiscard]] const DesktopHostStats& stats() const noexcept;
  [[nodiscard]] uint32_t suggested_zorder_timer_ms() const noexcept;

  // Exit-only wallpaper restore. Never call while the host is running:
  // SPI_SETDESKWALLPAPER recreates the shell WorkerW on raised desktops.
  // Currently a no-op unless takeover mode is marked active by a future module.
  [[nodiscard]] Status RestoreWallpaperOnExit();
  void MarkTakeoverWallpaperActive(bool active) noexcept;

  // Removes the layer, unhooks events, releases D3D/DComp. No wallpaper change.
  void Shutdown() noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace wlp::desktop
