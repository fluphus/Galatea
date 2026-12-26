#include "app/host_cli.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

#include "common/format.h"
#include "common/win32_util.h"

namespace wlp::app {

namespace {

using wlp::win32::ConsoleWriteLine;

const wchar_t kUsage[] =
    LR"(Galatea desktop host - C++20 / D3D11 / DirectComposition

Usage: GalateaHost <command> [options]

Commands (read-only unless stated otherwise):
  probe        Print the desktop topology observation (no mutation)
  plan         Print the raised-desktop host plan (no mutation)
  host         Attach the host layer and run the message loop
               REQUIRES: --apply --confirm-desktop-mutation
  selftest     Run pure-CPU self tests (no window, no desktop access)
  help         Show this help
  version      Show version/build information

Options:
  --config <path>                 INI-style bootstrap config (default:
                                  %LOCALAPPDATA%\Galatea\config.ini)
  --log-level <level>             trace|debug|info|warn|error|critical|off
  --no-log-file                   Disable the file logger (debugger output only)
  --apply                         Allow desktop mutation (host command only)
  --confirm-desktop-mutation      Second explicit confirmation (host only)
  --frames <n>                    Max presented frames (smoke test or capture mode)
                                  (still requires --apply --confirm-desktop-mutation)
  --force-transparent <mode>      auto|always|never (0x052C policy override)
  --timeout-ms <n>                0x052C SendMessageTimeout budget (default 2500)
  --monitor <index>               -1 = primary monitor (default), >=0 = sorted index
  --monitor-id <id>               Stable monitor device/interface ID (preferred over index)
  --capture-hwnd <hex>            Capture this top-level window with WGC
  --capture-pid <pid>             Capture a visible top-level window of this process
  --capture-created <filetime>    Require this process creation time in decimal
  --capture-class <name>          Capture a visible top-level window of this class
  --capture-title <substring>     Capture a visible top-level window with this title
  --park-window                   Move the capture target offscreen while running,
                                  restore its original position on exit.
                                  HIGH-INTEGRITY GAMES (ACE): run GalateaHost as
                                  Administrator, otherwise UIPI blocks SetWindowPos.
  --park-margin <px>              Leave this many pixels of the target visible at the
                                  parking edge (1 = keep DWM composition alive; 0 = fully
                                  offscreen). Useful if a game captures black when offscreen.
  --tile <x,y,w,h>                Tile in physical pixels with signed origin. Repeat for
                                  multiple tiles (default: a smaller unoccupied corner)
  --focus-hotkey <combo>          Global hotkey to open the regular game window
                                  for native input, e.g. ctrl+alt+f10. Press again
                                  to re-park and resume the wallpaper
  --boss-hotkey <combo>           Globally hide managed wallpapers, games and the
                                  control panel and mute the games. Keyboard,
                                  configured mouse buttons and wheel are supported.
  --validate-hotkey <combo>       Validate a boss-key hotkey spec with the same syntax
                                  as --boss-hotkey and exit: 0 = accepted, 2 = invalid.
                                  Runs before logger/config/desktop initialization.
  --interact-hotkey <combo>       Toggle mouse routing on visible wallpaper tiles
  --no-global-passthrough         Start with game mouse routing disabled
  --keyboard-passthrough          Forward keyboard input while cursor hovers exposed game
  --input-profile <type>          Normal host, generic targets only (client|client-hover|unity)
  --layout-key <name>             Per-game layout file key: loads/saves layout-<name>.ini;
                                  lets the GUI keep separate layouts for each game
  --layout-hotkey <combo>         Toggle layout editing. Drag to move or drag an
                                  edge/corner to resize. Alt+drag also works without
                                  enabling layout editing; completed edits are saved
  --max-fps <n>                   Cap our render/present rate (0=uncapped); the game
                                  keeps rendering at its own rate. e.g. 60
  --audio-duck                    WASAPI audio ducking: lower the game session volume
                                  when another app is playing audio (ignores Wallpaper
                                  Engine and other Galatea games); mute while boss/locked
  --eco                           Occlusion-aware eco: when every wallpaper tile is
                                  fully covered by other windows, hide the host layer
                                  and stop our rendering (game keeps running); resume
                                  when uncovered
  --eco-qos                       Optional: while eco is active, lower OUR host process to
                                  IDLE priority and enable Windows EcoQoS execution-speed
                                  throttling; restore on resume. The game process is
                                  never touched.
  --duration-ms <n>               Run for a fixed duration then stop (100..3600000);
                                  useful for long-run/performance tests
  --hide-taskbar                  Remove the game window from the taskbar while the
                                  host owns it (WS_EX_TOOLWINDOW), restore on exit
  --borderless                    Use a borderless capture window at its existing
                                  client size when parking
  --window-fullscreen             Keep the game at the selected monitor's resolution
                                  in the wallpaper and regular window modes
  --remember-position             Remember the regular game window's position
  --game-volume <0..100>          Set the game audio session volume (not endpoint)
  --tray                          Show a tray icon with Pause/Resume, Boss mode, Exit
  --launch-exe <path>             Launch this executable before resolving the capture
                                  target (e.g. game launcher); target class/title/pid
                                  still determines which window to capture
  --launch-args <args>            Arguments for --launch-exe
  --launch-timeout-ms <n>         Wait budget for the target window (default 30000)

Deprecated compatibility options (accepted without effect):
  --no-keepalive, --background-focus, --interact-on-start, --spoof-active,
  --interactive-align <restore|tile>, --boss-image <path>

Safety notes:
  * `host` creates a WS_CHILD window under Progman and a DComp target; it may
    send the undocumented 0x052C shell message. Do not run it on a shared
    desktop / CI machine.
  * The user static wallpaper is restored only from the exit path
    (RestoreWallpaperOnExit); raised desktops rebuild WorkerW on
    SPI_SETDESKWALLPAPER, so this is never done while running.
)";

}  // namespace

