// Command-line model, usage text, argument parsing, and config merging for GalateaHost.
#pragma once

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "app/game_catalog.h"
#include "common/config.h"
#include "common/log.h"

namespace wlp::app {

enum class HostCommand { None = 0, Help, Version, Probe, Plan, Host, Selftest };

struct HostCliOptions {
  HostCommand command = HostCommand::None;
  bool help_requested = false;
  bool version_requested = false;
  std::wstring config_path;
  bool config_path_explicit = false;
  std::optional<LogLevel> log_level;
  bool no_log_file = false;
  bool apply = false;
  bool confirm_desktop_mutation = false;
  uint32_t max_frames = 0;
  std::optional<ForceTransparentPolicy> force_transparent;
  std::optional<uint32_t> send_052c_timeout_ms;
  std::optional<int32_t> monitor_index;
  std::wstring monitor_id;
  std::optional<uintptr_t> capture_hwnd;
  std::optional<uint32_t> capture_pid;
  std::optional<uint64_t> capture_created;
  std::wstring capture_class;
  std::wstring capture_title;
  bool park_window = false;
  int32_t park_margin_px = 0;
  std::vector<RECT> capture_tiles;
  bool legacy_saved_tiles = false;
  std::wstring focus_hotkey;
  std::wstring boss_hotkey;
  std::optional<std::wstring> validate_hotkey;
  std::wstring interact_hotkey;
  std::wstring layout_hotkey;
  std::wstring layout_key;
  InputProfile input_profile = InputProfile::Automatic;
  uint32_t max_fps = 0;
  bool audio_duck = false;
  int audio_duck_volume = 15;
  std::vector<std::wstring> audio_duck_ignore;
  bool mute_when_locked = true;
  bool mute_when_display_off = true;
  bool mute_when_suspended = true;
  bool eco = false;
  bool eco_qos = false;
  bool legacy_options = false;
  bool hide_taskbar = false;
  bool borderless = false;
  bool window_fullscreen = false;
  bool remember_position = false;
  bool start_muted = false;
  bool no_global_passthrough = false;
  bool keyboard_passthrough = false;
  int game_volume = -1;
  uint32_t duration_ms = 0;
  bool tray = false;
  std::wstring launch_exe;
  std::wstring launch_args;
  uint32_t launch_timeout_ms = 30000;
  std::wstring error;

  [[nodiscard]] bool capture_requested() const noexcept {
    return capture_hwnd.has_value() || capture_pid.has_value() || !capture_class.empty() ||
           !capture_title.empty();
  }
};

void PrintHostUsage();
void PrintHostVersion(std::string_view version, std::string_view build_config);

bool ParseCliU32(std::wstring_view text, uint32_t* value);
bool ParseCliI32(std::wstring_view text, int32_t* value);
bool ParseCliCreationTime(std::wstring_view text, uint64_t* value);

bool ParseHostArgs(int argc, wchar_t** argv, HostCliOptions* options,
                   bool allow_input_profile = true);

void ApplyCaptureConfigDefaults(const AppConfig& config, HostCliOptions* options);

}  // namespace wlp::app
