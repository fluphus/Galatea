// Configuration model + a small, dependency-free INI-style loader.
//
// This bootstrap config only covers logging and desktop-host safety knobs.
// Scene/layout JSON (tiles, scale mode, game bindings) is owned by the layout
// module and will be loaded with nlohmann/json; it is intentionally NOT
// included here (single source of truth, no duplicate parser).
//
// File format (UTF-8, CRLF or LF):
//   # comment or ; comment
//   [log]
//   level=info            ; trace|debug|info|warn|error|critical|off
//   to_debugger=true
//   to_file=true
//   file_path=%LOCALAPPDATA%\Galatea\logs\host.log
//   [host]
//   force_transparent=auto ; auto|always|never
//   send_052c_timeout_ms=2500
//   verify_workerw_after_052c=true
//   swapchain_buffer_count=2 ; 2 (primary) or 3 (fallback)
//   try_frame_latency_waitable=true
//   allow_flip_sequential_fallback=true
//   zorder_check_interval_ms=1000
//   zorder_correction_backoff_max_ms=8000
//   monitor_index=-1      ; -1 = primary
//   restore_wallpaper=exit_only ; exit_only|never
//   use_dcomp=true
//   [capture]
//   pid=0                 ; capture top-level window of this process (0 = unset)
//   class=UnityWndClass   ; top-level window class
//   title=明日方舟         ; title substring
//   park_window=true      ; move target offscreen while capturing
//   tile=60,60,960,540    ; canvas tile x,y,w,h (repeat for multiple tiles)
//   tiles=0,0,640,360;640,0,640,360 ; semicolon list alternative
//   focus_hotkey=ctrl+alt+f10
//   boss_hotkey=ctrl+alt+f11
//   boss_image=          ; optional pre-blurred wallpaper for boss key
//   max_fps=60
//   tray=true
//   launch_exe=C:\Program Files\...\Launcher.exe
//   launch_args=
//   launch_timeout_ms=30000
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/error.h"
#include "common/log.h"

namespace wlp {

enum class ForceTransparentPolicy {
  Auto = 0,   // send 0x052C only when needed (build < 27XXX and no visible WorkerW)
  Always = 1, // always send 0x052C before attaching
  Never = 2,  // never send; rely on HDR/slideshow transparency (not recommended < 27XXX)
};
[[nodiscard]] const wchar_t* ToString(ForceTransparentPolicy policy) noexcept;
[[nodiscard]] std::optional<ForceTransparentPolicy> ParseForceTransparentPolicy(
    std::wstring_view text);

enum class RestoreWallpaperPolicy {
  ExitOnly = 0,  // SPI_SETDESKWALLPAPER only when the process is exiting (takeover mode)
  Never = 1,
};
[[nodiscard]] const wchar_t* ToString(RestoreWallpaperPolicy policy) noexcept;
[[nodiscard]] std::optional<RestoreWallpaperPolicy> ParseRestoreWallpaperPolicy(
    std::wstring_view text);

struct LogConfig {
  LogLevel level = LogLevel::Info;
  bool to_debugger = true;
  bool to_file = true;
  std::wstring file_path;
};

struct HostConfig {
  ForceTransparentPolicy force_transparent = ForceTransparentPolicy::Auto;
  uint32_t send_052c_timeout_ms = 2500;
  bool verify_workerw_after_052c = true;
  uint32_t swapchain_buffer_count = 2;
  bool try_frame_latency_waitable = true;
  bool allow_flip_sequential_fallback = true;
  uint32_t zorder_check_interval_ms = 1000;
  uint32_t zorder_correction_backoff_max_ms = 8000;
  int32_t monitor_index = -1;
  std::wstring monitor_id;  // optional stable monitor identifier (preferred over monitor_index)
  RestoreWallpaperPolicy restore_wallpaper = RestoreWallpaperPolicy::ExitOnly;
  bool use_dcomp = true;
};

struct CaptureTileConfig {
  int32_t x = 0;
  int32_t y = 0;
  int32_t width = 0;
  int32_t height = 0;

  // A negative origin is valid when some of the picture remains reachable.
  // Check sums before constructing Win32 RECTs, even for external layouts.
  constexpr bool valid() const {
    return width > 0 && height > 0 && x > -width && y > -height &&
           x <= INT32_MAX - width && y <= INT32_MAX - height;
  }
};

struct CaptureConfig {
  uint32_t pid = 0;
  std::wstring window_class;
  std::wstring window_title;
  bool park_window = false;
  int32_t park_margin_px = 0;
  std::vector<CaptureTileConfig> tiles;
  std::wstring focus_hotkey;
  std::wstring boss_hotkey;
  std::wstring boss_image;
  std::wstring interact_hotkey;
  std::wstring layout_hotkey;
  std::wstring layout_key;  // per-game layout file key (layout-<key>.ini)
  std::wstring interactive_align = L"restore";
  uint32_t max_fps = 0;
  bool tray = false;
  bool audio_duck = false;
  int audio_duck_volume = 15;  // 0..100 percent when ducked by external audio
  std::vector<std::wstring> audio_duck_ignore;  // extra exe basenames ignored by audio-duck
  bool mute_when_locked = true;
  bool mute_when_display_off = true;
  bool mute_when_suspended = true;
  bool eco = false;
  bool eco_qos = false;
  bool keepalive = true;
  bool interact_on_start = false;
  bool keyboard_passthrough = false;
  bool spoof_active = false;
  bool hide_taskbar = false;
  int game_volume = -1;  // -1 = don't touch; 0..100 = set game session volume
  std::wstring launch_exe;
  std::wstring launch_args;
  uint32_t launch_timeout_ms = 30000;

  [[nodiscard]] bool has_target() const noexcept {
    return pid != 0 || !window_class.empty() || !window_title.empty();
  }
};

struct AppConfig {
  LogConfig log;
  HostConfig host;
  CaptureConfig capture;
};

struct ConfigLoadResult {
  AppConfig config;
  std::vector<std::wstring> warnings;
};

// Pure: parses config text, never touches the filesystem.
[[nodiscard]] Result<ConfigLoadResult> ParseConfigText(std::wstring_view text);

// Reads an UTF-8 config file and expands environment variables in paths.
[[nodiscard]] Result<ConfigLoadResult> LoadConfigFile(const std::wstring& path);

// Default log path: %LOCALAPPDATA%\Galatea\logs\host.log
[[nodiscard]] std::wstring DefaultLogFilePath();

}  // namespace wlp