void PrintHostUsage() { ConsoleWriteLine(kUsage); }

void PrintHostVersion(std::string_view version, std::string_view build_config) {
  ConsoleWriteLine(Format(L"GalateaHost {} (build: {})", win32::Utf8ToWide(version),
                          win32::Utf8ToWide(build_config)));
  const win32::VersionInfo os_version = win32::GetOsVersion();
  ConsoleWriteLine(Format(L"OS: Windows {}.{} build {} (RtlGetVersion)", os_version.major,
                          os_version.minor, os_version.build));
#if defined(_MSC_VER)
  ConsoleWriteLine(Format(L"Compiler: MSVC {}", _MSC_VER));
#endif
  ConsoleWriteLine(L"Target: x64 / C++20 / D3D11 / DirectComposition");
}

bool ParseCliU32(std::wstring_view text, uint32_t* value) {
  if (text.empty() || text.size() > 10) return false;
  uint64_t parsed = 0;
  for (const wchar_t ch : text) {
    if (ch < L'0' || ch > L'9') return false;
    parsed = parsed * 10 + static_cast<uint64_t>(ch - L'0');
    if (parsed > 0xFFFFFFFFull) return false;
  }
  *value = static_cast<uint32_t>(parsed);
  return true;
}

bool ParseCliI32(std::wstring_view text, int32_t* value) {
  bool negative = false;
  if (!text.empty() && text.front() == L'-') {
    negative = true;
    text.remove_prefix(1);
  }
  uint32_t magnitude = 0;
  if (!ParseCliU32(text, &magnitude) || magnitude > 0x7FFFFFFFu) return false;
  *value = negative ? -static_cast<int32_t>(magnitude) : static_cast<int32_t>(magnitude);
  return true;
}

bool ParseCliCreationTime(std::wstring_view text, uint64_t* value) {
  if (text.empty() || text.size() > 20) return false;
  uint64_t result = 0;
  for (const wchar_t ch : text) {
    if (ch < L'0' || ch > L'9') return false;
    const auto digit = static_cast<uint64_t>(ch - L'0');
    if (result > (std::numeric_limits<uint64_t>::max() - digit) / 10) return false;
    result = result * 10 + digit;
  }
  if (result == 0) return false;
  *value = result;
  return true;
}

bool ParseHostArgs(int argc, wchar_t** argv, HostCliOptions* options, bool allow_input_profile) {
  auto set_error = [options](std::wstring message) {
    options->error = std::move(message);
    return false;
  };
  if (argc <= 1) {
    options->help_requested = true;
    return true;
  }
  for (int i = 1; i < argc; ++i) {
    const std::wstring_view arg = argv[i];
    std::wstring value;
    auto take_value = [&](std::wstring_view option_name) -> bool {
      if (i + 1 >= argc) {
        options->error = Format(L"option {} requires a value", option_name);
        return false;
      }
      value = argv[++i];
      return true;
    };

    if (arg == L"-h" || arg == L"--help" || arg == L"help") {
      options->help_requested = true;
    } else if (arg == L"--version" || arg == L"-V" || arg == L"version") {
      options->version_requested = true;
    } else if (arg == L"probe" || arg == L"plan" || arg == L"host" || arg == L"selftest") {
      if (options->command != HostCommand::None) {
        return set_error(Format(L"multiple commands given ('{}' and extra '{}')",
                                static_cast<int>(options->command), arg));
      }
      options->command = (arg == L"probe")  ? HostCommand::Probe
                         : (arg == L"plan") ? HostCommand::Plan
                         : (arg == L"host") ? HostCommand::Host
                                            : HostCommand::Selftest;
    } else if (arg == L"--config") {
      if (!take_value(arg)) return false;
      options->config_path = value;
      options->config_path_explicit = true;
    } else if (arg == L"--log-level") {
      if (!take_value(arg)) return false;
      const std::optional<LogLevel> level = ParseLogLevel(value);
      if (!level.has_value()) return set_error(Format(L"invalid --log-level '{}'", value));
      options->log_level = *level;
    } else if (arg == L"--no-log-file") {
      options->no_log_file = true;
    } else if (arg == L"--apply") {
      options->apply = true;
    } else if (arg == L"--confirm-desktop-mutation") {
      options->confirm_desktop_mutation = true;
    } else if (arg == L"--frames") {
      if (!take_value(arg)) return false;
      uint32_t frames = 0;
      if (!ParseCliU32(value, &frames) || frames > 100000) {
        return set_error(Format(L"invalid --frames '{}'", value));
      }
      options->max_frames = frames;
    } else if (arg == L"--force-transparent") {
      if (!take_value(arg)) return false;
      const std::optional<ForceTransparentPolicy> policy = ParseForceTransparentPolicy(value);
      if (!policy.has_value()) {
        return set_error(Format(L"invalid --force-transparent '{}'", value));
      }
      options->force_transparent = *policy;
    } else if (arg == L"--timeout-ms") {
      if (!take_value(arg)) return false;
      uint32_t timeout = 0;
      if (!ParseCliU32(value, &timeout) || timeout < 100 || timeout > 60000) {
        return set_error(Format(L"invalid --timeout-ms '{}'", value));
      }
      options->send_052c_timeout_ms = timeout;
    } else if (arg == L"--monitor") {
      if (!take_value(arg)) return false;
      int32_t monitor = -1;
      if (!ParseCliI32(value, &monitor) || monitor < -1 || monitor > 15) {
        return set_error(Format(L"invalid --monitor '{}'", value));
      }
      options->monitor_index = monitor;
    } else if (arg == L"--monitor-id") {
      if (!take_value(arg)) return false;
      options->monitor_id = value;
    } else if (arg == L"--capture-hwnd") {
      if (!take_value(arg)) return false;
      wchar_t* end = nullptr;
      const unsigned long long parsed = ::wcstoull(value.c_str(), &end, 0);
      if (end == value.c_str() || *end != L'\0' || parsed == 0) {
        return set_error(Format(L"invalid --capture-hwnd '{}'", value));
      }
      options->capture_hwnd = static_cast<uintptr_t>(parsed);
    } else if (arg == L"--capture-pid") {
      if (!take_value(arg)) return false;
      uint32_t pid = 0;
      if (!ParseCliU32(value, &pid) || pid == 0) {
        return set_error(Format(L"invalid --capture-pid '{}'", value));
      }
      options->capture_pid = pid;
    } else if (arg == L"--capture-created") {
      if (!take_value(arg)) return false;
      uint64_t created = 0;
      if (!ParseCliCreationTime(value, &created)) {
        return set_error(Format(L"invalid --capture-created '{}'", value));
      }
      options->capture_created = created;
    } else if (arg == L"--capture-class") {
      if (!take_value(arg)) return false;
      options->capture_class = value;
    } else if (arg == L"--capture-title") {
      if (!take_value(arg)) return false;
      options->capture_title = value;
    } else if (arg == L"--park-window") {
      options->park_window = true;
    } else if (arg == L"--park-margin") {
      if (!take_value(arg)) return false;
      int32_t margin = 0;
      if (!ParseCliI32(value, &margin) || margin < 0 || margin > 2000) {
        return set_error(Format(L"invalid --park-margin '{}'", value));
      }
      options->park_margin_px = margin;
    } else if (arg == L"--tile") {
      if (!take_value(arg)) return false;
      int left = 0, top = 0, width = 0, height = 0;
      if (::swscanf_s(value.c_str(), L"%d,%d,%d,%d", &left, &top, &width, &height) != 4 ||
          !CaptureTileConfig{left, top, width, height}.valid()) {
        return set_error(Format(L"invalid --tile '{}' (expected x,y,w,h)", value));
      }
      options->capture_tiles.push_back(RECT{left, top, left + width, top + height});
    } else if (allow_input_profile && arg == L"--input-profile") {
      if (!take_value(arg)) return false;
      options->input_profile = ParseInputProfile(value);
      if (options->input_profile == InputProfile::Automatic) {
        return set_error(L"invalid --input-profile (client|client-hover|unity)");
      }
    } else if (arg == L"--layout-key") {
      if (!take_value(arg)) return false;
      options->layout_key = value;
    } else if (arg == L"--focus-hotkey") {
      if (!take_value(arg)) return false;
      options->focus_hotkey = value;
    } else if (arg == L"--interactive-align") {
      if (!take_value(arg)) return false;
      if (value != L"restore" && value != L"tile") {
        return set_error(Format(L"invalid --interactive-align '{}' (restore|tile)", value));
      }
      options->legacy_options = true;
    } else if (arg == L"--boss-hotkey") {
      if (!take_value(arg)) return false;
      options->boss_hotkey = value;
    } else if (arg == L"--validate-hotkey") {
      if (!take_value(arg)) return false;
      options->validate_hotkey = value;
    } else if (arg == L"--boss-image") {
      if (!take_value(arg)) return false;
      options->legacy_options = true;
    } else if (arg == L"--interact-hotkey") {
      if (!take_value(arg)) return false;
      options->interact_hotkey = value;
    } else if (arg == L"--layout-hotkey") {
      if (!take_value(arg)) return false;
      options->layout_hotkey = value;
    } else if (arg == L"--max-fps") {
      if (!take_value(arg)) return false;
      uint32_t fps = 0;
      if (!ParseCliU32(value, &fps) || fps > 240) {
        return set_error(Format(L"invalid --max-fps '{}'", value));
      }
      options->max_fps = fps;
    } else if (arg == L"--audio-duck") {
      options->audio_duck = true;
    } else if (arg == L"--eco") {
      options->eco = true;
    } else if (arg == L"--eco-qos") {
      options->eco_qos = true;
    } else if (arg == L"--duration-ms") {
      if (!take_value(arg)) return false;
      uint32_t duration = 0;
      if (!ParseCliU32(value, &duration) || duration < 100 || duration > 3600000) {
        return set_error(Format(L"invalid --duration-ms '{}'", value));
      }
      options->duration_ms = duration;
    } else if (arg == L"--no-keepalive" || arg == L"--background-focus" ||
               arg == L"--interact-on-start" || arg == L"--spoof-active") {
      options->legacy_options = true;
    } else if (arg == L"--hide-taskbar") {
      options->hide_taskbar = true;
    } else if (arg == L"--borderless") {
      options->borderless = true;
    } else if (arg == L"--window-fullscreen") {
      options->window_fullscreen = true;
    } else if (arg == L"--remember-position") {
      options->remember_position = true;
    } else if (arg == L"--start-muted") {
      options->start_muted = true;
    } else if (arg == L"--no-global-passthrough") {
      options->no_global_passthrough = true;
    } else if (arg == L"--keyboard-passthrough") {
      options->keyboard_passthrough = true;
    } else if (arg == L"--game-volume") {
      if (!take_value(arg)) return false;
      uint32_t volume = 0;
      if (!ParseCliU32(value, &volume) || volume > 100) {
        return set_error(Format(L"invalid --game-volume '{}' (0..100)", value));
      }
      options->game_volume = static_cast<int>(volume);
    } else if (arg == L"--tray") {
      options->tray = true;
    } else if (arg == L"--launch-exe") {
      if (!take_value(arg)) return false;
      options->launch_exe = value;
    } else if (arg == L"--launch-args") {
      if (!take_value(arg)) return false;
      options->launch_args = value;
    } else if (arg == L"--launch-timeout-ms") {
      if (!take_value(arg)) return false;
      uint32_t timeout = 0;
      if (!ParseCliU32(value, &timeout) || timeout < 1000 || timeout > 300000) {
        return set_error(Format(L"invalid --launch-timeout-ms '{}'", value));
      }
      options->launch_timeout_ms = timeout;
    } else {
      return set_error(Format(L"unknown argument '{}' (try --help)", arg));
    }
  }
  if (options->help_requested && options->command == HostCommand::None) {
    options->command = HostCommand::Help;
  }
  return true;
}

void ApplyCaptureConfigDefaults(const AppConfig& config, HostCliOptions* options) {
  if (options == nullptr) return;
  const CaptureConfig& capture = config.capture;
  if (!options->capture_requested()) {
    if (capture.pid != 0) options->capture_pid = capture.pid;
    if (!capture.window_class.empty()) options->capture_class = capture.window_class;
    if (!capture.window_title.empty()) options->capture_title = capture.window_title;
  }
  if (options->monitor_id.empty()) options->monitor_id = config.host.monitor_id;
  if (!options->park_window) options->park_window = capture.park_window;
  if (options->park_margin_px == 0) options->park_margin_px = capture.park_margin_px;
  if (options->capture_tiles.empty()) {
    for (const CaptureTileConfig& tile : capture.tiles) {
      options->capture_tiles.push_back(
          RECT{tile.x, tile.y, tile.x + tile.width, tile.y + tile.height});
    }
  }
  if (options->focus_hotkey.empty()) options->focus_hotkey = capture.focus_hotkey;
  if (options->boss_hotkey.empty()) options->boss_hotkey = capture.boss_hotkey;
  if (options->interact_hotkey.empty()) options->interact_hotkey = capture.interact_hotkey;
  if (options->layout_hotkey.empty()) options->layout_hotkey = capture.layout_hotkey;
  if (options->layout_key.empty()) options->layout_key = capture.layout_key;
  if (options->max_fps == 0) options->max_fps = capture.max_fps;
  if (!options->audio_duck) options->audio_duck = capture.audio_duck;
  options->audio_duck_volume = capture.audio_duck_volume;
  options->audio_duck_ignore = capture.audio_duck_ignore;
  options->mute_when_locked = capture.mute_when_locked;
  options->mute_when_display_off = capture.mute_when_display_off;
  options->mute_when_suspended = capture.mute_when_suspended;
  if (!options->eco) options->eco = capture.eco;
  if (!options->eco_qos) options->eco_qos = capture.eco_qos;
  if (!options->hide_taskbar) options->hide_taskbar = capture.hide_taskbar;
  if (!options->keyboard_passthrough) options->keyboard_passthrough = capture.keyboard_passthrough;
  if (options->game_volume < 0) options->game_volume = capture.game_volume;
  if (!options->tray) options->tray = capture.tray;
  if (options->launch_exe.empty()) options->launch_exe = capture.launch_exe;
  if (options->launch_args.empty()) options->launch_args = capture.launch_args;
  if (options->launch_timeout_ms == 30000) {
    options->launch_timeout_ms = capture.launch_timeout_ms;
  }
}

}  // namespace wlp::app
