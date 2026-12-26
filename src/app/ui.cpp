// Native Direct2D panel and tray for Galatea.
// USER32 still owns input, focus, accessibility, IME and desktop integration.
//
// Hardening in this file (task-8):
//   * single instance (Local\WlpUiSingleInstance mutex) so there is only one
//     notification icon; a second launch activates the existing panel
//     (respecting an active boss mode) and exits;
//   * Explorer restart recovery via the registered "TaskbarCreated" message,
//     with a retried/observable Shell_NotifyIcon state;
//   * boss-mode aware tray handling driven by the host's WM_APP+10 posts;
//   * hotkey preflight and per-host controls that signal fixed actions without
//     injecting any system input.
//
// A couple of hidden command-line helpers exist only
// to make the behaviour testable without any foreground window:
//   --hidden                 start the panel hidden (tray only)
//   --hidden --startup       Windows Run entry for a registered copy of the panel
//   --validate-hotkey <spec> run the same preflight headlessly, exit code:
//                            0 ok, 1 syntax error, 2 occupied, 3 dangerous-but-saveable
//   --query-tray             query the tray icon of a running panel:
//                            0 present, 1 absent, 2 no panel running
//   --quit                   ask a running panel to shut down cleanly
//   --autostart-enable/disable/query   manage the HKCU Run entry headlessly
//   --ini-migrate            rewrite profile/settings INI files as UTF-8 (legacy ANSI accepted)
#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <shobjidl.h>
#include <wrl/client.h>
#include <shellapi.h>
#include <shlobj.h>
#include <objbase.h>
#include <combaseapi.h>
#include <tlhelp32.h>

#include <algorithm>
#include <charconv>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>
#include <utility>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "audio/AudioSessionController.h"
#include "app/admin_request.h"
#include "app/art/app_icon.h"
#include "app/game_library.h"
#include "app/hotkey_spec.h"
#include "app/host_controls.h"
#include "app/layout_store.h"
#include "app/managed_files.h"
#include "app/ui_autostart.h"
#include "app/ui_hotkeys.h"
#include "app/ui_pin.h"
#include "app/ui_control_state.h"
#include "app/ui_scene.h"
#include "app/ui_map.h"
#include "app/picture_layout.h"
#include "app/panel_payload.h"
#include "common/ini_document.h"
#include "common/win32_raii.h"
#include "common/win32_util.h"
#include "pipeline/area_downscale.h"
#include <cmath>

namespace {

using wlp::FindIniSection;
using wlp::IniGetValue;
using wlp::IniKeyValue;
using wlp::IniSection;
using wlp::LoadIniDocument;
using wlp::LowerAscii;
using wlp::ReadIni;
using wlp::SaveIniDocument;
using wlp::SetIniValue;
using wlp::TrimIni;
using wlp::WriteIni;
using wlp::app::AutomaticTakeovers;
using wlp::app::CanonicalHotkey;
using wlp::app::CheckHotkey;
using wlp::app::CommandLineArguments;
using wlp::app::EqualNoCase;
using wlp::app::ExecutableMatches;
using wlp::app::FriendlyKey;
using wlp::app::GameActions;
using wlp::app::GameDiscoverySchedule;
using wlp::app::GetArgumentValue;
using wlp::app::HasArgument;
using wlp::app::HostAction;
using wlp::app::HostHotkeyEntryStatus;
using wlp::app::HostHotkeyEntryStatusText;
using wlp::app::HostHotkeyStatusSnapshot;
using wlp::app::HotkeyCheck;
using wlp::app::HotkeyModifiers;
using wlp::app::HotkeyResult;
using wlp::app::HotkeyResultName;
using wlp::app::Installation;
using wlp::app::InstallSource;
using wlp::app::IsAutostartEnabled;
using wlp::app::IsDangerousHotkey;
using wlp::app::IsGameExecutable;
using wlp::app::IsUsableHotkey;
using wlp::app::kDefaultBossHotkey;
using wlp::app::KeyboardKeyToken;
using wlp::app::LayoutSaveStatus;
using wlp::app::PackImport;
using wlp::app::ProbeHotkey;
using wlp::app::ResolveStartupMode;
using wlp::app::SetAutostartEnabled;
using wlp::app::StartupLaunches;
using wlp::app::StartupMode;
using wlp::app::WindowIdentity;
using HotkeyKind = wlp::app::InputHotkeyKind;
using ParsedHotkey = wlp::app::InputHotkey;
using Profile = wlp::app::GameProfile;
using namespace wlp::app::ui;

constexpr wchar_t kWindowClass[] = L"WlpNativeControlPanel";
constexpr wchar_t kWindowTitle[] = L"Galatea";
constexpr wchar_t kSingleInstanceMutex[] = L"Local\\WlpUiSingleInstance";
constexpr wchar_t kActivateMessageName[] = L"WlpUiActivatePanel";
constexpr wchar_t kQuitMessageName[] = L"WlpUiQuitRequest";
constexpr wchar_t kTaskbarCreatedMessageName[] = L"TaskbarCreated";
constexpr UINT kTrayMessage = WM_APP + 1;
constexpr UINT kStartConfiguredGames = WM_APP + 2;
constexpr UINT kStatusTimer = 3;
constexpr UINT kTweenTimer = 4;
constexpr UINT kLiveTimer = 5;
constexpr UINT kVolumeTimer = 6;
constexpr UINT kPlacementTimer = 7;
constexpr UINT kHostExitTimer = 8;
constexpr UINT kInstallTimer = 9;
constexpr UINT kAdminTaskTimer = 10;
constexpr UINT kPanelSubclass = 1;
constexpr UINT kApplyFocus = WM_APP + 4;
constexpr UINT kRefreshTimerId = 1;
constexpr UINT kRefreshIntervalMs = 3000;
constexpr UINT kTrayRetryTimerId = 2;
constexpr UINT kUiBossMessage = WM_APP + 10;
constexpr UINT kTrayIconId = 1;
constexpr UINT kMaxTrayRetries = 8;
constexpr UINT kTrayRetryIntervalMs = 2000;

struct GameWindow {
  HWND hwnd = nullptr;
  DWORD pid = 0;
  DWORD thread_id = 0;
  std::uint64_t process_created = 0;
  std::wstring exe;
  std::wstring title;
  std::wstring window_class;
  int profile = -1;

  WindowIdentity identity() const {
    return {reinterpret_cast<std::uintptr_t>(hwnd), thread_id, {pid, process_created}};
  }

  bool operator==(const GameWindow&) const = default;
};

struct AppState {
  Page last_game_page = Page::Home;
  HINSTANCE instance = nullptr;
  HWND window = nullptr;
  HWND games = nullptr;
  HWND monitor = nullptr;
  std::wstring status_text;
  HWND hide_taskbar = nullptr;
  HWND audio_duck = nullptr;
  HWND eco = nullptr;
  HWND borderless_check = nullptr;
  HWND fullscreen_check = nullptr;
  HWND auto_attach_check = nullptr;
  HWND mute_check = nullptr;
  HWND auto_launch_check = nullptr;
  HWND remember_position_check = nullptr;
  HWND interactive_check = nullptr;
  HWND keyboard_check = nullptr;
  HWND boss_hotkey_edit = nullptr;
  HWND layout_hotkey_edit = nullptr;
  HWND focus_hotkey_edit = nullptr;
  HWND interact_hotkey_edit = nullptr;
  HWND pin_hotkey_edit = nullptr, pin_all_hotkey_edit = nullptr;
  std::wstring pin_hotkey = L"ctrl+alt+f8", pin_all_hotkey = L"ctrl+alt+f7";
  HWND pause_keyboard_hotkey_edit = nullptr;
  std::wstring pause_keyboard_hotkey = wlp::app::kDefaultPauseKeyboardHotkey;
  std::array<LPARAM, 3> panel_bindings{};
  ULONGLONG next_panel_key_retry = 0;
  bool panel_keys_active = false;
  bool raised_for_pins = false;
  std::wstring boss_hotkey = kDefaultBossHotkey;
  std::wstring focus_hotkey = L"ctrl+alt+f10";
  std::wstring interact_hotkey = L"ctrl+alt+f12";
  std::wstring layout_hotkey = L"ctrl+alt+f9";
  bool option_hide_taskbar = true;
  bool option_audio_duck = false;
  bool option_eco = false;
  std::wstring settings_path;
  wlp::app::GameLibrary library;
  std::vector<GameWindow> games_list;
  // Settings can change before a new host has created its control events.
  // Keep only the most recent request for each independent setting.
  struct PendingControls {
    std::optional<HostAction> mouse, keyboard;
    bool reload_hotkeys = false;

    void Set(HostAction action) {
      if (action == HostAction::ReloadHotkeys)
        reload_hotkeys = true;
      else if (action == HostAction::DisableKeyboard || action == HostAction::EnableKeyboard)
        keyboard = action;
      else
        mouse = action;
    }
  };
  struct HostEntry {
    HANDLE process = nullptr;
    DWORD pid = 0;
    WindowIdentity game;
    bool controls_ready = false;
    ULONGLONG restore_until = 0;
    bool stop_sent = false;
    std::wstring layout_key;
    PendingControls pending;
  };
  std::map<HWND, HostEntry> hosts;
  // Keep a retry affordance even if the tray was hidden at the time of exit.
  std::set<WindowIdentity> interrupted;
  bool auto_takeover = false;
  AutomaticTakeovers takeovers;
  StartupLaunches startup_launches;
  bool startup_pending = false;
  GameDiscoverySchedule discovery;
  struct LibraryScan {
    std::future<std::vector<Installation>> result;
    std::jthread thread;
    bool pending = false;
    bool report = false;
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
    bool enabled = false;
#else
    bool enabled = true;
#endif
  } scan;
  LayoutSaveStatus layout_status;
  std::optional<std::pair<WindowIdentity, DWORD>> shown_layout_status;
  std::optional<GameActions> selected_actions;
  std::filesystem::path data_directory;
  HANDLE managed_changes = INVALID_HANDLE_VALUE;
  ULONGLONG next_managed_scan = 0;
  struct PendingAdminHost {
    GameWindow game;
    ULONGLONG started = 0;
    bool allow_uac = false;
    bool cancelled = false;
    std::wstring layout_key;
    PendingControls pending;
  };
  std::optional<PendingAdminHost> pending_admin;
  wlp::win32::UniqueHandle admin_task_process;
  bool removing_admin_task = false;
  std::unique_ptr<wp::audio::AudioSessionController> audio;
  bool audio_initialized = false;
  bool tray_ready = false;
  bool tray_initialized = false;
  bool boss_hidden = false;
  bool visible_before_boss = false;
  bool closing = false;
  UINT tray_retry_count = 0;
  DWORD tray_last_error = 0;
  std::map<DWORD, HostHotkeyStatusSnapshot> host_hotkey_status;
  NOTIFYICONDATAW tray{};
  std::wstring profile_path;
  UINT dpi = 96;
  HFONT panel_font = nullptr;
  Scene scene;
  PanelView view;
  HBRUSH field_brush = nullptr;
  HBRUSH edit_brush = nullptr;
  HWND tooltip = nullptr;
  wlp::app::ApplicationIcon window_icon;
  wlp::app::ApplicationIcon tray_icon;
  bool dirty = true;
  RECT damage{};
  bool rendering = false;
  bool keyboard_focus = false;
  bool animations = true;
  bool suspended = false;
  int dragging_volume = 0;
  int mixer_wheel_delta = 0;
  std::map<wlp::app::ProcessIdentity, int> session_volumes;
  std::map<wlp::app::ProcessIdentity, int> unmuted_volumes;
  bool ready = false;
  std::array<std::wstring, kControlCount> tips{};
  std::vector<std::wstring> screens;
  std::vector<std::wstring> screen_ids;
  ULONGLONG tween_start = 0;
  ULONGLONG live_burst_until = 0;
  std::uint64_t saved_layout_time = 0;
  std::wstring saved_layout_key;
  LiveSnapshot saved_layout;
  std::optional<std::pair<GameWindow, int>> pending_volume;
  std::map<int, ULONGLONG> launching;
  struct Placement {
    WindowIdentity game;
    DWORD host_pid;
    HWND layer;
    LiveSnapshot original;
    MapDrag start;
    bool drag;
  };
  std::optional<Placement> placement;
  std::optional<std::pair<WindowIdentity, RECT>> waiting_for_tile;
  PanelViewport viewport;
  std::optional<std::pair<int, int>> laid_out_size;
  int scroll_x = 0;
  int scroll_y = 0;
  int thumb_anchor = -1;
  int wheel_delta = 0;
  int list_wheel_delta = 0;
  bool laying_out = false;
};

struct HotkeyField {
  const wchar_t* key;
  const wchar_t* label;
  std::wstring AppState::* value;
  HWND AppState::* edit;
  bool boss = false;
  bool panel = false;
};

constexpr HotkeyField kHotkeys[] = {
    {L"boss", L"老板键", &AppState::boss_hotkey, &AppState::boss_hotkey_edit, true},
    {L"layout", L"编辑布局", &AppState::layout_hotkey, &AppState::layout_hotkey_edit},
    {L"focus", L"切回游戏窗口", &AppState::focus_hotkey, &AppState::focus_hotkey_edit},
    {L"interact", L"开关鼠标交互", &AppState::interact_hotkey, &AppState::interact_hotkey_edit},
    {L"pin", L"置顶当前游戏", &AppState::pin_hotkey, &AppState::pin_hotkey_edit, false, true},
    {L"pin_all", L"置顶全部游戏", &AppState::pin_all_hotkey, &AppState::pin_all_hotkey_edit, false, true},
    {L"pause_keyboard", L"暂停全部键盘接管", &AppState::pause_keyboard_hotkey,
     &AppState::pause_keyboard_hotkey_edit, false, true},
};
static_assert(std::size(kHotkeys) == kPauseKeyboardHotkeyEdit - kBossHotkeyEdit + 1);
constexpr int kSinglePinKey = 0x50A;
constexpr int kAllPinKey = kSinglePinKey + 1;
constexpr int kPauseKeyboardKey = kSinglePinKey + 2;

int DpiScale(const AppState* state, int value) {
  const UINT dpi = (state != nullptr && state->dpi != 0) ? state->dpi : 96;
  return ::MulDiv(value, static_cast<int>(dpi), 96);
}

AppState* g_state = nullptr;
UINT g_taskbar_created_message = 0;
UINT g_activate_message = 0;
UINT g_quit_message = 0;
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
std::wstring g_private_panel_data;
#endif

// ---------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------

std::wstring AppDataDirectory() {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  return g_private_panel_data;
#else
  return wlp::win32::GetLocalAppDataPath();
#endif
}

void UiLog(const std::wstring& text) {
  std::error_code error;
  const std::filesystem::path directory = AppDataDirectory();
  std::filesystem::create_directories(directory, error);
  std::ofstream out(directory / L"ui.log", std::ios::app | std::ios::binary);
  if (!out) return;
  SYSTEMTIME local{};
  ::GetLocalTime(&local);
  char line[2048]{};
  const int written = ::WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, line,
                                            static_cast<int>(sizeof(line) - 1), nullptr, nullptr);
  if (written > 1) {
    out << '[' << local.wYear << '-' << local.wMonth << '-' << local.wDay << ' ' << local.wHour << ':'
        << local.wMinute << ':' << local.wSecond << "] ";
    out.write(line, written - 1);
    out << "\r\n";
  }
}

std::wstring Utf8ToWide(std::string_view text) { return wlp::win32::Utf8ToWide(text); }

std::wstring TrimCopy(std::wstring text) { return wlp::app::TrimWideCopy(text); }

std::wstring HexWindow(HWND window) {
  wchar_t buffer[32]{};
  ::swprintf_s(buffer, L"0x%llX", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(window)));
  return buffer;
}

std::wstring ModuleDirectory() { return wlp::win32::GetModuleDirectory(); }

std::uint64_t FileTimeValue(FILETIME value) {
  return (static_cast<std::uint64_t>(value.dwHighDateTime) << 32) | value.dwLowDateTime;
}

std::uint64_t LastWriteTime(const std::filesystem::path& path) {
  WIN32_FILE_ATTRIBUTE_DATA data{};
  return ::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)
             ? FileTimeValue(data.ftLastWriteTime)
             : 0;
}

std::uint64_t ProcessCreated(HANDLE process) {
  FILETIME created{}, exited{}, kernel{}, user{};
  return ::GetProcessTimes(process, &created, &exited, &kernel, &user) ? FileTimeValue(created) : 0;
}

std::wstring ProcessImagePath(HANDLE process) {
  std::wstring path(1024, L'\0');
  for (;;) {
    DWORD size = static_cast<DWORD>(path.size());
    if (::QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
      path.resize(size);
      return path;
    }
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || path.size() >= 32768) return {};
    path.resize(path.size() * 2);
  }
}

bool WindowStillMatches(const WindowIdentity& window) {
  if (window.hwnd == 0 || window.process.created == 0) return false;
  DWORD pid = 0;
  const HWND hwnd = reinterpret_cast<HWND>(window.hwnd);
  if (::GetWindowThreadProcessId(hwnd, &pid) != window.thread_id || pid != window.process.pid) return false;
  const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (process == nullptr) return false;
  const auto created = ProcessCreated(process);
  DWORD current_pid = 0;
  const DWORD current_thread = ::GetWindowThreadProcessId(hwnd, &current_pid);
  ::CloseHandle(process);
  return created == window.process.created && current_pid == pid && current_thread == window.thread_id;
}

std::vector<wlp::win32::MonitorInfo> EnumerateUiMonitors() { return wlp::win32::EnumerateMonitors(); }

// ---------------------------------------------------------------------------
// Profiles / game discovery
// ---------------------------------------------------------------------------

void ReloadGamePacks(AppState* state) {
  const auto folder = std::filesystem::path(state->data_directory) / L"games";
  for (const auto& warning : state->library.ReloadPacks(folder)) UiLog(warning);
}

void LoadProfiles(AppState* state, std::span<const wlp::app::GamePreset> builtins = wlp::app::kGamePresets) {
  const std::filesystem::path directory = AppDataDirectory();
  state->data_directory = directory;
  ReloadGamePacks(state);
  state->profile_path = (directory / L"ui-profiles.ini").wstring();
  state->settings_path = (directory / L"ui-settings.ini").wstring();
  std::vector<IniSection> settings;
  (void)LoadIniDocument(state->settings_path, &settings);
  // Read one snapshot. Give a pre-existing binding precedence over the new
  // pause default when upgrading an older profile.
  bool pause_default_taken = false;
  for (const HotkeyField& field : kHotkeys) {
    auto& value = state->*(field.value);
    const bool pause = field.value == &AppState::pause_keyboard_hotkey;
    value = IniGetValue(settings, L"hotkeys", field.key, pause && pause_default_taken ? L"" : value);
    if (!pause && EqualNoCase(CheckHotkey(value, field.boss).canonical, wlp::app::kDefaultPauseKeyboardHotkey))
      pause_default_taken = true;
  }
  const auto ui_option = [&](const wchar_t* name, bool fallback) {
    return _wtoi(IniGetValue(settings, L"ui", name, fallback ? L"1" : L"0").c_str()) != 0;
  };
  state->option_hide_taskbar = ui_option(L"hide_taskbar", true);
  state->option_audio_duck = ui_option(L"audio_duck", false);
  state->option_eco = ui_option(L"eco", false);
  state->auto_takeover = ui_option(L"auto_takeover", false);
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  state->library.profiles.clear();
  std::vector<IniSection> sections;
  const bool had_file = std::filesystem::exists(state->profile_path, error) || error;
  if (had_file) (void)LoadIniDocument(state->profile_path, &sections);
  const auto read = [&](Profile& profile) {
    const bool custom = wlp::app::IsCustomKey(profile.section);
    const auto get = [&](const wchar_t* key, const std::wstring& fallback = {}) {
      return IniGetValue(sections, profile.section.c_str(), key, fallback.c_str());
    };
    const auto option = [&](const wchar_t* key, bool fallback) {
      return _wtoi(get(key, fallback ? L"1" : L"0").c_str()) != 0;
    };
    profile.exe = get(L"exe", profile.exe);
    profile.title_match = get(L"title", profile.title_match);
    profile.window_class = get(L"class", profile.window_class);
    profile.volume = std::clamp(_wtoi(get(L"volume", std::to_wstring(profile.volume)).c_str()), 0, 100);
    profile.admin = !custom && option(L"admin", profile.admin);
    profile.launch = custom ? profile.exe : TrimCopy(get(L"launch"));
    profile.launch_args = custom ? L"" : TrimCopy(get(L"launch_args"));
    profile.monitor = _wtoi(get(L"monitor", L"-1").c_str());
    profile.monitor_id = TrimCopy(get(L"monitor_id"));
    profile.borderless = option(L"borderless", true);
    profile.fullscreen = option(L"fullscreen", true);
    profile.start_muted = option(L"mute", false);
    profile.remember_position = option(L"remember_position", true);
    profile.interactive = option(L"interactive", true);
    profile.keyboard = option(L"keyboard", false);
    profile.enabled = !custom || get(L"enabled", L"1") == L"1";
    profile.auto_attach =
        profile.enabled && (custom ? get(L"auto_attach") == L"1" : get(L"auto_attach", L"1") != L"0");
    profile.auto_launch = profile.enabled && get(L"auto_launch") == L"1";
    if (custom) {
      profile.name = get(L"name");
      profile.pack_origin = get(L"pack_origin");
    }
  };
  for (const auto& preset : builtins) {
    Profile profile;
    profile.section = preset.key;
    profile.name = preset.name;
    profile.exe = preset.executable;
    profile.title_match = preset.title;
    profile.window_class = preset.window_class;
    profile.admin = preset.admin;
    profile.volume = preset.volume;
    read(profile);
    if (!had_file) {
      const auto* section = profile.section.c_str();
      SetIniValue(sections, section, L"exe", profile.exe);
      SetIniValue(sections, section, L"title", profile.title_match);
      SetIniValue(sections, section, L"class", profile.window_class);
      SetIniValue(sections, section, L"volume", std::to_wstring(profile.volume));
      SetIniValue(sections, section, L"admin", profile.admin ? L"1" : L"0");
    }
    state->library.profiles.push_back(std::move(profile));
  }
  if (!had_file) (void)SaveIniDocument(state->profile_path, sections);
  for (const auto& section : sections) {
    if (!wlp::app::IsCustomKey(section.name) ||
        std::any_of(state->library.profiles.begin(), state->library.profiles.end(),
                    [&](const auto& p) { return EqualNoCase(p.section, section.name); }))
      continue;
    Profile profile;
    profile.section = section.name;
    profile.window_class.clear();
    read(profile);
    const std::filesystem::path file(profile.exe);
    if (!IsGameExecutable(file) || wlp::app::CustomKey(profile.exe) != profile.section) continue;
    if (profile.name.empty()) profile.name = file.stem().wstring();
    state->library.profiles.push_back(std::move(profile));
  }
}

bool SaveProfile(const AppState* state, const Profile& profile, bool new_entry_only = false) {
  std::vector<IniSection> sections;
  if (!wlp::LoadIniForUpdate(state->profile_path, &sections)) return false;
  if (new_entry_only && FindIniSection(&sections, profile.section)) return false;
  const auto set = [&](const wchar_t* key, const std::wstring& value) {
    SetIniValue(sections, profile.section.c_str(), key, value);
  };
  if (wlp::app::IsCustomKey(profile.section)) {
    if (!IsGameExecutable(profile.exe) || profile.section != wlp::app::CustomKey(profile.exe)) return false;
    if (FindIniSection(&sections, profile.section) &&
        !ExecutableMatches(IniGetValue(sections, profile.section.c_str(), L"exe", L""), profile.exe))
      return false;
    set(L"name", profile.name);
    if (!profile.pack_origin.empty()) set(L"pack_origin", profile.pack_origin);
    set(L"enabled", profile.enabled ? L"1" : L"0");
  }
  set(L"auto_attach", profile.auto_attach ? L"1" : L"0");
  set(L"exe", profile.exe);
  set(L"title", profile.title_match);
  set(L"class", profile.window_class);
  set(L"volume", std::to_wstring(profile.volume));
  set(L"admin", profile.admin ? L"1" : L"0");
  if (!profile.launch.empty()) set(L"launch", profile.launch);
  if (!profile.launch_args.empty()) set(L"launch_args", profile.launch_args);
  set(L"monitor", std::to_wstring(profile.monitor));
  set(L"monitor_id", profile.monitor_id);
  set(L"borderless", profile.borderless ? L"1" : L"0");
  set(L"fullscreen", profile.fullscreen ? L"1" : L"0");
  set(L"mute", profile.start_muted ? L"1" : L"0");
  set(L"auto_launch", profile.auto_launch ? L"1" : L"0");
  set(L"remember_position", profile.remember_position ? L"1" : L"0");
  set(L"interactive", profile.interactive ? L"1" : L"0");
  set(L"keyboard", profile.keyboard ? L"1" : L"0");
  return SaveIniDocument(state->profile_path, sections);
}

int MatchProfile(const AppState* state, const GameWindow& game) {
  return state->library.Match(game.exe, game.window_class, game.title);
}

std::optional<GameWindow> ReadGameWindow(const AppState* state, HWND hwnd, bool managed) {
  wchar_t window_class[256]{};
  if (::GetClassNameW(hwnd, window_class, static_cast<int>(std::size(window_class))) == 0 ||
      EqualNoCase(window_class, L"Progman") || EqualNoCase(window_class, L"WorkerW") ||
      EqualNoCase(window_class, L"Shell_TrayWnd") || EqualNoCase(window_class, L"Shell_SecondaryTrayWnd") ||
      EqualNoCase(window_class, L"WlpDesktopHostWindow")) {
    return std::nullopt;
  }
  const bool unity = EqualNoCase(window_class, L"UnityWndClass");
  const bool pack_class =
      std::any_of(state->library.packs.begin(), state->library.packs.end(),
                  [&](const auto& pack) { return EqualNoCase(window_class, pack.window_class); });
  if (!managed && !unity && (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
    return std::nullopt;
  if (!managed && !unity && !pack_class &&
      std::none_of(state->library.profiles.begin(), state->library.profiles.end(),
                   [&](const Profile& profile) {
                     return profile.enabled && !profile.exe.empty() &&
                            (profile.window_class.empty() || EqualNoCase(window_class, profile.window_class));
                   }))
    return std::nullopt;

  wchar_t title[512]{};
  if (::GetWindowTextW(hwnd, title, static_cast<int>(std::size(title))) == 0 && !managed) {
    return std::nullopt;
  }
  if (!managed && !unity && !pack_class &&
      std::none_of(state->library.profiles.begin(), state->library.profiles.end(),
                   [&](const Profile& profile) {
                     return profile.enabled && !profile.exe.empty() &&
                            MatchesWindowShape(profile, window_class, title);
                   }))
    return std::nullopt;

  GameWindow game;
  game.hwnd = hwnd;
  game.thread_id = ::GetWindowThreadProcessId(hwnd, &game.pid);
  if (game.thread_id == 0 || game.pid == ::GetCurrentProcessId()) return std::nullopt;
  const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, game.pid);
  if (process == nullptr) return std::nullopt;
  game.exe = ProcessImagePath(process);
  game.process_created = ProcessCreated(process);
  DWORD current_pid = 0;
  const DWORD current_thread = ::GetWindowThreadProcessId(hwnd, &current_pid);
  ::CloseHandle(process);
  if (game.exe.empty() || game.process_created == 0 || current_pid != game.pid ||
      current_thread != game.thread_id)
    return std::nullopt;
  game.title = title;
  game.window_class = window_class;
  game.profile = MatchProfile(state, game);
  if (game.profile < 0 && !managed &&
      ((!unity && !wlp::app::MatchPreset(game.exe, game.window_class, state->library.packs)) ||
       std::any_of(
           state->library.profiles.begin(), state->library.profiles.end(),
           [&](const Profile& p) { return !p.enabled && ExecutableMatches(game.exe, p.exe); }))) {
    return std::nullopt;
  }
  return game;
}

struct GameEnumeration {
  const AppState* state;
  std::vector<GameWindow> games;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM param) {
  auto& query = *reinterpret_cast<GameEnumeration*>(param);
  if (::IsWindowVisible(hwnd) == FALSE || ::GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE;
  if (auto game = ReadGameWindow(query.state, hwnd, false)) {
    query.games.push_back(std::move(*game));
  }
  return TRUE;
}

const GameWindow* SelectedGame(AppState* state) {
  if (state->games == nullptr) return nullptr;
  const int index = static_cast<int>(::SendMessageW(state->games, LB_GETCURSEL, 0, 0));
  if (index < 0 || index >= static_cast<int>(state->games_list.size())) return nullptr;
  return &state->games_list[index];
}

HWND FindHostLayer(DWORD pid);
void SetStatus(AppState* state, const std::wstring& text);
void SyncSelectedControls(AppState* state);
void RefreshLayoutStatus(AppState* state);
void RefreshLive(AppState* state, bool force = false);
void BeginInstallationScan(AppState* state, bool report = false);
void RequestPaint(AppState* state);
void LayoutPanel(AppState* state);
void Visit(AppState* state, Page page);
void RebuildMonitors(AppState* state);
void FlushVolume(AppState* state);
void CancelPlacement(AppState* state);
void ShowTaskMenu(AppState* state);
void ArmLiveFeedback(AppState* state);
DWORD SendHostAction(const AppState::HostEntry& host, HostAction action);
std::wstring HostActionError(DWORD error);

const AppState::HostEntry* FindGameHost(const AppState* state, const GameWindow& game) {
  const auto hosted = state->hosts.find(game.hwnd);
  if (hosted == state->hosts.end() || hosted->second.game != game.identity()) return nullptr;
  if (::WaitForSingleObject(hosted->second.process, 0) != WAIT_TIMEOUT) return nullptr;
  return &hosted->second;
}

// Assigns a deterministic per-instance layout/position key: slot 0 keeps the
// exact base profile key for backward compatibility, while concurrent instances
// of the same profile get isolated keys (e.g. "Arknights__slot2").
constexpr unsigned kLayoutSlotCount = 64;
std::wstring EffectiveLayoutKey(const AppState* state, const GameWindow& game) {
  if (game.hwnd != nullptr) {
    if (const auto* host = FindGameHost(state, game); host && !host->layout_key.empty()) {
      return host->layout_key;
    }
    if (state->pending_admin && state->pending_admin->game.identity() == game.identity() &&
        !state->pending_admin->layout_key.empty()) {
      return state->pending_admin->layout_key;
    }
  }
  const std::wstring base = game.profile >= 0
                                ? state->library.profiles[game.profile].section
                                : (game.hwnd ? wlp::app::CustomKey(game.exe) : std::wstring());
  if (base.empty() || game.hwnd == nullptr) return base;

  std::set<std::wstring> occupied;
  for (const auto& [hwnd, host] : state->hosts) {
    if (hwnd == game.hwnd || host.game == game.identity()) continue;
    if (::WaitForSingleObject(host.process, 0) != WAIT_TIMEOUT) continue;
    if (!host.layout_key.empty()) occupied.insert(LowerAscii(host.layout_key));
  }
  if (state->pending_admin && state->pending_admin->game.identity() != game.identity() &&
      !state->pending_admin->layout_key.empty()) {
    occupied.insert(LowerAscii(state->pending_admin->layout_key));
  }

  // Reserve free slots deterministically for earlier unhosted sibling windows.
  unsigned prior_unhosted = 0;
  for (const GameWindow& other : state->games_list) {
    if (other.hwnd == nullptr) continue;
    if (other.identity() == game.identity()) break;
    const std::wstring other_base =
        other.profile >= 0 ? state->library.profiles[other.profile].section
                           : wlp::app::CustomKey(other.exe);
    if (!EqualNoCase(other_base, base)) continue;
    if (FindGameHost(state, other) != nullptr) continue;
    if (state->pending_admin && state->pending_admin->game.identity() == other.identity()) continue;
    ++prior_unhosted;
  }

  unsigned skipped = 0;
  for (unsigned slot = 0; slot < kLayoutSlotCount; ++slot) {
    const std::wstring candidate = wlp::app::SlotLayoutKey(base, slot);
    if (occupied.contains(LowerAscii(candidate))) continue;
    if (skipped < prior_unhosted) {
      ++skipped;
      continue;
    }
    return candidate;
  }
  return wlp::app::SlotLayoutKey(base, prior_unhosted);
}

void RequestPaint(AppState* state) {
  state->dirty = true;
  state->damage = {};
  if (!state->ready || state->laying_out || state->closing || state->suspended ||
      !::IsWindowVisible(state->window))
    return;
  ::RedrawWindow(state->window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
}

// Continuous gestures only invalidate the affected pixels. BindDC uses the
// same crop as the native child repaint and leaves the rest of the DIB intact.
void RequestPart(AppState* s, int id) {
  if (!s->ready || s->suspended || s->laying_out || s->closing || !s->scene.Frame() ||
      !::IsWindowVisible(s->window)) {
    RequestPaint(s);
    return;
  }
  const auto& layout = s->viewport.layout;
  if (!layout.Visible(id)) return;
  RECT r = ControlBounds(layout, id, s->scroll_x, s->scroll_y);
  if (VolumeControl(id)) {
    // Keep the icon, percentage and the overhanging end of a pressed thumb in sync.
    ::InflateRect(&r, DpiScale(s, 10), DpiScale(s, 4));
    r.top -= DpiScale(s, 30);
  } else if (id == kPreviewMap) {
    // The diagram, dimensions and scale change together. At narrow widths the
    // buttons move below the map, but the three live values remain in one row.
    r.right = layout.second.right - s->scroll_x;
    ::InflateRect(&r, DpiScale(s, 6), DpiScale(s, 6));
  } else if (id == kHomePage || id == kProfilePage) {
    r = layout.segment;
    ::OffsetRect(&r, -s->scroll_x, 0);
    ::InflateRect(&r, DpiScale(s, 4), DpiScale(s, 2));
  } else {
    ::InflateRect(&r, DpiScale(s, 3), DpiScale(s, 3));
  }
  RECT bounds{}, visible{};
  ::GetClientRect(s->window, &bounds);
  if (!::IntersectRect(&visible, &r, &bounds)) return;
  if (!s->dirty)
    s->damage = visible;
  else if (!::IsRectEmpty(&s->damage))
    ::UnionRect(&s->damage, &s->damage, &visible);
  s->dirty = true;
  ::RedrawWindow(s->window, &visible, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_NOERASE);
}

void Caption(AppState* state, int id, const std::wstring& value) {
  auto& caption = state->view.controls[ControlIndex(id)].caption;
  if (caption == value) return;
  caption = value;
  ::SetWindowTextW(::GetDlgItem(state->window, id), caption.c_str());
  RequestPaint(state);
}

void Enable(AppState* state, int id, bool enabled) {
  const HWND child = ::GetDlgItem(state->window, id);
  if (child && (::IsWindowEnabled(child) != FALSE) != enabled) {
    ::EnableWindow(child, enabled);
    RequestPaint(state);
  }
}

std::wstring ScreenSize(SIZE size) { return std::to_wstring(size.cx) + L" × " + std::to_wstring(size.cy); }

void RebuildMonitors(AppState* state) {
  state->screens.clear();
  state->screen_ids.clear();
  state->screens.emplace_back(L"跟随主显示器");
  state->screen_ids.emplace_back();
  const auto monitors = EnumerateUiMonitors();
  for (size_t i = 0; i < monitors.size(); ++i) {
    const auto& monitor = monitors[i];
    const auto size = wlp::app::RectSize(monitor.rect);
    if (monitor.primary) state->screens[0] = L"主显示器  ·  " + ScreenSize(size);
    state->screens.emplace_back(L"显示器 " + std::to_wstring(i + 1) + L"  ·  " + ScreenSize(size) +
                                (monitor.primary ? L"  (主)" : L""));
    state->screen_ids.push_back(monitor.stable_id);
  }
  state->saved_layout_key.clear();
}

const Profile* CurrentProfile(AppState* state) {
  const auto* game = SelectedGame(state);
  return game && game->profile >= 0 ? &state->library.profiles[game->profile] : nullptr;
}

// Returns 0 for primary/auto, 1..N for a connected monitor in state->screens,
// or -1 when a previously chosen monitor is currently disconnected.
int ResolveProfileMonitorSlot(const AppState* state, const Profile* p) {
  if (!p || (p->monitor < 0 && p->monitor_id.empty())) return 0;
  if (!p->monitor_id.empty()) {
    for (size_t i = 1; i < state->screen_ids.size(); ++i) {
      if (!state->screen_ids[i].empty() && EqualNoCase(state->screen_ids[i], p->monitor_id)) {
        return static_cast<int>(i);
      }
    }
    return -1;
  }
  if (p->monitor >= 0 && p->monitor + 1 < static_cast<int>(state->screens.size())) {
    return p->monitor + 1;
  }
  return -1;
}

void SyncMonitorCombo(AppState* state) {
  const auto* p = CurrentProfile(state);
  const int slot = ResolveProfileMonitorSlot(state, p);
  state->view.monitor = !p          ? L"沿用游戏窗口"
                        : slot < 0  ? L"原显示器已断开"
                                    : state->screens[static_cast<size_t>(slot)];
  // A single available display has no alternative unless a saved choice needs repair.
  Enable(state, kMonitorCombo,
         p && (state->screens.size() > 2 || p->monitor >= 0 || !p->monitor_id.empty()));
  Caption(state, kMonitorCombo, state->view.monitor);
}

LiveSnapshot SavedLayout(AppState* state, const GameWindow& game) {
  if (game.profile < 0) return {};
  const auto& p = state->library.profiles[game.profile];
  const std::wstring key = EffectiveLayoutKey(state, game);
  const auto path = wlp::app::LayoutFilePath(state->data_directory, key);
  const auto stamp = LastWriteTime(path);
  if (state->saved_layout_key == key && state->saved_layout_time == stamp) return state->saved_layout;
  state->saved_layout_key = key;
  state->saved_layout_time = stamp;
  auto& saved = state->saved_layout;
  saved = {};
  if (!stamp) return {};
  const auto monitors = EnumerateUiMonitors();
  int32_t mon_idx = wlp::win32::FindMonitorIndex(monitors, p.monitor, p.monitor_id);
  if (mon_idx < 0) mon_idx = wlp::win32::FindMonitorIndex(monitors, -1);
  if (mon_idx >= 0 && static_cast<size_t>(mon_idx) < monitors.size()) {
    saved.canvas = wlp::app::RectSize(monitors[static_cast<size_t>(mon_idx)].rect);
  }
  std::vector<RECT> tiles;
  bool legacy = false;
  if (wlp::app::LoadSavedLayoutFromPath(path, &tiles, legacy) && !tiles.empty()) {
    const RECT& tile = tiles.front();
    const LONG w = tile.right - tile.left;
    const LONG h = tile.bottom - tile.top;
    if (w > 0 && h > 0 && w <= saved.canvas.cx && h <= saved.canvas.cy && tile.left > -w &&
        tile.top > -h && tile.left < saved.canvas.cx && tile.top < saved.canvas.cy) {
      if (tile.left == 0 && tile.top == 0 && w == saved.canvas.cx && h == saved.canvas.cy && legacy) {
        return {};
      }
      saved.tile = tile;
      saved.has_tile = true;
    }
  }
  return saved;
}

// Slots follow library order, independently of the open page. A small
// window reuses the same native trackbars for a scrollable range of games.
// A native trackbar can represent different games after a resize or a list refresh.
// Retire its gesture before assigning a new row, even if the timer already fired.
void FinishMixerGesture(AppState* s) {
  if (s->dragging_volume) {
    const auto control = ::GetDlgItem(s->window, s->dragging_volume);
    s->dragging_volume = 0;
    if (control && ::GetCapture() == control) ::ReleaseCapture();
  }
  FlushVolume(s);
}

void EnsureMixerControl(AppState* state, int id);

void SyncMixer(AppState* s, bool reveal_selected) {
  const int slots = s->viewport.layout.mixer_rows;
  auto& v = s->view;
  int top = v.mixer_top;
  const int selected = reveal_selected ? v.SelectedMixerIndex() : -1;
  if (slots > 0 && selected >= 0) top = std::clamp(top, selected - slots + 1, selected);
  top = std::clamp(top, 0, std::max(0, static_cast<int>(v.mixer.size()) - slots));
  if (s->dragging_volume && (top != v.mixer_top || !s->viewport.layout.Visible(s->dragging_volume)))
    FinishMixerGesture(s);
  v.mixer_top = top;
  for (int i = 0; i < slots; ++i) {
    const int id = kVolumeTrackbar + i;
    EnsureMixerControl(s, id);
    const int row = v.MixerRow(id);
    Enable(s, id, row >= 0);
    if (row < 0) continue;
    const auto& item = v.games[row];
    Caption(s, id, v.MixerName(row) + L" 音量");
    const auto control = ::GetDlgItem(s->window, id);
    if (::SendMessageW(control, TBM_GETPOS, 0, 0) != item.volume)
      ::SendMessageW(control, TBM_SETPOS, FALSE, item.volume);
  }
}

// A pinned picture can cover the switch that put it there. While the
// user is operating Galatea, keep the active panel reachable and drop its
// temporary topmost style on deactivation or when the last pin is released.
void KeepPanelAccessible(AppState* state, bool has_pin, bool recheck = false) {
  const bool raise = has_pin && !state->suspended && ::GetForegroundWindow() == state->window &&
                     !::IsIconic(state->window) && ::IsWindowVisible(state->window);
  if (state->raised_for_pins == raise && !(raise && recheck)) return;
  const HWND order = !raise ? HWND_NOTOPMOST : state->raised_for_pins ? HWND_TOP : HWND_TOPMOST;
  if (::SetWindowPos(state->window, order, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER))
    state->raised_for_pins = raise;
}

void RefreshLive(AppState* state, bool force) {
  const auto* game = SelectedGame(state);
  if (!game || !state->selected_actions) return;
  const auto* p = CurrentProfile(state);
  const auto& actions = *state->selected_actions;
  const auto* host = FindGameHost(state, *game);
  wlp::app::PublishSelectedHostPid(state->window, host ? host->pid : 0);
  const bool connecting =
      host || (state->pending_admin && state->pending_admin->game.identity() == game->identity());
  const RunState run = actions.control_host ? RunState::Active
                       : connecting         ? RunState::Starting
                       : game->hwnd         ? RunState::Running
                                            : RunState::Offline;
  LiveSnapshot live;
  HWND layer = nullptr;
  if (host && actions.control_host) {
    layer = FindHostLayer(host->pid);
    live = ReadLiveSnapshot(layer, game->hwnd);
  }
  const bool saved = !connecting || live.mode == LiveMode::Native;
  const std::wstring selected_layout_key = p ? EffectiveLayoutKey(state, *game) : std::wstring();
  if (saved && p) {
    const auto layout = SavedLayout(state, *game);
    if (layout.has_tile) {
      live.canvas = layout.canvas;
      live.tile = layout.tile;
      live.has_tile = true;
    }
  }
  if (!connecting && game->hwnd && !::IsIconic(game->hwnd)) {
    RECT client{};
    if (::GetClientRect(game->hwnd, &client)) live.source = wlp::app::RectSize(client);
  }
  if (state->waiting_for_tile) {
    const auto& [target, desired] = *state->waiting_for_tile;
    if (game->identity() != target)
      state->waiting_for_tile.reset();
    else if (live.has_tile && ::EqualRect(&live.tile, &desired)) {
      state->waiting_for_tile.reset();
    }
  }
  auto& v = state->view;
  const auto old_context = v.Context();
  const bool changed_page = run != v.run;
  const auto now = ::GetTickCount64();
  for (auto it = state->launching.begin(); it != state->launching.end();) {
    if (now >= it->second ||
        std::any_of(state->games_list.begin(), state->games_list.end(),
                    [&](const GameWindow& gw) { return gw.profile == it->first && gw.hwnd; })) {
      it = state->launching.erase(it);
    } else
      ++it;
  }
  const bool launching = state->launching.contains(game->profile);
  std::vector<GameRow> rows;
  bool any_active = false;
  bool any_pin = false;
  std::vector<PeerTile> peers;
  const HMONITOR selected_monitor = layer ? ::MonitorFromWindow(layer, MONITOR_DEFAULTTONEAREST) : nullptr;
  for (const auto& gw : state->games_list) {
    const auto* current = FindGameHost(state, gw);
    const bool pending = state->pending_admin && state->pending_admin->game.identity() == gw.identity();
    const auto* profile = gw.profile >= 0 ? &state->library.profiles[gw.profile] : nullptr;
    const bool restoring = current && current->restore_until;
    const bool managed = current && current->controls_ready && !restoring;
    any_active |= managed;
    const RunState status = managed              ? RunState::Active
                            : current || pending ? RunState::Starting
                            : gw.hwnd            ? RunState::Running
                                                 : RunState::Offline;
    const auto* verified =
        profile && profile->installation
            ? wlp::app::CatalogGame(profile->installation->verified_pack, state->library.packs)
            : nullptr;
    const auto adapter = verified && (!gw.hwnd || EqualNoCase(gw.window_class, verified->window_class))
                             ? L"外部配置"
                         : gw.hwnd ? wlp::app::AdaptationLabel(gw.exe, gw.window_class)
                         : profile ? wlp::app::AdaptationLabel(profile->exe, profile->window_class)
                                   : L"通用窗口";
    const bool interrupted = status == RunState::Running && state->interrupted.contains(gw.identity());
    const HWND surface = !managed ? nullptr : current == host ? layer : FindHostLayer(current->pid);
    const bool pinned = surface && wlp::interaction::detail::FloatingSurface(surface);
    const bool native_mode = surface && reinterpret_cast<ULONG_PTR>(
                                            ::GetPropW(surface, live_snapshot_detail::kHostModeProperty)) ==
                                            live_snapshot_detail::kHostNative;
    any_pin |= pinned;
    if (managed && !native_mode && surface && surface != layer && layer &&
        pinned == live.pinned &&
        ::MonitorFromWindow(surface, MONITOR_DEFAULTTONEAREST) == selected_monitor) {
      const auto snap = ReadLiveSnapshot(surface, gw.hwnd);
      if (snap.has_tile && wlp::app::SameSize(snap.canvas, live.canvas)) {
        peers.push_back({profile ? profile->name : gw.title, snap.tile});
      }
    }
    std::wstring info = interrupted                             ? L"壁纸中断"
                        : restoring                             ? L"正在还原"
                        : native_mode                           ? L"游戏窗口"
                        : pinned                                ? L"已置顶"
                        : managed                               ? L"壁纸中"
                        : status == RunState::Starting          ? L"正在接管"
                        : status == RunState::Running           ? L"运行中"
                        : state->launching.contains(gw.profile) ? L"正在启动"
                                                                : L"未启动";
    if (gw.hwnd &&
        (!profile || std::count_if(state->games_list.begin(), state->games_list.end(),
                                   [&](const auto& other) { return other.profile == gw.profile; }) > 1)) {
      info += L" · " + std::to_wstring(gw.pid);
    }
    const auto* install = profile && profile->installation ? &*profile->installation : nullptr;
    if (status == RunState::Offline && profile && !state->launching.contains(gw.profile)) {
      if (install && !install->found())
        info = install->source == InstallSource::Multiple ? L"有多个副本"
               : profile->launch.empty()                  ? L"未找到"
                                                          : L"路径失效";
      else if (install && (verified || wlp::app::CatalogGame(profile->section)))
        info = L"已安装";
      else if (!install && v.scanning && profile->launch.empty())
        info = L"检索中";
    }
    int level = profile ? profile->volume : 80;
    if (const auto it = state->session_volumes.find(gw.identity().process);
        gw.hwnd && it != state->session_volumes.end())
      level = it->second;
    if (state->pending_volume && state->pending_volume->first == gw) level = state->pending_volume->second;
    rows.push_back({profile ? profile->name : gw.title, info, status, adapter,
                    install ? install->icon : wlp::app::GameIcon{}, level, gw.identity().process, pinned,
                    native_mode});
  }
  const int selection = static_cast<int>(game - state->games_list.data());
  // A saved file may no longer fit the selected display. Still allow clearing it.
  const bool can_reset = actions.reset_layout && !connecting && p && !selected_layout_key.empty() &&
                         state->saved_layout_key == selected_layout_key && state->saved_layout_time;
  KeepPanelAccessible(state, any_pin, rows != v.games);
  if (!force && !changed_page && selection == v.selected && live == v.live && rows == v.games &&
      peers == v.peers && can_reset == v.can_reset)
    return;
  v.can_reset = can_reset;
  const bool new_selection = v.selected != selection;
  const int drag = state->dragging_volume;
  const int prior_row = v.MixerRow(drag);
  v.games = std::move(rows);
  v.peers = std::move(peers);
  v.RebuildMixer();
  if (drag && prior_row != v.MixerRow(drag)) FinishMixerGesture(state);
  v.selected = selection;
  v.run = run;
  v.launching = launching;
  v.restoring = host && host->restore_until;
  v.interrupted = run == RunState::Running && state->interrupted.contains(game->identity());
  v.live = live;
  v.saved = saved;
  v.configured = p != nullptr;
  v.custom = p && wlp::app::IsCustomKey(p->section);
  v.path = p ? p->launch : L"";
  const auto* installation = p && p->installation ? &*p->installation : nullptr;
  v.path_missing = installation && !installation->found();
  const bool several = installation && installation->source == InstallSource::Multiple;
  v.path_status = !p                                           ? L""
                  : several                                    ? L"有多个副本"
                  : v.path_missing                             ? (v.path.empty() ? L"未找到" : L"路径失效")
                  : installation && installation->discovered() ? L"自动识别"
                  : !v.path.empty()                            ? L"已设置"
                  : v.scanning                                 ? L"检索中"
                                                               : L"未设置";
  const int resolved_slot = ResolveProfileMonitorSlot(state, p);
  std::wstring monitor =
      resolved_slot > 0 ? L"显示器 " + std::to_wstring(resolved_slot) : L"主显示器";
  if (layer) {
    const HMONITOR where = ::MonitorFromWindow(layer, MONITOR_DEFAULTTONEAREST);
    MONITORINFO screen{sizeof(screen), {}, {}, 0};
    if (where && ::GetMonitorInfoW(where, &screen)) {
      if ((screen.dwFlags & MONITORINFOF_PRIMARY) != 0)
        monitor = L"主显示器";
      else {
        const auto screens = EnumerateUiMonitors();
        for (size_t i = 0; i < screens.size(); ++i) {
          if (::EqualRect(&screens[i].rect, &screen.rcMonitor)) monitor = L"显示器 " + std::to_wstring(i + 1);
        }
      }
    }
  }
  if (run == RunState::Offline) {
    v.subtitle = launching                                     ? L"等待游戏窗口出现…"
                 : several                                     ? L"发现多个副本，请指定要使用的程序"
                 : v.path_missing && v.custom                  ? L"找不到程序，重新选择后会保留设置和布局"
                 : v.path_missing && !v.path.empty()           ? L"路径失效，请重新选择程序"
                 : v.path_missing                              ? L"未找到程序，请手动选择 .exe"
                 : v.path.empty() && v.scanning                ? L"正在查找游戏…"
                 : v.path.empty()                              ? L"请先选择启动程序"
                 : state->auto_takeover && p && p->auto_attach ? L"启动后自动设为壁纸"
                                                               : L"启动后手动设为壁纸";
  } else if (run == RunState::Starting) {
    v.subtitle = v.restoring      ? L"正在还原窗口，游戏继续运行"
                 : actions.cancel ? L"正在连接游戏窗口…"
                                  : L"正在取消…";
  } else if (v.interrupted) {
    v.subtitle = L"壁纸意外中断，游戏仍在运行";
  } else if (run == RunState::Running) {
    v.subtitle =
        wlp::app::HasSize(live.source) ? L"游戏窗口   ·   " + ScreenSize(live.source) : L"等待游戏窗口";
  } else {
    v.subtitle = wlp::app::HasSize(live.source) ? monitor + L"   ·   " + ScreenSize(live.source)
                                                : L"正在同步画面…";
  }
  const bool native = live.mode == LiveMode::Native;
  const bool editing = live.mode == LiveMode::Editing;
  const bool paused = live.mode == LiveMode::Disabled;
  const bool mouse = paused || live.mode == LiveMode::Wallpaper || live.mode == LiveMode::Popup;
  const bool adjust = actions.control_host && !native;
  Caption(state, kLaunchButton,
          launching                          ? L"启动中…"
          : v.path_missing && v.custom       ? L"重新选择程序"
          : v.path.empty() || v.path_missing ? L"选择程序"
                                             : L"启动游戏");
  Caption(state, kFocusButton, native ? L"返回壁纸" : L"切回游戏");
  Caption(state, kStopButton,
          v.restoring                 ? L"正在还原"
          : actions.cancel            ? L"取消接管"
          : run == RunState::Starting ? L"取消中…"
                                      : L"停止壁纸");
  Caption(state, kLayoutButton, editing ? L"完成编辑" : L"在桌面编辑");
  Enable(state, kPreviewMap, adjust && mouse && live.has_tile && !saved);
  Caption(state, kStartButton, v.interrupted ? L"重新接管" : L"设为壁纸");
  Enable(state, kStartButton, actions.takeover);
  Enable(state, kLaunchButton, p && !launching && !game->hwnd);
  Enable(state, kStopButton, actions.stop);
  Enable(state, kFocusButton, actions.control_host);
  Enable(state, kBossButton, any_active && !state->boss_hotkey.empty());
  Caption(state, kExitButton, state->hosts.empty() && !state->pending_admin ? L"退出" : L"退出并还原");
  Enable(state, kInteractButton, actions.control_host && mouse);
  using wlp::interaction::detail::KeyboardRoute;
  Enable(state, kKeyboardButton, actions.control_host && mouse && live.keyboard != KeyboardRoute::Unknown);
  const bool keyboard_on = live.keyboard == KeyboardRoute::Enabled ||
                           live.keyboard == KeyboardRoute::Suspended || live.keyboard == KeyboardRoute::Failed;
  ::SendDlgItemMessageW(state->window, kKeyboardButton, BM_SETCHECK, keyboard_on ? BST_CHECKED : BST_UNCHECKED, 0);
  Enable(state, kPinButton, actions.control_host && !native && !v.restoring);
  ::SendDlgItemMessageW(state->window, kPinButton, BM_SETCHECK, live.pinned ? BST_CHECKED : BST_UNCHECKED, 0);
  Enable(state, kResetLayoutButton, can_reset);
  Caption(state, kChoosePath, v.custom ? L"管理" : L"选择程序");
  Enable(state, kChoosePath, p && !launching);
  for (int id : {kLayoutButton, kSmaller, kLarger, kCenter, kUndo}) Enable(state, id, adjust);
  Enable(state, kFillScreen, adjust && mouse && live.has_tile && !saved);
  Enable(state, kRaise, adjust && v.Context().other_active);
  if (state->placement && (!mouse || !live.has_tile || state->placement->game != game->identity())) {
    CancelPlacement(state);
  }
  ::SendDlgItemMessageW(state->window, kInteractButton, BM_SETCHECK,
                        (mouse ? !paused : p && p->interactive) ? BST_CHECKED : BST_UNCHECKED, 0);
  if (changed_page || old_context != v.Context()) {
    state->laid_out_size.reset();
    LayoutPanel(state);
  }
  SyncMixer(state, new_selection);
  RequestPaint(state);
}

void ArmLiveFeedback(AppState* state) {
  if (!state->ready || state->suspended || !::IsWindowVisible(state->window)) return;
  state->live_burst_until = ::GetTickCount64() + 1600;
  ::SetTimer(state->window, kLiveTimer, 90, nullptr);
}

void SyncActionButtons(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  DWORD pid = 0;
  const bool has_window = game && game->hwnd &&
                          ::GetWindowThreadProcessId(game->hwnd, &pid) == game->thread_id && game->pid == pid;
  const bool pending =
      has_window && state->pending_admin && state->pending_admin->game.identity() == game->identity();
  const AppState::HostEntry* host = has_window ? FindGameHost(state, *game) : nullptr;
  GameActions actions = wlp::app::ActionsForGame(has_window, game && game->profile >= 0, pending,
                                                 host != nullptr, host && host->controls_ready);
  if (pending && state->pending_admin->cancelled && host == nullptr) {
    actions.stop = false;
    actions.cancel = false;
  }
  if (host && host->restore_until) actions = {};
  const bool changed = actions != state->selected_actions;
  state->selected_actions = actions;
  RefreshLive(state, changed);
}

void RefreshGames(AppState* state, bool report = true, bool relabel = false) {
  state->discovery.Scanned(::GetTickCount64());
  GameEnumeration query{state, {}};
  ::EnumWindows(&EnumWindowsProc, reinterpret_cast<LPARAM>(&query));
  for (const auto& [hwnd, host] : state->hosts) {
    if (std::any_of(query.games.begin(), query.games.end(),
                    [&](const GameWindow& game) { return game.identity() == host.game; })) {
      continue;
    }
    if (auto game = ReadGameWindow(state, hwnd, true); game && game->identity() == host.game) {
      query.games.push_back(std::move(*game));
    }
  }

  std::erase_if(state->interrupted, [&](const auto& id) {
    return std::none_of(query.games.begin(), query.games.end(),
                        [&](const auto& g) { return g.identity() == id; });
  });
  std::erase_if(state->session_volumes, [&](const auto& entry) {
    return std::none_of(query.games.begin(), query.games.end(),
                        [&](const auto& g) { return g.identity().process == entry.first; });
  });
  std::erase_if(state->unmuted_volumes, [&](const auto& entry) {
    return std::none_of(query.games.begin(), query.games.end(),
                        [&](const auto& g) { return g.identity().process == entry.first; });
  });
  const size_t window_count = query.games.size();
  for (int index = 0; index < static_cast<int>(state->library.profiles.size()); ++index) {
    const auto found = std::find_if(query.games.begin(), query.games.end(),
                                    [&](const GameWindow& game) { return game.profile == index; });
    const Profile& profile = state->library.profiles[index];
    if (!profile.enabled) continue;
    if (found != query.games.end()) {
      state->startup_launches.Consume(profile.section);
      continue;
    }
    GameWindow offline;
    offline.title = profile.name;
    offline.profile = index;
    query.games.push_back(std::move(offline));
  }
  std::stable_sort(query.games.begin(), query.games.end(), [](const GameWindow& a, const GameWindow& b) {
    return (a.profile < 0 ? INT_MAX : a.profile) < (b.profile < 0 ? INT_MAX : b.profile);
  });
  if (state->games != nullptr && (relabel || state->games_list != query.games)) {
    const auto running = std::find_if(query.games.begin(), query.games.end(),
                                      [](const GameWindow& game) { return game.hwnd != nullptr; });
    int selection = running == query.games.end() ? 0 : static_cast<int>(running - query.games.begin());
    if (const GameWindow* current = SelectedGame(state)) {
      const auto same = std::find_if(query.games.begin(), query.games.end(), [&](const GameWindow& game) {
        return current->hwnd != nullptr && current->identity() == game.identity();
      });
      auto replacement = same;
      if (replacement == query.games.end() && current->profile >= 0) {
        replacement = std::find_if(query.games.begin(), query.games.end(),
                                   [&](const GameWindow& game) { return current->profile == game.profile; });
      }
      if (replacement != query.games.end()) selection = static_cast<int>(replacement - query.games.begin());
    }
    FinishMixerGesture(state);
    state->mixer_wheel_delta = 0;
    CancelPlacement(state);
    // A newly started game can reveal a non-standard install directory.
    // Trigger once per new window, never on every three-second refresh.
    const bool appeared =
        state->ready && std::any_of(query.games.begin(), query.games.end(), [&](const GameWindow& visible) {
          if (!visible.hwnd) return false;
          if (visible.profile < 0) {
            return wlp::app::MatchPreset(visible.exe, visible.window_class, state->library.packs) &&
                   std::none_of(state->games_list.begin(), state->games_list.end(), [&](const auto& prior) {
                     return prior.hwnd && prior.identity() == visible.identity();
                   });
          }
          const auto& p = state->library.profiles[visible.profile];
          if (!wlp::app::CatalogGame(p.section) || (p.installation && p.installation->found())) return false;
          return std::none_of(state->games_list.begin(), state->games_list.end(), [&](const auto& prior) {
            return prior.hwnd && prior.identity() == visible.identity();
          });
        });
    state->games_list = std::move(query.games);
    state->laid_out_size.reset();
    ::SendMessageW(state->games, WM_SETREDRAW, FALSE, 0);
    ::SendMessageW(state->games, LB_RESETCONTENT, 0, 0);
    for (const GameWindow& game : state->games_list) {
      const std::wstring name = game.profile >= 0 ? state->library.profiles[game.profile].name : L"未配置";
      const std::wstring line = game.hwnd == nullptr
                                    ? name + L"  |  未运行"
                                    : name + L"  |  PID " + std::to_wstring(game.pid) + L"  |  " + game.title;
      ::SendMessageW(state->games, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(line.c_str()));
    }
    if (!state->games_list.empty()) ::SendMessageW(state->games, LB_SETCURSEL, selection, 0);
    ::SendMessageW(state->games, WM_SETREDRAW, TRUE, 0);
    ::RedrawWindow(state->games, nullptr, nullptr, RDW_INVALIDATE | RDW_FRAME);
    SyncSelectedControls(state);
    LayoutPanel(state);
    if (appeared && !report) BeginInstallationScan(state);
  } else if (report) {
    SyncActionButtons(state);
  }
  if (report) SetStatus(state, L"检测到 " + std::to_wstring(window_count) + L" 个游戏窗口。");
}

void BeginInstallationScan(AppState* s, bool report) {
  if (!s->scan.enabled || !s->ready || s->closing) return;
  auto& scan = s->scan;
  scan.report |= report;
  if (scan.result.valid()) {
    scan.pending = true;
    return;
  }
  std::vector<wlp::app::RunningImage> running;
  for (const auto& game : s->games_list) {
    if (game.hwnd) running.push_back({game.profile, game.exe, game.window_class});
  }
  std::packaged_task<std::vector<Installation>(std::stop_token)> find(s->library.PlanSearch(running));
  try {
    auto result = find.get_future();
    scan.thread = std::jthread(std::move(find));
    scan.result = std::move(result);
  } catch (const std::system_error&) {
    scan.report = false;
    SetStatus(s, L"无法开始检索，请稍后重试。");
    return;
  }
  s->view.scanning = true;
  if (report) SetStatus(s, L"正在检索已安装的游戏…");
  ::SetTimer(s->window, kInstallTimer, 60, nullptr);
  RefreshLive(s, true);
}

bool RememberDiscovery(AppState* s, Profile& profile, const Installation& entry) {
  if (!CanDiscover(profile) || profile.launch != entry.previous) return false;
  std::vector<IniSection> sections;
  if (!LoadIniDocument(s->profile_path, &sections)) return false;
  const auto* section = profile.section.c_str();
  // Re-read the file. Do not overwrite a manual edit while the worker ran.
  if (TrimCopy(IniGetValue(sections, section, L"launch", L"")) != entry.previous ||
      !TrimCopy(IniGetValue(sections, section, L"launch_args", L"")).empty() ||
      IniGetValue(sections, section, L"auto_launch", L"0") == L"1" ||
      !EqualNoCase(IniGetValue(sections, section, L"exe", profile.exe.c_str()), profile.exe))
    return false;
  SetIniValue(sections, section, L"launch", entry.path);
  if (!SaveIniDocument(s->profile_path, sections)) return false;
  profile.launch = entry.path;
  return true;
}

void ApplyInstallations(AppState* s, std::vector<Installation> results, bool report) {
  bool added = false;
  size_t found = 0, updated = 0;
  bool failed = false;
  for (auto& entry : results) {
    if (const auto* pack = wlp::app::CatalogGame(entry.key, s->library.packs)) {
      if (!entry.discovered()) continue;
      ++found;
      const auto outcome = s->library.Import(*pack, std::move(entry), [s](const Profile& profile) {
        return SaveProfile(s, profile, /*new_entry_only=*/true);
      });
      if (outcome == PackImport::Added) {
        added = true;
        ++updated;
      } else if (outcome == PackImport::Failed) {
        failed = true;
      }
      continue;
    }
    auto it = std::find_if(s->library.profiles.begin(), s->library.profiles.end(), [&](const Profile& p) {
      return p.enabled && entry.key == p.section && entry.previous == p.launch;
    });
    if (it == s->library.profiles.end()) continue;
    if (entry.discovered()) {
      if (!CanDiscover(*it)) continue;
      if (!RememberDiscovery(s, *it, entry)) {
        failed = true;
        continue;
      }
      ++updated;
    }
    if (entry.found() && wlp::app::CatalogGame(it->section)) ++found;
    it->installation = std::move(entry);
  }
  if (added) RefreshGames(s, false, true);
  RefreshLive(s, true);
  if (failed)
    SetStatus(s, L"启动配置已更改或无法保存，保留原设置。");
  else if (report || updated) {
    const std::wstring suffix =
        report && s->library.pack_warnings ? L" 部分外部配置已忽略，详见 ui.log。" : L"";
    const auto note = L"已找到 " + std::to_wstring(found) + L" / " +
                      std::to_wstring(std::size(wlp::app::kGamePresets) + s->library.packs.size()) +
                      L" 款支持的游戏";
    SetStatus(s,
              (updated ? note + L"，已保存 " + std::to_wstring(updated) + L" 个启动路径。" : note + L"。") +
                  suffix);
  }
}

void FinishInstallationScan(AppState* s) {
  auto& scan = s->scan;
  if (!scan.result.valid() || scan.result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
    return;
  ::KillTimer(s->window, kInstallTimer);
  s->view.scanning = false;
  const bool again = std::exchange(scan.pending, false);
  const bool report = std::exchange(scan.report, false);
  try {
    auto results = scan.result.get();
    // A refresh can replace the pack catalog during the worker's scan.
    // Its old paths and identities must not be paired with new rules.
    if (!s->closing && !again) ApplyInstallations(s, std::move(results), report);
  } catch (const std::exception&) {
    RefreshLive(s, true);
    SetStatus(s, L"游戏检索失败，请重试或手动选择程序。");
  }
  if (again) BeginInstallationScan(s, report);
}

void SyncProfileCheckboxes(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  const Profile* profile = nullptr;
  if (game != nullptr && game->profile >= 0) profile = &state->library.profiles[game->profile];
  auto set = [](HWND box, bool value) {
    if (box != nullptr) {
      ::SendMessageW(box, BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0);
    }
  };
  for (HWND box : {state->borderless_check, state->fullscreen_check, state->auto_attach_check,
                   state->mute_check, state->auto_launch_check, state->remember_position_check,
                   state->interactive_check, state->keyboard_check}) {
    ::EnableWindow(box, profile != nullptr);
  }
  set(state->borderless_check, profile != nullptr ? profile->borderless : true);
  set(state->fullscreen_check, profile != nullptr ? profile->fullscreen : true);
  set(state->auto_attach_check, profile != nullptr && profile->auto_attach);
  set(state->mute_check, profile != nullptr ? profile->start_muted : false);
  set(state->auto_launch_check, profile != nullptr && profile->auto_launch);
  set(state->remember_position_check, profile != nullptr ? profile->remember_position : true);
  set(state->interactive_check, profile != nullptr ? profile->interactive : true);
  set(state->keyboard_check, profile != nullptr ? profile->keyboard : false);
}

DWORD FlushHostControls(AppState::HostEntry& host) {
  auto& pending = host.pending;
  if (!host.controls_ready || (!pending.mouse && !pending.keyboard && !pending.reload_hotkeys))
    return ERROR_SUCCESS;
  if (host.restore_until || host.stop_sent || !WindowStillMatches(host.game)) {
    pending = {};
    return ERROR_INVALID_HANDLE;
  }
  DWORD error = ERROR_SUCCESS;
  const auto send = [&](HostAction action) {
    const auto result = SendHostAction(host, action);
    if (result != ERROR_SUCCESS) error = result;
  };
  if (pending.keyboard) send(*pending.keyboard);
  if (pending.mouse) send(*pending.mouse);
  if (pending.reload_hotkeys) send(HostAction::ReloadHotkeys);
  pending = {};
  return error;
}

struct ControlSync {
  int sent = 0;
  int pending = 0;
  int failed = 0;
  DWORD error = ERROR_SUCCESS;
};

ControlSync SyncRunningHosts(AppState* state, HostAction action, int profile = -1) {
  ControlSync result;
  const auto matches = [&](const WindowIdentity& identity) {
    return profile < 0 || std::any_of(state->games_list.begin(), state->games_list.end(),
                                      [&](const GameWindow& game) {
      return game.profile == profile && game.identity() == identity;
    });
  };
  for (auto& [hwnd, host] : state->hosts) {
    if (host.restore_until || host.stop_sent || !matches(host.game) ||
        ::WaitForSingleObject(host.process, 0) != WAIT_TIMEOUT || !WindowStillMatches(host.game))
      continue;
    host.pending.Set(action);
    if (!host.controls_ready) {
      ++result.pending;
    } else if (const DWORD error = FlushHostControls(host); error != ERROR_SUCCESS) {
      ++result.failed;
      result.error = error;
    } else {
      ++result.sent;
    }
  }
  if (auto& pending = state->pending_admin; pending && !pending->cancelled &&
      matches(pending->game.identity()) && WindowStillMatches(pending->game.identity())) {
    pending->pending.Set(action);
    ++result.pending;
  }
  return result;
}

void PauseAllKeyboards(AppState* state) {
  const auto result = SyncRunningHosts(state, HostAction::DisableKeyboard);
  if (result.failed) {
    SetStatus(state, std::to_wstring(result.failed) + L" 个窗口未能暂停键盘接管，" +
                         HostActionError(result.error));
  } else if (result.pending || result.sent) {
    SetStatus(state, L"已暂停全部键盘接管，可在首页逐个开启");
  } else {
    SetStatus(state, L"当前没有运行中的壁纸游戏");
  }
  ArmLiveFeedback(state);
}

void SaveProfileCheckboxes(AppState* state, int id) {
  const GameWindow* game = SelectedGame(state);
  if (game == nullptr || game->profile < 0) return;
  Profile profile = state->library.profiles[game->profile];
  auto checked = [](HWND box) {
    return box != nullptr && ::SendMessageW(box, BM_GETCHECK, 0, 0) == BST_CHECKED;
  };
  profile.borderless = checked(state->borderless_check);
  profile.fullscreen = checked(state->fullscreen_check);
  profile.auto_attach = checked(state->auto_attach_check);
  profile.start_muted = checked(state->mute_check);
  profile.auto_launch = checked(state->auto_launch_check);
  profile.remember_position = checked(state->remember_position_check);
  profile.interactive = checked(state->interactive_check);
  profile.keyboard = checked(state->keyboard_check);
  if (!SaveProfile(state, profile)) {
    SyncSelectedControls(state);
    SetStatus(state, L"保存失败，请检查配置目录权限");
    return;
  }
  state->library.profiles[game->profile] = profile;
  if (id == kInteractiveCheck || id == kKeyboardCheck) {
    const auto action = id == kKeyboardCheck
        ? (profile.keyboard ? HostAction::EnableKeyboard : HostAction::DisableKeyboard)
        : (profile.interactive ? HostAction::EnablePassthrough : HostAction::DisablePassthrough);
    const auto result = SyncRunningHosts(state, action, game->profile);
    if (result.failed)
      SetStatus(state, L"已保存，" + std::to_wstring(result.failed) + L" 个窗口同步失败，" +
                           HostActionError(result.error));
    else if (result.pending)
      SetStatus(state, L"已保存，正在接管的窗口就绪后会自动同步");
    else if (result.sent > 1)
      SetStatus(state, L"已同步到此游戏的 " + std::to_wstring(result.sent) + L" 个窗口");
    else
      SetStatus(state, result.sent ? L"已保存并同步到当前壁纸" : L"已保存");
    return;
  }
  if (id == kAutoAttachCheck) {
    RefreshLive(state, true);
    SetStatus(state, !profile.auto_attach ? L"已关闭此游戏的自动接管"
                     : state->auto_takeover ? L"已允许此游戏自动接管"
                                            : L"已保存，需在通用设置开启「自动接管游戏」");
    return;
  }
  if (id == kAutoLaunchCheck && profile.auto_launch) {
    if (profile.launch.empty()) {
      SetStatus(state, L"已保存，请先选择启动程序");
      return;
    }
    if (!IsAutostartEnabled()) {
      SetStatus(state, L"已保存，需在通用设置开启「随 Windows 启动」");
      return;
    }
  }
  SetStatus(state, id == kAutoLaunchCheck ? L"登录启动已保存" : L"已保存，下次设为壁纸时生效");
}

void SyncSelectedControls(AppState* state) {
  state->selected_actions.reset();
  SyncMonitorCombo(state);
  SyncProfileCheckboxes(state);
  SyncActionButtons(state);
  RefreshLayoutStatus(state);
}

void SetStatus(AppState* state, const std::wstring& text) {
  state->shown_layout_status.reset();
  state->status_text = text;
  state->view.note = text;
  state->view.error = false;
  for (const auto* clue :
       {L"失败", L"未保存", L"不能", L"无法", L"重复", L"无效", L"不足", L"不可用", L"占用", L"冲突",
        L"已停用", L"超时", L"未能", L"接管中断", L"壁纸中断", L"尚未确认", L"请先", L"异常", L"未获得"}) {
    if (text.find(clue) != std::wstring::npos) state->view.error = true;
  }
  if (state->window) {
    ::KillTimer(state->window, kStatusTimer);
    if (!text.empty()) ::SetTimer(state->window, kStatusTimer, state->view.error ? 12500 : 4300, nullptr);
  }
  RequestPaint(state);
}

// Persists the three per-run option checkboxes so a restart keeps the user's
// choices (previously they always reset to hide-taskbar=on / others off).
void SaveUiOptions(AppState* state) {
  if (state == nullptr || state->hide_taskbar == nullptr || state->audio_duck == nullptr ||
      state->eco == nullptr) {
    return;
  }
  const auto checked = [](HWND box) { return ::SendMessageW(box, BM_GETCHECK, 0, 0) == BST_CHECKED; };
  const bool hide = checked(state->hide_taskbar);
  const bool duck = checked(state->audio_duck);
  const bool eco = checked(state->eco);
  std::vector<IniSection> sections;
  const bool readable = wlp::LoadIniForUpdate(state->settings_path, &sections);
  if (readable) {
    SetIniValue(sections, L"ui", L"hide_taskbar", hide ? L"1" : L"0");
    SetIniValue(sections, L"ui", L"audio_duck", duck ? L"1" : L"0");
    SetIniValue(sections, L"ui", L"eco", eco ? L"1" : L"0");
  }
  if (!readable || !SaveIniDocument(state->settings_path, sections)) {
    const auto restore = [](HWND box, bool value) {
      ::SendMessageW(box, BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0);
    };
    restore(state->hide_taskbar, state->option_hide_taskbar);
    restore(state->audio_duck, state->option_audio_duck);
    restore(state->eco, state->option_eco);
    SetStatus(state, readable ? L"保存失败，设置未生效" : L"无法读取 ui-settings.ini，已保留原设置");
    return;
  }
  state->option_hide_taskbar = hide;
  state->option_audio_duck = duck;
  state->option_eco = eco;
  SetStatus(state, L"已保存，下次设为壁纸时生效");
}

// ---------------------------------------------------------------------------
// Unmanaged UI audio crash-recovery journal and host handoff
// ---------------------------------------------------------------------------

void PersistUnmanagedUiAudio(const AppState* state) {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  (void)state;
#else
  if (!state || state->data_directory.empty()) return;
  const auto path = wlp::app::UiAudioStateFile(state->data_directory);
  std::error_code ec;
  if (!state->audio || state->audio->restoreStore().modifiedCount() == 0) {
    std::filesystem::remove(path, ec);
    return;
  }
  std::filesystem::create_directories(path.parent_path(), ec);
  std::string err;
  (void)state->audio->SaveRestoreState(wlp::win32::WideToUtf8(path.wstring()), &err);
#endif
}

void ReleaseUnmanagedUiAudioForPid(AppState* state, DWORD pid) {
  if (!state || !state->audio || pid == 0) return;
  const auto& entries = state->audio->restoreStore().entries();
  const bool owns_pid = std::any_of(entries.begin(), entries.end(), [pid](const auto& entry) {
    return entry.modified && entry.processId == pid;
  });
  if (!owns_pid) return;
  state->audio->SetGamePids({pid});
  state->audio->RefreshSessions();
  wp::audio::AudioDecision restore;
  restore.mode = wp::audio::AudioTargetMode::UserVolume;
  (void)state->audio->ApplyPolicy(restore);
  PersistUnmanagedUiAudio(state);
}

void RecoverUnmanagedUiAudio(const AppState* state) {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  (void)state;
#else
  if (!state || state->data_directory.empty()) return;
  const auto path = wlp::app::UiAudioStateFile(state->data_directory);
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) return;
  wp::audio::AudioSessionController recovery;
  std::string err;
  if (recovery.Initialize(&err)) {
    if (recovery.LoadRestoreState(wlp::win32::WideToUtf8(path.wstring()), &err)) {
      const auto managed_pids = wlp::app::CollectManagedGamePids(state->data_directory);
      std::vector<std::string> skip_ids;
      for (const auto& entry : recovery.restoreStore().entries()) {
        if (std::find(managed_pids.begin(), managed_pids.end(), entry.processId) != managed_pids.end()) {
          skip_ids.push_back(entry.instanceIdentifier);
        }
      }
      for (const auto& id : skip_ids) recovery.restoreStore().Forget(id);
      recovery.RefreshSessions();
      (void)recovery.RestoreAllOriginal();
    }
    recovery.Shutdown();
  }
  std::filesystem::remove(path, ec);
#endif
}

// ---------------------------------------------------------------------------
// Host launching
// ---------------------------------------------------------------------------

std::wstring BuildHostArguments(const AppState* state, const GameWindow& game, const Profile& profile,
                                std::wstring_view layout_key_override = {}) {
  std::wstring command = L"host --apply --confirm-desktop-mutation --capture-hwnd 0x";
  wchar_t hwnd_text[32]{};
  ::swprintf_s(hwnd_text, L"%llX", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(game.hwnd)));
  command += hwnd_text;
  command += L" --capture-pid " + std::to_wstring(game.pid);
  command += L" --capture-created " + std::to_wstring(game.process_created);
  // Only a closed set of generic input tokens can cross the process boundary.
  const auto input = state->library.InputFor(profile, game.exe, game.window_class);
  if (input != wlp::app::InputProfile::Automatic) {
    command += L" --input-profile ";
    command += wlp::app::InputProfileName(input);
  }
  // The host loads layout-<key>.ini or uses an inset tile at the capture aspect
  // ratio. Layout editing saves back to the per-instance file.
  command += L" --park-window --park-margin 1";
  const std::wstring effective_key =
      !layout_key_override.empty() ? std::wstring(layout_key_override) : profile.section;
  if (!effective_key.empty()) {
    command += L" --layout-key " + effective_key;
  }
  for (const HotkeyField& field : kHotkeys) {
    if (field.panel) continue;
    const HotkeyCheck check = CheckHotkey(state->*(field.value), field.boss);
    if (IsUsableHotkey(check)) command += std::wstring(L" --") + field.key + L"-hotkey " + check.canonical;
  }
  const int resolved_slot = ResolveProfileMonitorSlot(state, &profile);
  const int effective_monitor = resolved_slot > 0 ? resolved_slot - 1 : profile.monitor;
  if (effective_monitor >= 0) {
    command += L" --monitor " + std::to_wstring(effective_monitor);
  }
  if (!profile.monitor_id.empty() && profile.monitor_id.find(L'"') == std::wstring::npos) {
    command += L" --monitor-id \"" + profile.monitor_id + L"\"";
  }
  if (profile.interactive) {
    command += L" --interact-on-start";
  } else {
    command += L" --no-global-passthrough";
  }
  if (profile.keyboard) command += L" --keyboard-passthrough";
  if (profile.borderless) command += L" --borderless";
  if (profile.fullscreen) command += L" --window-fullscreen";
  if (profile.start_muted) command += L" --start-muted";
  if (profile.remember_position) command += L" --remember-position";
  command += L" --game-volume " + std::to_wstring(profile.volume);
  if (::SendMessageW(state->hide_taskbar, BM_GETCHECK, 0, 0) == BST_CHECKED) {
    command += L" --hide-taskbar";
  }
  if (::SendMessageW(state->audio_duck, BM_GETCHECK, 0, 0) == BST_CHECKED) {
    command += L" --audio-duck";
  }
  if (::SendMessageW(state->eco, BM_GETCHECK, 0, 0) == BST_CHECKED) {
    command += L" --eco";
  }
  return command;
}

DWORD SendHostAction(const AppState::HostEntry& host, HostAction action) {
  if (host.pid == 0 || ::WaitForSingleObject(host.process, 0) != WAIT_TIMEOUT) {
    return ERROR_INVALID_HANDLE;
  }
  return wlp::app::SignalHostAction(host.pid, action);
}

std::wstring HostActionError(DWORD error) {
  if (error == ERROR_FILE_NOT_FOUND) return L"壁纸尚未就绪，请稍后再试";
  if (error == ERROR_ACCESS_DENIED) return L"权限不足，无法控制此壁纸";
  if (error == ERROR_INVALID_HANDLE) return L"壁纸已停止";
  return L"系统错误 " + std::to_wstring(error);
}

bool HostControlsReady(DWORD pid) {
  const std::wstring name = wlp::app::HostControlEventName(pid, HostAction::Focus);
  const HANDLE event = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, name.c_str());
  if (!event) return false;
  ::CloseHandle(event);
  return true;
}

void RequestSelectedHostAction(AppState* state, HostAction action) {
  const GameWindow* game = SelectedGame(state);
  if (game == nullptr || game->hwnd == nullptr) {
    RefreshLive(state, true);
    SetStatus(state, L"请先选择一个壁纸中的游戏");
    return;
  }
  const auto* host = FindGameHost(state, *game);
  if (host == nullptr || !WindowStillMatches(game->identity())) {
    RefreshLive(state, true);
    SetStatus(state, L"该游戏未处于壁纸模式");
    return;
  }
  const DWORD error = SendHostAction(*host, action);
  if (error != ERROR_SUCCESS) {
    RefreshLive(state, true);
    SetStatus(state, L"操作失败：" + HostActionError(error));
    UiLog(L"host control failed pid=" + std::to_wstring(host->pid) + L" action=" +
          std::to_wstring(static_cast<unsigned>(action)) + L" error=" + std::to_wstring(error));
    return;
  }
  // Size, volume and mode already have live feedback. Keep the status area for
  // actionable failures and for the only command without a visible readout.
  if (action == HostAction::RaiseLayer) SetStatus(state, L"已前置");
  ArmLiveFeedback(state);
}

bool AdminBrokerTaskAvailable(bool force_refresh = false);
bool LaunchProfile(AppState* state, const Profile& profile, bool automatic = false);
std::wstring AdminRequestPath();
bool RunAdminScheduledTask();
void AdoptExistingHosts(AppState* state);

// The helper verifies the installed task before returning success. Invalidate
// the normal lookup cache after any attempted change, including script errors.
ULONGLONG last_admin_task_check = 0;

bool AdminBrokerTaskAvailable(bool force_refresh) {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  (void)force_refresh;
  return false;
#else
  static bool last_result = false;
  const ULONGLONG now = ::GetTickCount64();
  if (!force_refresh && last_admin_task_check && now - last_admin_task_check < 15000) return last_result;
  last_admin_task_check = now;
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring command = L"schtasks.exe /Query /TN Galatea-AdminHost";
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  if (::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &startup, &process) == FALSE) {
    last_result = false;
    return last_result;
  }
  ::CloseHandle(process.hThread);
  ::WaitForSingleObject(process.hProcess, 5000);
  DWORD exit_code = 1;
  ::GetExitCodeProcess(process.hProcess, &exit_code);
  ::CloseHandle(process.hProcess);
  last_result = exit_code == 0;
  return last_result;
#endif
}

// Writes admin-request.ini and triggers the one-time installed scheduled task.
// The task runs GalateaHostAdmin.exe --admin-broker elevated, so no UAC prompt is
// shown; AdoptExistingHosts() picks the new host up on the next timer tick.
bool LaunchAdminBrokerTask(AppState* state, const GameWindow& game, const Profile& profile,
                           const std::wstring& layout_key, bool automatic) {
  wlp::app::AdminRequest req;
  req.action = L"host";
  req.hwnd = HexWindow(game.hwnd);
  req.pid = std::to_wstring(game.pid);
  req.created = std::to_wstring(game.process_created);
  req.layout_key = layout_key;
  req.volume = std::to_wstring(profile.volume);
  req.park_margin = L"1";
  const int resolved_slot = ResolveProfileMonitorSlot(state, &profile);
  const int effective_monitor = resolved_slot > 0 ? resolved_slot - 1 : profile.monitor;
  req.monitor = std::to_wstring(effective_monitor);
  req.monitor_id = profile.monitor_id;
  req.borderless = profile.borderless;
  req.window_fullscreen = profile.fullscreen;
  req.start_muted = profile.start_muted;
  req.remember_position = profile.remember_position;
  req.interact_on_start = profile.interactive;
  req.no_global_passthrough = !profile.interactive;
  req.keyboard_passthrough = profile.keyboard;
  req.hide_taskbar = state->option_hide_taskbar;
  req.audio_duck = state->option_audio_duck;
  req.eco = state->option_eco;
  const auto check_field = [&](const std::wstring& spec, bool boss) -> std::wstring {
    const HotkeyCheck check = CheckHotkey(spec, boss);
    return IsUsableHotkey(check) ? check.canonical : std::wstring();
  };
  req.boss_hotkey = check_field(state->boss_hotkey, true);
  req.layout_hotkey = check_field(state->layout_hotkey, false);
  req.focus_hotkey = check_field(state->focus_hotkey, false);
  req.interact_hotkey = check_field(state->interact_hotkey, false);
  if (!wlp::app::SaveAdminRequest(AdminRequestPath(), req)) {
    SetStatus(state, L"免确认请求写入失败，将改用管理员弹窗");
    return false;
  }
  if (!RunAdminScheduledTask()) {
    SetStatus(state, L"免确认任务启动失败");
    return false;
  }
  state->pending_admin = AppState::PendingAdminHost{game, ::GetTickCount64(), !automatic, false, layout_key};
  UiLog(L"admin broker requested hwnd=" + HexWindow(game.hwnd) + L" layout_key=" + layout_key);
  SetStatus(state, L"正在将 " + profile.name + L" 设为壁纸…");
  return true;
}

void StartHostForGame(AppState* state, const GameWindow& game, bool automatic = false,
                      bool force_uac = false) {
  if (!WindowStillMatches(game.identity())) {
    SetStatus(state, L"游戏窗口已关闭或变化，请刷新后再试");
    return;
  }
  if (state->hosts.contains(game.hwnd)) {
    SetStatus(state, L"该游戏正在设为壁纸，请稍候");
    return;
  }
  Profile profile;
  if (game.profile >= 0) {
    profile = state->library.profiles[game.profile];
  } else {
    profile.section = wlp::app::CustomKey(game.exe);
    profile.name = game.title.empty() ? L"临时游戏" : game.title;
    profile.exe = game.exe;
    profile.title_match = game.title;
    profile.volume = 80;
  }
  const std::wstring layout_key = EffectiveLayoutKey(state, game);
  if (const auto vol = state->session_volumes.find(game.identity().process);
      vol != state->session_volumes.end()) {
    profile.volume = vol->second;
  } else {
    state->session_volumes[game.identity().process] = profile.volume;
  }
  ReleaseUnmanagedUiAudioForPid(state, game.pid);
  state->takeovers.Observe(game.identity());
  if (game.profile >= 0) state->startup_launches.Consume(profile.section);
  const bool elevated = profile.admin;
  if (elevated && !force_uac) {
    if (state->pending_admin) {
      SetStatus(state, L"已有管理员任务正在处理，请稍候");
      return;
    }
    if (AdminBrokerTaskAvailable() && LaunchAdminBrokerTask(state, game, profile, layout_key, automatic)) {
      state->interrupted.erase(game.identity());
      return;
    }
    if (automatic) {
      SetStatus(state, L"请手动设为壁纸，或在通用设置配置「接管权限」");
      return;
    }
  }
  const std::wstring exe = ModuleDirectory() + (elevated ? L"\\GalateaHostAdmin.exe" : L"\\GalateaHost.exe");
  const std::wstring arguments = BuildHostArguments(state, game, profile, layout_key);
  UiLog(L"StartHostForGame exe=" + exe + L" args=" + arguments);

  PROCESS_INFORMATION process{};
  if (elevated) {
    SHELLEXECUTEINFOW execute{};
    execute.cbSize = sizeof(execute);
    execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
    execute.lpVerb = L"runas";
    execute.lpFile = exe.c_str();
    execute.lpParameters = arguments.c_str();
    const std::wstring directory = ModuleDirectory();
    execute.lpDirectory = directory.c_str();
    execute.nShow = SW_HIDE;
    if (::ShellExecuteExW(&execute) == FALSE || execute.hProcess == nullptr) {
      UiLog(L"StartHostForGame ShellExecuteEx failed error=" + std::to_wstring(::GetLastError()));
      SetStatus(state, L"未获得管理员权限，无法设为壁纸");
      return;
    }
    const DWORD process_id = ::GetProcessId(execute.hProcess);
    state->hosts[game.hwnd] =
        AppState::HostEntry{execute.hProcess, process_id, game.identity(), false, 0, false, layout_key};
    state->interrupted.erase(game.identity());
    UiLog(L"StartHostForGame started admin host pid=" + std::to_wstring(process_id));
    SetStatus(state, L"正在将 " + profile.name + L" 设为壁纸…");
    return;
  }

  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  // CreateProcessW with lpApplicationName does NOT prepend argv[0]: the host
  // expects argv[1] == "host", so the command line must start with the exe path.
  const std::wstring full_command = L"\"" + exe + L"\" " + arguments;
  std::vector<wchar_t> mutable_command(full_command.begin(), full_command.end());
  mutable_command.push_back(L'\0');
  const std::wstring directory = ModuleDirectory();
  if (::CreateProcessW(exe.c_str(), mutable_command.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT, nullptr, directory.c_str(), &startup,
                       &process) == FALSE) {
    UiLog(L"StartHostForGame CreateProcess failed error=" + std::to_wstring(::GetLastError()));
    SetStatus(state, L"壁纸进程启动失败，请重新安装");
    return;
  }
  ::CloseHandle(process.hThread);
  state->hosts[game.hwnd] =
      AppState::HostEntry{process.hProcess, process.dwProcessId, game.identity(), false, 0, false, layout_key};
  state->interrupted.erase(game.identity());
  UiLog(L"StartHostForGame started host pid=" + std::to_wstring(process.dwProcessId));
  SetStatus(state, L"正在将 " + profile.name + L" 设为壁纸…");
}

void StartSelected(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  if (game == nullptr || game->hwnd == nullptr) {
    SetStatus(state, L"请先选择一个运行中的游戏");
    return;
  }
  if (WindowStillMatches(game->identity())) state->takeovers.AllowManualTakeover(game->identity());
  AdoptExistingHosts(state);
  StartHostForGame(state, *game);
}

// A game may take several seconds to relinquish its surface. Keep the panel
// usable for other games and never block the UI thread waiting for that host.
DWORD BeginRestore(AppState* state, AppState::HostEntry& host) {
  if (host.restore_until) return ERROR_SUCCESS;
  const DWORD result = SendHostAction(host, HostAction::Stop);
  if (result != ERROR_SUCCESS && result != ERROR_FILE_NOT_FOUND) return result;
  // A host can still be starting when the user chooses to cancel.
  host.restore_until = ::GetTickCount64() + 10000;
  host.stop_sent = result == ERROR_SUCCESS;
  ::SetTimer(state->window, kHostExitTimer, 120, nullptr);
  return ERROR_SUCCESS;
}

void StopSelected(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  if (game == nullptr || game->hwnd == nullptr || !WindowStillMatches(game->identity())) {
    SetStatus(state, L"请先选择一个运行中的游戏");
    return;
  }
  state->takeovers.Stop(game->identity());
  if (game->profile >= 0) state->startup_launches.Consume(state->library.profiles[game->profile].section);
  if (state->pending_admin && state->pending_admin->game.identity() == game->identity()) {
    state->pending_admin->cancelled = true;
    SetStatus(state, L"已取消接管");
    return;
  }
  const auto it = state->hosts.find(game->hwnd);
  if (it == state->hosts.end() || it->second.game != game->identity()) {
    SetStatus(state, L"该游戏未处于壁纸模式");
    return;
  }
  const DWORD host_pid = it->second.pid;
  const DWORD result = BeginRestore(state, it->second);
  SetStatus(state, result == ERROR_SUCCESS ? L"正在还原游戏窗口…" : L"停止失败：" + HostActionError(result));
  UiLog(L"StopSelected pid=" + std::to_wstring(host_pid) + L" error=" + std::to_wstring(result));
}

void ApplyVolume(AppState* state, const GameWindow* game, int volume) {
  if (game == nullptr) return;
  if (game->profile >= 0 && state->library.profiles[game->profile].volume != volume) {
    const int prior_profile_volume = state->library.profiles[game->profile].volume;
    // Snapshot the previous profile volume for any sibling instance of the same
    // profile that has not been adjusted individually so sliders never drift.
    for (const GameWindow& sibling : state->games_list) {
      if (sibling.hwnd != nullptr && sibling.profile == game->profile &&
          sibling.identity().process != game->identity().process &&
          !state->session_volumes.contains(sibling.identity().process)) {
        state->session_volumes[sibling.identity().process] = prior_profile_volume;
      }
    }
    Profile profile = state->library.profiles[game->profile];
    profile.volume = volume;
    if (!SaveProfile(state, profile)) {
      SyncSelectedControls(state);
      SetStatus(state, L"音量保存失败，请检查配置目录权限");
      return;
    }
    state->library.profiles[game->profile] = std::move(profile);
  }
  if (game->hwnd == nullptr) return;
  if (!WindowStillMatches(game->identity())) {
    SetStatus(state, L"游戏窗口已变化，请刷新后再试");
    return;
  }
  // Route volume to all active hosts sharing this process (same-process
  // multi-window games otherwise only signal whichever host happens to match hwnd).
  std::vector<const AppState::HostEntry*> matching_hosts;
  if (const auto* direct = FindGameHost(state, *game)) {
    matching_hosts.push_back(direct);
  }
  for (const auto& [hwnd, entry] : state->hosts) {
    if (entry.game.process == game->identity().process &&
        ::WaitForSingleObject(entry.process, 0) == WAIT_TIMEOUT &&
        std::find(matching_hosts.begin(), matching_hosts.end(), &entry) == matching_hosts.end()) {
      matching_hosts.push_back(&entry);
    }
  }
  if (!matching_hosts.empty()) {
    DWORD last_error = ERROR_FILE_NOT_FOUND;
    bool any_ok = false;
    for (const AppState::HostEntry* host : matching_hosts) {
      // The host tracks both applied volume and the boss-mode restore baseline.
      const HWND layer = FindHostLayer(host->pid);
      DWORD error = ERROR_FILE_NOT_FOUND;
      if (layer && wlp::app::PublishPanelVolume(state->window, host->pid, layer, volume)) {
        error = SendHostAction(*host, HostAction::SetVolume);
      }
      // Older hosts only accept their original same-integrity message.
      if (layer && error == ERROR_FILE_NOT_FOUND) {
        error = ::PostMessageW(layer, WM_APP + 20, static_cast<WPARAM>(volume), 0) ? ERROR_SUCCESS
                                                                                   : ::GetLastError();
      }
      if (error == ERROR_SUCCESS)
        any_ok = true;
      else
        last_error = error;
    }
    if (any_ok)
      state->session_volumes[game->identity().process] = volume;
    else
      SetStatus(state, L"音量调整失败：" + HostActionError(last_error));
    return;
  }
  if (!state->audio_initialized) {
    state->audio = std::make_unique<wp::audio::AudioSessionController>();
    std::string error;
    if (!state->audio->Initialize(&error)) {
      state->audio.reset();
      SetStatus(state, L"音频控制不可用，已仅保存音量");
      return;
    }
    state->audio_initialized = true;
  }
  state->audio->SetGamePids({game->pid});
  state->audio->RefreshSessions();
  state->audio->SetGameMuted(volume == 0);
  const bool applied = state->audio->SetGameVolume(static_cast<float>(volume) / 100.0F);
  if (applied) {
    state->session_volumes[game->identity().process] = volume;
    PersistUnmanagedUiAudio(state);
  } else {
    SetStatus(state, L"暂时无法调整游戏音量");
  }
}

void FlushVolume(AppState* state) {
  if (!state->pending_volume) return;
  ::KillTimer(state->window, kVolumeTimer);
  const auto pending = std::move(*state->pending_volume);
  state->pending_volume.reset();
  ApplyVolume(state, &pending.first, pending.second);
}

void QueueVolume(AppState* state, int id, int value, bool commit) {
  auto& view = state->view;
  const int row = view.MixerRow(id);
  if (row < 0 || row >= static_cast<int>(state->games_list.size()) || !state->viewport.layout.Visible(id))
    return;
  const auto& game = state->games_list[row];
  if (state->pending_volume && state->pending_volume->first != game) FlushVolume(state);
  value = std::clamp(value, 0, 100);
  if (value > 0) state->unmuted_volumes[game.identity().process] = value;
  if (view.games[row].volume != value) {
    view.games[row].volume = value;
    ::SendDlgItemMessageW(state->window, id, TBM_SETPOS, FALSE, value);
    if (!state->pending_volume && !commit) ::SetTimer(state->window, kVolumeTimer, 65, nullptr);
    state->pending_volume = std::pair{game, value};
    RequestPart(state, id);
  }
  if (commit) FlushVolume(state);
}

void ToggleMixerMute(AppState* state, int slot) {
  const int id = kVolumeTrackbar + slot;
  const int row = state->view.MixerRow(id);
  if (row < 0 || row >= static_cast<int>(state->games_list.size())) return;
  const auto& game = state->games_list[row];
  const int current = state->view.games[row].volume;
  if (current > 0) {
    state->unmuted_volumes[game.identity().process] = current;
    QueueVolume(state, id, 0, true);
  } else {
    const auto saved = state->unmuted_volumes.find(game.identity().process);
    const int restored = saved != state->unmuted_volumes.end() && saved->second > 0 ? saved->second : 80;
    QueueVolume(state, id, restored, true);
  }
}

bool ScrollMixer(AppState* s, int delta) {
  auto& view = s->view;
  const int limit = static_cast<int>(view.mixer.size()) - s->viewport.layout.mixer_rows;
  if (limit <= 0) return false;
  if (s->dragging_volume) return true;
  s->mixer_wheel_delta += delta;
  const int top = std::clamp(view.mixer_top - s->mixer_wheel_delta / WHEEL_DELTA, 0, limit);
  s->mixer_wheel_delta %= WHEEL_DELTA;
  if (top != view.mixer_top) {
    FlushVolume(s);
    view.mixer_top = top;
    view.hover = 0;
    SyncMixer(s, false);
    RequestPaint(s);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Notification icon (tray): boss-aware, Explorer-restart-aware, retried
// ---------------------------------------------------------------------------

std::wstring BuildTrayTip(const AppState* state) {
  std::wstring tip = kWindowTitle;
  if (!state->boss_hotkey.empty()) tip += L" · 老板键 " + FriendlyKey(state->boss_hotkey, false);
  if (state->boss_hidden) tip += L"（已隐藏）";
  return tip;
}

void UpdatePanelIcons(AppState* state) {
  const auto install = [state](int metric, WPARAM kind, wlp::app::ApplicationIcon& current) {
    auto icon = wlp::app::LoadApplicationIcon(state->instance, ::GetSystemMetricsForDpi(metric, state->dpi));
    if (!icon) return;
    ::SendMessageW(state->window, WM_SETICON, kind, reinterpret_cast<LPARAM>(icon.get()));
    current = std::move(icon);
  };
  install(SM_CXICON, ICON_BIG, state->window_icon);
  install(SM_CXSMICON, ICON_SMALL, state->tray_icon);
  if (state->tray_initialized && state->tray_icon) {
    state->tray.hIcon = state->tray_icon.get();
    if (state->tray_ready && !state->boss_hidden && !state->closing) {
      state->tray.uFlags = NIF_ICON;
      ::Shell_NotifyIconW(NIM_MODIFY, &state->tray);
    }
  }
}

bool AddTrayIcon(AppState* state) {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  (void)state;
  return false;
#else
  if (state->window == nullptr) return false;
  if (state->boss_hidden || state->closing) {
    UiLog(L"tray add skipped (boss_hidden=" + std::wstring(state->boss_hidden ? L"1" : L"0") + L", closing=" +
          std::wstring(state->closing ? L"1" : L"0") + L")");
    return false;
  }
  if (state->tray_ready) return true;

  NOTIFYICONDATAW tray{};
  tray.cbSize = sizeof(tray);
  tray.hWnd = state->window;
  tray.uID = kTrayIconId;
  tray.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  tray.uCallbackMessage = kTrayMessage;
  tray.hIcon =
      state->tray_icon ? state->tray_icon.get() : ::LoadIconW(state->instance, MAKEINTRESOURCEW(IDI_GALATEA));
  wcsncpy_s(tray.szTip, BuildTrayTip(state).c_str(), _TRUNCATE);
  state->tray = tray;
  state->tray_initialized = true;

  if (::Shell_NotifyIconW(NIM_ADD, &state->tray) != FALSE) {
    state->tray_ready = true;
    state->tray_retry_count = 0;
    state->tray_last_error = 0;
    ::KillTimer(state->window, kTrayRetryTimerId);
    UiLog(L"tray icon added");
    return true;
  }

  // A duplicate NIM_ADD can fail (error 0x80004005) while the Shell still owns
  // the icon; NIM_MODIFY then refreshes it. This also covers the case where a
  // spurious TaskbarCreated arrives without Explorer actually restarting.
  const DWORD add_error = ::GetLastError();
  if (::Shell_NotifyIconW(NIM_MODIFY, &state->tray) != FALSE) {
    state->tray_ready = true;
    state->tray_retry_count = 0;
    state->tray_last_error = 0;
    ::KillTimer(state->window, kTrayRetryTimerId);
    UiLog(L"tray icon refreshed via NIM_MODIFY (NIM_ADD error=" + std::to_wstring(add_error) + L")");
    return true;
  }

  state->tray_ready = false;
  state->tray_last_error = ::GetLastError();
  if (state->tray_retry_count < kMaxTrayRetries) {
    ++state->tray_retry_count;
    ::SetTimer(state->window, kTrayRetryTimerId, kTrayRetryIntervalMs, nullptr);
    UiLog(L"tray icon add failed error=" + std::to_wstring(state->tray_last_error) + L" (NIM_ADD error=" +
          std::to_wstring(add_error) + L"); retry " + std::to_wstring(state->tray_retry_count) + L"/" +
          std::to_wstring(kMaxTrayRetries));
  } else {
    UiLog(L"tray icon add failed error=" + std::to_wstring(state->tray_last_error) + L" (NIM_ADD error=" +
          std::to_wstring(add_error) + L"); giving up until the next explicit retry");
    SetStatus(state, L"托盘图标创建失败，请稍后重试");
    state->tray_retry_count = 0;
  }
  return false;
#endif
}

void RemoveTrayIcon(AppState* state) {
  if (state->window != nullptr) ::KillTimer(state->window, kTrayRetryTimerId);
  state->tray_retry_count = 0;
  // Delete even when tray_ready is false: after a TaskbarCreated reset or a
  // failed re-add the Shell may still hold the previous icon, and boss mode
  // must not leave a stale notification icon behind.
  if (state->tray_initialized) {
    ::Shell_NotifyIconW(NIM_DELETE, &state->tray);
    state->tray_ready = false;
    UiLog(L"tray icon removed");
  }
}

void RefreshTrayTip(AppState* state) {
  if (!state->tray_ready || state->boss_hidden || state->closing) return;
  state->tray.uFlags = NIF_TIP;
  wcsncpy_s(state->tray.szTip, BuildTrayTip(state).c_str(), _TRUNCATE);
  ::Shell_NotifyIconW(NIM_MODIFY, &state->tray);
}

void ShowFromTray(AppState* state) {
  if (state->boss_hidden || state->closing) return;
  const bool was_hidden = ::IsWindowVisible(state->window) == FALSE;
  AddTrayIcon(state);
  if (::IsIconic(state->window) != FALSE) {
    ::ShowWindow(state->window, SW_RESTORE);
  } else {
    ::ShowWindow(state->window, SW_SHOW);
  }
  ::SetForegroundWindow(state->window);
  if (was_hidden) {
    AdoptExistingHosts(state);
    RefreshGames(state, /*report=*/false);
    SyncActionButtons(state);
    RefreshLive(state, true);
    RefreshLayoutStatus(state);
  }
}

void HideToTray(AppState* state) {
  if (AddTrayIcon(state)) {
    ::ShowWindow(state->window, SW_HIDE);
  } else if (!state->boss_hidden) {
    SetStatus(state, L"托盘暂不可用。可最小化到任务栏，或从通用设置退出。");
  }
}

void ExitControlPanel(AppState* state) {
  if (state->closing) return;
  state->closing = true;
  if (state->pending_admin) AdoptExistingHosts(state);
  ::DestroyWindow(state->window);
}

void StopAllHosts(AppState* state) {
  if (state->pending_admin) {
    state->pending_admin->cancelled = true;
    state->takeovers.Stop(state->pending_admin->game.identity());
  }
  for (const GameWindow& game : state->games_list) {
    if (game.profile >= 0) state->startup_launches.Consume(state->library.profiles[game.profile].section);
    if (game.hwnd != nullptr) state->takeovers.Stop(game.identity());
  }
  for (auto& [game_hwnd, entry] : state->hosts) {
    state->takeovers.Stop(entry.game);
    if (!state->closing)
      BeginRestore(state, entry);
    else
      (void)SendHostAction(entry, HostAction::Stop);
  }
  if (!state->closing) return;
  for (auto& [game_hwnd, entry] : state->hosts) {
    if (entry.process != nullptr) {
      if (::WaitForSingleObject(entry.process, 4000) != WAIT_OBJECT_0) {
        ::TerminateProcess(entry.process, 0);
        ::WaitForSingleObject(entry.process, 2000);
      }
      ::CloseHandle(entry.process);
      entry.process = nullptr;
      wlp::app::ClearPanelPayload(state->window, entry.pid);
    }
  }
  state->hosts.clear();
  state->host_hotkey_status.clear();
}

// ---------------------------------------------------------------------------
// Find the currently attached layer for volume messages and host adoption.
// ---------------------------------------------------------------------------

struct HostLayerQuery {
  DWORD pid = 0;
  HWND result = nullptr;
};

BOOL CALLBACK FindHostLayerProc(HWND hwnd, LPARAM param) {
  auto* query = reinterpret_cast<HostLayerQuery*>(param);
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid != query->pid) return TRUE;
  wchar_t window_class[128]{};
  ::GetClassNameW(hwnd, window_class, static_cast<int>(std::size(window_class)));
  if (wcscmp(window_class, L"WlpDesktopHostWindow") == 0) {
    query->result = hwnd;
    return FALSE;
  }
  return TRUE;
}

HWND FindHostLayer(DWORD pid) {
  HWND progman = ::FindWindowW(L"Progman", nullptr);
  if (progman == nullptr) return nullptr;
  HostLayerQuery query{pid, nullptr};
  ::EnumChildWindows(progman, &FindHostLayerProc, reinterpret_cast<LPARAM>(&query));
  return query.result;
}

// ---------------------------------------------------------------------------
// Adopt existing hosts / auto-takeover / launch / layout status
// ---------------------------------------------------------------------------

bool ManagedRegistryChanged(AppState* state, ULONGLONG now) {
  if (state->managed_changes != INVALID_HANDLE_VALUE) {
    const DWORD result = ::WaitForSingleObject(state->managed_changes, 0);
    if (result == WAIT_TIMEOUT) return false;
    if (result == WAIT_OBJECT_0 && ::FindNextChangeNotification(state->managed_changes)) return true;
    ::FindCloseChangeNotification(state->managed_changes);
    state->managed_changes = INVALID_HANDLE_VALUE;
    state->next_managed_scan = 0;
  }
  if (now < state->next_managed_scan) return false;
  // The first managed host may create this directory after the panel starts.
  // Recheck infrequently until a directory notification can watch it.
  state->next_managed_scan = now + 15000;
  state->managed_changes =
      ::FindFirstChangeNotificationW((state->data_directory / L"managed").c_str(), FALSE,
                                     FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE);
  return true;
}

// Adopt a previously started host only while both its process and recorded game
// identity still match. Older registries are checked against process creation times.
void AdoptExistingHosts(AppState* state) {
  const std::filesystem::path directory = state->data_directory / L"managed";
  std::error_code error;
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(directory, error); !error && it != end; it.increment(error)) {
    const auto& path = it->path();
    wlp::app::ManagedHostRecord record;
    if (!wlp::app::ReadManagedHostRecord(path, &record)) continue;
    const DWORD host_pid = record.host_pid;
    if (host_pid == 0 || std::any_of(state->hosts.begin(), state->hosts.end(),
                                     [&](const auto& item) { return item.second.pid == host_pid; })) {
      continue;
    }
    const HWND hwnd = record.game_hwnd;
    if (hwnd == nullptr || record.game_pid == 0 || state->hosts.contains(hwnd)) continue;
    const auto game = ReadGameWindow(state, hwnd, true);
    if (!game || game->pid != record.game_pid ||
        (record.game_created != 0 && game->process_created != record.game_created)) {
      continue;
    }
    WIN32_FILE_ATTRIBUTE_DATA file{};
    if (!::GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file)) continue;
    const std::uint64_t written = FileTimeValue(file.ftLastWriteTime);
    if ((record.game_created == 0 && game->process_created > written) || FindHostLayer(host_pid) == nullptr) {
      continue;
    }
    const HANDLE process = ::OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, host_pid);
    if (process == nullptr) continue;
    const std::wstring exe = ProcessImagePath(process);
    const auto host_created = ProcessCreated(process);
    if (host_created == 0 ||
        (record.host_created == 0 ? host_created > written : host_created != record.host_created) ||
        (!ExecutableMatches(exe, L"GalateaHost.exe") && !ExecutableMatches(exe, L"GalateaHostAdmin.exe")) ||
        ::WaitForSingleObject(process, 0) != WAIT_TIMEOUT) {
      ::CloseHandle(process);
      continue;
    }
    std::wstring adopted_layout_key = record.layout_key;
    if (adopted_layout_key.empty() && state->pending_admin &&
        state->pending_admin->game.identity() == game->identity()) {
      adopted_layout_key = state->pending_admin->layout_key;
    }
    if (adopted_layout_key.empty()) {
      adopted_layout_key = game->profile >= 0 ? state->library.profiles[game->profile].section
                                              : wlp::app::CustomKey(game->exe);
    }
    AppState::HostEntry host{process, host_pid, game->identity(), HostControlsReady(host_pid),
                                   0,       false,    std::move(adopted_layout_key)};
    const bool pending = state->pending_admin && state->pending_admin->game.identity() == host.game;
    const bool cancelled =
        (pending && state->pending_admin->cancelled) || state->takeovers.WasStopped(host.game);
    if (cancelled && SendHostAction(host, HostAction::Stop) != ERROR_SUCCESS) {
      ::CloseHandle(process);
      continue;
    }
    if (pending && !cancelled) host.pending = state->pending_admin->pending;
    const auto sync_error = FlushHostControls(host);
    state->hosts.emplace(hwnd, host);
    if (pending) state->pending_admin.reset();
    state->takeovers.Observe(host.game);
    state->takeovers.CancelPendingRecovery(host.game);
    state->interrupted.erase(host.game);
    if (game->profile >= 0) state->startup_launches.Consume(state->library.profiles[game->profile].section);
    UiLog(L"adopted host pid=" + std::to_wstring(host_pid) + L" game hwnd=" + HexWindow(hwnd));
    const auto& display_name =
        game->profile >= 0 ? state->library.profiles[game->profile].name : game->title;
    if (sync_error != ERROR_SUCCESS)
      SetStatus(state, L"窗口设置同步失败，" + HostActionError(sync_error));
    else if (!cancelled)
      SetStatus(state, L"已恢复对 " + display_name + L" 的控制");
  }
}

void AutoTakeoverStep(AppState* state) {
  if (!state->auto_takeover || state->closing || state->boss_hidden) return;
  const ULONGLONG now = ::GetTickCount64();
  for (const GameWindow& game : state->games_list) {
    if (game.hwnd == nullptr || game.profile < 0 || state->hosts.contains(game.hwnd)) continue;
    const Profile& profile = state->library.profiles[game.profile];
    if (!profile.auto_attach || !profile.enabled || (profile.admin && state->pending_admin)) continue;
    const bool recovering = state->takeovers.TakeCrashRecovery(game.identity(), now);
    if (!recovering) {
      const auto candidates =
          std::count_if(state->games_list.begin(), state->games_list.end(), [&](const GameWindow& candidate) {
            return candidate.hwnd != nullptr && candidate.profile == game.profile;
          });
      if (candidates != 1 || !state->takeovers.TakeOpportunity(game.identity())) continue;
    }
    UiLog(std::wstring(recovering ? L"crash-recovery: restarting host for " : L"auto-takeover: starting host for ") +
          profile.name + L" pid=" + std::to_wstring(game.pid));
    StartHostForGame(state, game, /*automatic=*/true);
    return;
  }
}

void RefreshLayoutStatus(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  const AppState::HostEntry* host = game && game->profile >= 0 ? FindGameHost(state, *game) : nullptr;
  if (host == nullptr || !host->controls_ready) {
    state->layout_status.Clear();
    if (state->shown_layout_status) SetStatus(state, L"");
    return;
  }
  const std::pair scope{game->identity(), host->pid};
  if (state->shown_layout_status && *state->shown_layout_status != scope) SetStatus(state, L"");
  const std::wstring key = !host->layout_key.empty() ? host->layout_key : state->library.profiles[game->profile].section;
  const auto path = wlp::app::LayoutFilePath(state->data_directory, key);
  if (state->layout_status.Observe(scope.first, scope.second, LastWriteTime(path)) && !state->view.error) {
    SetStatus(state, L"布局已保存。");
    state->shown_layout_status = scope;
  }
}

std::wstring AdminRequestPath() {
  return (std::filesystem::path(AppDataDirectory()) / L"admin-request.ini").wstring();
}

bool RunAdminScheduledTask() {
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  std::wstring command = L"schtasks.exe /Run /TN Galatea-AdminHost";
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  if (::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                       nullptr, &startup, &process) == FALSE) {
    return false;
  }
  ::CloseHandle(process.hThread);
  ::WaitForSingleObject(process.hProcess, 10000);
  DWORD exit_code = 1;
  ::GetExitCodeProcess(process.hProcess, &exit_code);
  ::CloseHandle(process.hProcess);
  return exit_code == 0;
}

// Starts a configured launcher through the elevated scheduled task: the broker
// then runs LaunchApplication() with the highest token, so starting a High-IL
// game launcher at boot does not show a UAC prompt.
bool LaunchAdminBrokerProgram(AppState* state, const Profile& profile) {
  wlp::app::AdminRequest req;
  req.action = L"launch";
  req.launch_exe = profile.launch;
  req.launch_args = profile.launch_args;
  if (!wlp::app::SaveAdminRequest(AdminRequestPath(), req)) {
    SetStatus(state, L"免确认启动失败");
    return false;
  }
  if (!RunAdminScheduledTask()) {
    UiLog(L"admin broker launch schtasks /Run failed");
    return false;
  }
  UiLog(L"admin broker launch requested profile=" + profile.section);
  SetStatus(state, L"正在启动 " + profile.name);
  return true;
}
bool LaunchProfile(AppState* state, const Profile& profile, bool automatic) {
  if (profile.launch.empty()) {
    SetStatus(state, L"请先选择启动程序");
    return false;
  }
  if (!wlp::app::ExecutableFile(profile.launch)) {
    BeginInstallationScan(state);
    SetStatus(state, L"启动路径失效，请刷新或重新选择程序");
    return false;
  }
  state->startup_launches.Consume(profile.section);
  if (profile.admin) {
    if (state->pending_admin) {
      SetStatus(state, L"已有管理员任务正在处理，请稍候");
      return false;
    }
    if (AdminBrokerTaskAvailable() && LaunchAdminBrokerProgram(state, profile)) return true;
    if (automatic) {
      SetStatus(state, L"未能自动启动 " + profile.name + L"，可手动启动");
      return false;
    }
  }
  const std::filesystem::path launch_path(profile.launch);
  const std::wstring directory = launch_path.parent_path().wstring();
  SHELLEXECUTEINFOW execute{};
  execute.cbSize = sizeof(execute);
  execute.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI;
  execute.lpVerb = profile.admin ? L"runas" : L"open";
  execute.lpFile = profile.launch.c_str();
  execute.lpParameters = profile.launch_args.empty() ? nullptr : profile.launch_args.c_str();
  execute.lpDirectory = directory.c_str();
  execute.nShow = SW_SHOWNORMAL;
  if (::ShellExecuteExW(&execute) == FALSE) {
    SetStatus(state, L"启动失败：" + profile.name + L"（错误 " + std::to_wstring(::GetLastError()) + L"）");
    return false;
  }
  if (execute.hProcess != nullptr) ::CloseHandle(execute.hProcess);
  UiLog(L"LaunchProfile " + profile.name + L" path=" + profile.launch);
  SetStatus(state, L"正在启动 " + profile.name + L"。");
  return true;
}

std::optional<std::vector<bool>> RunningProfiles(const AppState* state) {
  const HANDLE processes = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (processes == INVALID_HANDLE_VALUE) return std::nullopt;
  std::vector<bool> running(state->library.profiles.size(), false);
  PROCESSENTRY32W process{};
  process.dwSize = sizeof(process);
  for (BOOL found = ::Process32FirstW(processes, &process); found;
       found = ::Process32NextW(processes, &process)) {
    for (size_t i = 0; i < state->library.profiles.size(); ++i) {
      const auto& profile = state->library.profiles[i];
      const std::wstring& exe = ExecutableMatches(profile.launch, profile.exe) ? profile.launch : profile.exe;
      if (!state->library.profiles[i].enabled || running[i] || exe.empty() ||
          !EqualNoCase(process.szExeFile, wlp::app::ExeBasename(exe)))
        continue;
      if (exe.find_first_of(L"\\/:") == std::wstring::npos) {
        running[i] = true;
        continue;
      }
      const HANDLE handle = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process.th32ProcessID);
      std::wstring image;
      if (handle != nullptr) {
        image = ProcessImagePath(handle);
        ::CloseHandle(handle);
      }
      // An inaccessible process with the same executable name may already be the game.
      running[i] = image.empty() || ExecutableMatches(image, exe);
    }
  }
  const DWORD error = ::GetLastError();
  ::CloseHandle(processes);
  if (error != ERROR_NO_MORE_FILES) return std::nullopt;
  return running;
}

void StartConfiguredGames(AppState* state) {
  if (!state->startup_pending) return;
  state->startup_pending = false;
  if (state->closing || state->boss_hidden) return;

  const auto running = RunningProfiles(state);
  if (!running) {
    SetStatus(state, L"无法检查登录时的运行进程，已跳过自动启动游戏。");
    UiLog(L"startup launch skipped: process enumeration failed");
    return;
  }
  for (size_t i = 0; i < state->library.profiles.size(); ++i) {
    const Profile& profile = state->library.profiles[i];
    if (!profile.enabled || !state->startup_launches.TakeOpportunity(
                                profile.section, profile.auto_launch,
                                !profile.launch.empty() && !profile.exe.empty(), (*running)[i]))
      continue;
    UiLog(L"login startup: " + profile.name);
    (void)LaunchProfile(state, profile, /*automatic=*/true);
  }
}

void LaunchSelected(AppState* state) {
  const auto* game = SelectedGame(state);
  if (!game || game->hwnd || game->profile < 0 || state->launching.contains(game->profile)) return;
  const int selected = game->profile;
  const Profile profile = state->library.profiles[selected];
  const auto running = RunningProfiles(state);
  if (!running || (*running)[selected]) {
    RefreshGames(state, false);
    SetStatus(state, running ? L"检测到游戏进程，请等待窗口出现。" : L"无法确认游戏进程，稍后再试。");
    return;
  }
  state->launching.emplace(selected, ::GetTickCount64() + 30000);
  RefreshLive(state, true);
  if (!LaunchProfile(state, profile)) state->launching.erase(selected);
  RefreshLive(state, true);
}

std::vector<std::wstring> PickProgramFiles(AppState* state, const std::wstring& title,
                                           const std::wstring& initial, bool multiple, HWND owner = nullptr) {
  Microsoft::WRL::ComPtr<IFileOpenDialog> picker;
  if (FAILED(
          ::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&picker)))) {
    SetStatus(state, L"无法打开文件选择器。");
    return {};
  }
  const COMDLG_FILTERSPEC filters[] = {{L"应用程序 (*.exe)", L"*.exe"}};
  picker->SetFileTypes(1, filters);
  picker->SetTitle(title.c_str());
  FILEOPENDIALOGOPTIONS options = FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM |
                                  FOS_DONTADDTORECENT | FOS_NOCHANGEDIR | FOS_NODEREFERENCELINKS;
  if (multiple) options |= FOS_ALLOWMULTISELECT;
  picker->SetOptions(options);
  if (!initial.empty()) picker->SetFileName(initial.c_str());
  const HRESULT hr = picker->Show(owner ? owner : state->window);
  if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || state->closing || !::IsWindow(state->window)) return {};
  Microsoft::WRL::ComPtr<IShellItemArray> items;
  DWORD count = 0;
  if (FAILED(hr) || FAILED(picker->GetResults(&items)) || FAILED(items->GetCount(&count)) || !count) {
    SetStatus(state, L"无法读取所选的应用程序。");
    return {};
  }
  std::vector<std::wstring> paths;
  for (DWORD i = 0; i < count; ++i) {
    Microsoft::WRL::ComPtr<IShellItem> file;
    PWSTR raw = nullptr;
    if (SUCCEEDED(items->GetItemAt(i, &file)) && SUCCEEDED(file->GetDisplayName(SIGDN_FILESYSPATH, &raw)) &&
        raw)
      paths.emplace_back(raw);
    ::CoTaskMemFree(raw);
  }
  if (paths.empty()) SetStatus(state, L"无法读取所选的应用程序。");
  return paths;
}

std::optional<std::wstring> PickExecutable(AppState* state, const std::wstring& title,
                                           const std::wstring& initial = {}, HWND owner = nullptr) {
  const auto files = PickProgramFiles(state, title, initial, false, owner);
  if (files.empty()) return std::nullopt;
  if (!IsGameExecutable(files[0]) || !wlp::app::ExecutableFile(files[0])) {
    SetStatus(state, L"请选择有效的程序（.exe）。");
    return std::nullopt;
  }
  return files[0];
}

bool BusyProfile(const AppState* s, int index);

// A custom profile is keyed by its absolute image path. Stage per-instance
// files without replacing a different game's data. Keep the originals until
// the profile document has been replaced successfully.
bool RelocateCustomGame(AppState* s, int index, const std::wstring& original_key,
                        const std::wstring& image, const std::wstring& name, bool auto_attach) {
  using namespace wlp::app;
  if (s->closing || index < 0 || index >= static_cast<int>(s->library.profiles.size())) return false;
  const auto& original = s->library.profiles[index];
  if (!original.enabled || original.section != original_key || !IsCustomKey(original_key) ||
      original_key != CustomKey(original.exe) || !IsGameExecutable(image) || !ExecutableFile(image)) {
    SetStatus(s, L"程序或游戏记录已更改，请重新选择");
    return false;
  }
  if (BusyProfile(s, index)) {
    SetStatus(s, L"请先停止壁纸或等待启动完成");
    return false;
  }
  FlushVolume(s);
  CancelPlacement(s);
  const auto key = CustomKey(image);
  const bool changing = !ExecutableMatches(original.exe, image);
  if ((changing && key == original_key) ||
      std::any_of(s->library.profiles.begin(), s->library.profiles.end(), [&](const Profile& other) {
        return &other != &original && (EqualNoCase(key, other.section) ||
               (!other.launch.empty() && EqualNoCase(image, other.launch)));
      })) {
    SetStatus(s, L"此程序已有游戏记录，无法合并设置");
    return false;
  }
  std::vector<IniSection> sections;
  if (!LoadIniDocument(s->profile_path, &sections)) {
    SetStatus(s, L"无法读取游戏设置，路径未更改");
    return false;
  }
  auto* source = FindIniSection(&sections, original_key);
  if (!source || !EqualNoCase(IniGetValue(sections, original_key, L"exe", L""), original.exe) ||
      (changing && FindIniSection(&sections, key))) {
    SetStatus(s, L"游戏记录已更改或路径冲突，请重开面板");
    return false;
  }
  Profile updated = original;
  updated.section = source->name = key;
  updated.launch = updated.exe = image;
  updated.name = name;
  updated.auto_attach = auto_attach;
  updated.installation.reset();
  SetIniValue(sections, key, L"exe", image);
  SetIniValue(sections, key, L"launch", image);
  SetIniValue(sections, key, L"name", name);
  SetIniValue(sections, key, L"auto_attach", auto_attach ? L"1" : L"0");
  using Path = std::filesystem::path;
  std::vector<std::pair<Path, Path>> staged;
  const auto stage = [&](const Path& from, const Path& to) {
    const DWORD attr = ::GetFileAttributesW(from.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) return ::GetLastError() == ERROR_FILE_NOT_FOUND;
    if ((attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !::CopyFileW(from.c_str(), to.c_str(), TRUE)) return false;
    staged.emplace_back(from, to);
    return true;
  };
  bool copied = true;
  for (unsigned slot = 0; changing && copied && slot < kLayoutSlotCount; ++slot) {
    const auto from = SlotLayoutKey(original_key, slot);
    const auto to = SlotLayoutKey(key, slot);
    copied = stage(LayoutFilePath(s->data_directory, from), LayoutFilePath(s->data_directory, to)) &&
             stage(WindowPositionFilePath(s->data_directory, from), WindowPositionFilePath(s->data_directory, to));
  }
  const bool saved = copied && SaveIniDocument(s->profile_path, sections);
  for (const auto& [from, to] : staged) {
    if (!::DeleteFileW((saved ? from : to).c_str()))
      UiLog(L"could not remove redundant layout copy after profile relocation");
  }
  if (!saved) {
    SetStatus(s, copied ? L"无法保存新路径，已保留原设置" : L"无法迁移布局，请检查文件冲突或目录权限");
    return false;
  }
  s->library.profiles[index] = std::move(updated);
  RefreshGames(s, false, true);
  SyncSelectedControls(s);
  SyncActionButtons(s);
  RefreshLive(s, true);
  BeginInstallationScan(s);
  SetStatus(s, L"已更新程序，原有设置和布局已保留");
  return true;
}

void ChooseProgram(AppState* state) {
  const auto* game = SelectedGame(state);
  if (!game || game->profile < 0) return;
  const int index = game->profile;
  const Profile before = state->library.profiles[index];
  const auto result = PickExecutable(state, L"选择 " + before.name + L" 的启动程序", before.launch);
  if (!result) return;
  const auto& path = *result;
  const auto* current = SelectedGame(state);
  if (!current || current->profile != index || state->closing ||
      state->library.profiles[index].section != before.section) return;
  if (wlp::app::IsCustomKey(before.section)) {
    RelocateCustomGame(state, index, before.section, path, before.name, before.auto_attach);
    return;
  }
  const auto exe = std::filesystem::path(path);
  const bool same = EqualNoCase(exe.filename().wstring(), wlp::app::ExeBasename(before.exe));
  const bool same_launcher =
      !before.launch.empty() && EqualNoCase(exe.filename().wstring(), wlp::app::ExeBasename(before.launch));
  if (!EqualNoCase(exe.extension().wstring(), L".exe") || (!same && !same_launcher)) {
    SetStatus(state, L"请选择 " + std::wstring(wlp::app::ExeBasename(before.exe)) +
                         L" 或当前配置的启动器。未保存任何修改。");
    return;
  }
  const auto* preset = wlp::app::CatalogGame(before.section);
  if (same && preset && !ExecutableMatches(path, before.launch) &&
      !wlp::app::MatchesInstallation(*preset, path)) {
    SetStatus(state, L"未能识别为 " + before.name + L"。其他程序请用侧栏 ＋ 添加。");
    return;
  }
  if (!same_launcher && !before.launch_args.empty()) {
    SetStatus(state, L"启动器附带专用参数，请在配置目录的 ui-profiles.ini 中一并修改。");
    return;
  }
  auto profile = state->library.profiles[index];
  profile.launch = path;
  profile.installation.reset();
  if (!SaveProfile(state, profile)) {
    SetStatus(state, L"无法保存启动路径。");
    return;
  }
  state->library.profiles[index] = std::move(profile);
  RefreshLive(state, true);
  BeginInstallationScan(state);
  SetStatus(state, L"已保存 " + before.name + L" 的启动程序。");
}

void SelectRegisteredGame(AppState* s, int index, const GameWindow* observed) {
  RefreshGames(s, false);
  for (size_t i = 0; i < s->games_list.size(); ++i) {
    const auto& game = s->games_list[i];
    if (game.profile != index || (observed && observed->identity() != game.identity())) continue;
    ::SendMessageW(s->games, LB_SETCURSEL, i, 0);
    break;
  }
  SyncSelectedControls(s);
  Visit(s, Page::Home);
  SyncActionButtons(s);
  RefreshLive(s, true);
}

struct RegistrationBatch {
  int selected = -1;
  size_t accepted = 0;
  size_t added = 0;
};

// Only update library metadata here. Choosing a program must not launch it or
// transfer a running window onto the desktop without a separate decision.
bool RegisterGame(AppState* s, const std::wstring& image, const GameWindow* observed = nullptr,
                  RegistrationBatch* batch = nullptr) {
  if (s->closing || !IsGameExecutable(image) ||
      (observed && (!ExecutableMatches(observed->exe, image) || !WindowStillMatches(observed->identity())))) {
    SetStatus(s, L"找不到该游戏窗口或程序，请重新选择。");
    return false;
  }
  FlushVolume(s);
  CancelPlacement(s);
  const auto key = wlp::app::CustomKey(image);
  int index = -1;
  for (size_t i = 0; i < s->library.profiles.size(); ++i) {
    const auto& saved = s->library.profiles[i];
    if (EqualNoCase(key, saved.section) && !ExecutableMatches(image, saved.exe)) {
      SetStatus(s, L"游戏标识与另一条记录冲突。原配置已保留。");
      return false;
    }
    if (!ExecutableMatches(image, saved.exe)) continue;
    if (wlp::app::IsCustomKey(saved.section)) {
      index = static_cast<int>(i);
      break;
    }
    if (observed && !MatchesWindowShape(saved, observed->window_class, observed->title)) continue;
    // The + menu accepts unrelated programs even when a game's basename is
    // reused. They get a separate, non-elevated, manual-only profile.
    const auto* preset = wlp::app::CatalogGame(saved.section);
    if (ExecutableMatches(image, saved.launch) ||
        (preset && CanDiscover(saved) && !wlp::app::ExecutableFile(saved.launch) &&
         wlp::app::MatchesInstallation(*preset, image)))
      index = static_cast<int>(i);
  }
  const bool existing = index >= 0 && s->library.profiles[index].enabled;
  Profile p;
  if (index >= 0) {
    p = s->library.profiles[index];
  } else {
    p.section = key;
    p.exe = p.launch = image;
    p.name = std::filesystem::path(image).stem().wstring();
    p.window_class.clear();
    p.auto_attach = false;
  }
  // Use the process image as the persistent name. A window title can contain
  // account names or transient document titles, and often changes while playing.
  const bool custom = wlp::app::IsCustomKey(p.section);
  if (custom && observed) {
    if (observed->window_class.find_first_of(L"\r\n") != std::wstring::npos) return false;
    p.window_class = observed->window_class;
  }
  if (!p.enabled) {
    p.enabled = true;
    p.auto_launch = p.auto_attach = false;
  }
  bool update = !existing || (custom && p.window_class != s->library.profiles[index].window_class);
  if (!custom && !ExecutableMatches(image, p.launch)) {
    p.launch = image;
    p.installation.reset();
    update = true;
  }
  if (update && !SaveProfile(s, p)) {
    SetStatus(s, L"无法保存游戏，请检查配置目录。");
    return false;
  }
  if (index < 0) {
    index = static_cast<int>(s->library.profiles.size());
    s->library.profiles.push_back(p);
  } else {
    s->library.profiles[index] = p;
  }
  if (batch) {
    batch->selected = index;
    ++batch->accepted;
    if (!existing) ++batch->added;
    return true;
  }
  SelectRegisteredGame(s, index, observed);
  if (update || !p.installation) BeginInstallationScan(s);
  SetStatus(s, existing ? L"已选中 " + p.name : L"已添加 " + p.name + L"，可在游戏设置中调整选项。");
  return true;
}

void RegisterFiles(AppState* s, const std::vector<std::wstring>& files) {
  if (s->closing || files.empty()) return;
  RegistrationBatch batch;
  for (const auto& file : files) {
    if (!IsGameExecutable(file) || !wlp::app::ExecutableFile(file)) continue;
    if (files.size() == 1) {
      RegisterGame(s, file);
      return;
    }
    RegisterGame(s, file, nullptr, &batch);
  }
  const auto [index, accepted, added] = batch;
  if (!accepted) {
    SetStatus(s, L"未添加程序，请选择或拖入有效的 .exe 文件。");
    return;
  }
  SelectRegisteredGame(s, index, nullptr);
  BeginInstallationScan(s);
  std::wstring message = L"已添加 " + std::to_wstring(added) + L" 个程序";
  if (accepted > added) message += L"，已有 " + std::to_wstring(accepted - added) + L" 个";
  if (files.size() > accepted) message += L"，跳过 " + std::to_wstring(files.size() - accepted) + L" 个";
  SetStatus(s, message + L"。");
}

void DropPrograms(AppState* s, HDROP drop) {
  const UINT count = ::DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
  std::vector<std::wstring> files;
  for (UINT i = 0; i < count; ++i) {
    const UINT length = ::DragQueryFileW(drop, i, nullptr, 0);
    if (!length || length >= 32768) continue;
    std::wstring file(static_cast<size_t>(length) + 1, L'\0');
    if (::DragQueryFileW(drop, i, file.data(), length + 1) != length) continue;
    file.resize(length);
    files.push_back(std::move(file));
  }
  ::DragFinish(drop);
  RegisterFiles(s, files);
}

bool BusyProfile(const AppState* s, int index) {
  return s->launching.contains(index) || (s->pending_admin && s->pending_admin->game.profile == index) ||
         std::any_of(s->games_list.begin(), s->games_list.end(), [&](const GameWindow& game) {
           return game.profile == index && s->hosts.contains(game.hwnd);
         });
}

struct LibraryEdit {
  std::wstring name;
  bool auto_attach = false;
  bool busy = false;
  bool automatic = false;
  bool dark = true;
  HBRUSH bg = nullptr;
  HBRUSH edit_bg = nullptr;
  AppState* state = nullptr;
  std::wstring image;
  std::wstring original_key;
};

INT_PTR CALLBACK LibraryDialog(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_INITDIALOG) {
    auto* edit = reinterpret_cast<LibraryEdit*>(lp);
    ::SetWindowLongPtrW(window, DWLP_USER, lp);
    if (edit->dark) {
      const BOOL dark = TRUE;
      ::DwmSetWindowAttribute(window, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
      edit->bg = ::CreateSolidBrush(kPanelBackground);
      edit->edit_bg = ::CreateSolidBrush(kFieldBackground);
    }
    ::SendDlgItemMessageW(window, 302, EM_SETLIMITTEXT, 64, 0);
    ::SetDlgItemTextW(window, 302, edit->name.substr(0, 64).c_str());
    ::CheckDlgButton(window, 303, edit->auto_attach ? BST_CHECKED : BST_UNCHECKED);
    ::EnableWindow(::GetDlgItem(window, 304), !edit->busy);
    ::EnableWindow(::GetDlgItem(window, 306), !edit->busy);
    ::SetDlgItemTextW(window, 307, edit->image.c_str());
    if (edit->automatic) ::SetDlgItemTextW(window, 305, L"全局自动接管已开启，勾选后启动将自动设为壁纸。");
    return TRUE;
  }
  auto* edit = reinterpret_cast<LibraryEdit*>(::GetWindowLongPtrW(window, DWLP_USER));
  if (msg == WM_NCDESTROY && edit) {
    if (edit->bg) ::DeleteObject(edit->bg);
    if (edit->edit_bg) ::DeleteObject(edit->edit_bg);
    edit->bg = edit->edit_bg = nullptr;
    return FALSE;
  }
  if (edit && edit->dark &&
      (msg == WM_CTLCOLORDLG || msg == WM_CTLCOLORSTATIC || msg == WM_CTLCOLORBTN || msg == WM_CTLCOLOREDIT)) {
    const HDC dc = reinterpret_cast<HDC>(wp);
    const bool is_edit = msg == WM_CTLCOLOREDIT;
    ::SetTextColor(dc, kPanelForeground);
    ::SetBkColor(dc, is_edit ? kFieldBackground : kPanelBackground);
    return reinterpret_cast<INT_PTR>(is_edit ? edit->edit_bg : edit->bg);
  }
  if (msg != WM_COMMAND) return FALSE;
  if (!edit) return FALSE;
  switch (LOWORD(wp)) {
    case IDOK: {
      wchar_t name[65]{};
      ::GetDlgItemTextW(window, 302, name, 65);
      const auto value = TrimCopy(name);
      if (value.empty() || IS_HIGH_SURROGATE(value.back()) ||
          std::any_of(value.begin(), value.end(), [](wchar_t ch) { return ch < 32; })) {
        ::SetDlgItemTextW(window, 305, L"请填写有效的单行名称");
        ::SetFocus(::GetDlgItem(window, 302));
        return TRUE;
      }
      edit->name = value;
      edit->auto_attach = ::IsDlgButtonChecked(window, 303) == BST_CHECKED;
      ::EndDialog(window, IDOK);
      return TRUE;
    }
    case 306: {
      if (edit->busy || !edit->state) return TRUE;
      if (auto file = PickExecutable(edit->state, L"选择游戏程序", edit->image, window)) {
        edit->image = *file;
        ::SetDlgItemTextW(window, 307, edit->image.c_str());
        ::SetDlgItemTextW(window, 305, L"点击保存后更新程序，保留设置和布局。");
      }
      return TRUE;
    }
    case 304: {
      if (edit->busy) return TRUE;
      const auto question =
          L"从列表移除「" + edit->name + L"」？\n\n游戏文件与布局会保留，自动启动和自动接管将关闭。";
      if (::MessageBoxW(window, question.c_str(), L"移除游戏", MB_ICONQUESTION | MB_YESNO | MB_DEFBUTTON2) ==
          IDYES)
        ::EndDialog(window, 304);
      return TRUE;
    }
    case IDCANCEL:
      ::EndDialog(window, IDCANCEL);
      return TRUE;
    default:
      return FALSE;
  }
}

bool UpdateLibraryEntry(AppState* s, int index, const LibraryEdit* edit) {
  const bool remove = edit == nullptr;
  if (s->closing || index < 0 || index >= static_cast<int>(s->library.profiles.size()) ||
      !s->library.profiles[index].enabled || !wlp::app::IsCustomKey(s->library.profiles[index].section))
    return false;
  if (edit && !edit->image.empty() && !ExecutableMatches(s->library.profiles[index].exe, edit->image))
    return RelocateCustomGame(s, index, edit->original_key, edit->image, edit->name, edit->auto_attach);
  if (remove && BusyProfile(s, index)) {
    SetStatus(s, L"请先停止壁纸或等待启动完成");
    return false;
  }
  FlushVolume(s);
  CancelPlacement(s);
  Profile p = s->library.profiles[index];
  if (remove) {
    p.auto_launch = p.auto_attach = p.enabled = false;
  } else {
    p.auto_attach = edit->auto_attach;
    p.name = edit->name;
  }
  if (!SaveProfile(s, p)) {
    SetStatus(s, L"游戏列表保存失败");
    return false;
  }
  s->library.profiles[index] = p;
  RefreshGames(s, false, true);
  SyncSelectedControls(s);
  SyncActionButtons(s);
  RefreshLive(s, true);
  SetStatus(s, remove             ? L"已移出列表，再次添加原路径可恢复设置"
               : !p.auto_attach   ? L"已保存 " + p.name
               : s->auto_takeover ? L"已保存 " + p.name + L"（允许自动接管）"
                                  : L"已保存，需在通用设置开启「自动接管游戏」");
  return true;
}

void ManageGame(AppState* s, int index, DLGPROC proc = LibraryDialog) {
  const auto& p = s->library.profiles[index];
  if (!wlp::app::IsCustomKey(p.section)) return;
  LibraryEdit edit{p.name, p.auto_attach, BusyProfile(s, index), s->auto_takeover, !s->view.high_contrast};
  edit.state = s;
  edit.image = p.exe;
  edit.original_key = p.section;
  const auto answer =
      ::DialogBoxParamW(s->instance, MAKEINTRESOURCEW(301), s->window, proc, reinterpret_cast<LPARAM>(&edit));
  if (s->closing || !::IsWindow(s->window)) return;
  if (index >= static_cast<int>(s->library.profiles.size()) ||
      s->library.profiles[index].section != edit.original_key) {
    SetStatus(s, L"游戏记录已更改，未保存修改");
    return;
  }
  if (answer == IDOK)
    UpdateLibraryEntry(s, index, &edit);
  else if (answer == 304)
    UpdateLibraryEntry(s, index, nullptr);
  else if (answer == -1)
    SetStatus(s, L"无法打开管理窗口");
}

struct LibraryWindows {
  const AppState* state;
  std::vector<GameWindow> games;
};

BOOL CALLBACK CollectLibraryWindow(HWND hwnd, LPARAM lp) {
  auto& query = *reinterpret_cast<LibraryWindows*>(lp);
  if (!::IsWindowVisible(hwnd) || ::GetWindow(hwnd, GW_OWNER) || ::GetShellWindow() == hwnd ||
      query.state->hosts.contains(hwnd) ||
      (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)))
    return TRUE;
  DWORD cloaked = 0;
  if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked)
    return TRUE;
  if (auto candidate = ReadGameWindow(query.state, hwnd, true);
      candidate && candidate->profile < 0 && !candidate->title.empty() && IsGameExecutable(candidate->exe)) {
    query.games.push_back(std::move(*candidate));
  }
  return TRUE;
}

std::wstring LibraryMenuLabel(std::wstring_view value) {
  std::wstring label;
  for (const auto ch : value) {
    if (label.size() >= 50 && !IS_LOW_SURROGATE(ch)) {
      label += L"…";
      break;
    }
    if (ch == L'&') label.push_back(ch);
    label.push_back(ch < 32 ? L' ' : ch);
  }
  return label;
}

void ShowLibraryMenu(AppState* s) {
  HMENU menu = ::CreatePopupMenu();
  if (!menu) return;
  const GameWindow current = SelectedGame(s) ? *SelectedGame(s) : GameWindow{};
  const bool temporary = current.profile < 0 && current.hwnd;
  if (temporary) ::AppendMenuW(menu, MF_STRING, 1, L"保存当前游戏");
  ::AppendMenuW(menu, MF_STRING, 2, L"选择 .exe 文件…");
  LibraryWindows query{s, {}};
  ::EnumWindows(CollectLibraryWindow, reinterpret_cast<LPARAM>(&query));
  if (temporary)
    std::erase_if(query.games, [&](const GameWindow& game) { return game.hwnd == current.hwnd; });
  if (!query.games.empty()) {
    if (const HMENU windows = ::CreatePopupMenu()) {
      for (size_t i = 0; i < query.games.size(); ++i) {
        const auto& game = query.games[i];
        const auto name = LibraryMenuLabel(game.title) + L"   ·   " +
                          LibraryMenuLabel(wlp::app::ExeBasename(game.exe)) + L"  (" +
                          std::to_wstring(game.pid) + L")";
        ::AppendMenuW(windows, MF_STRING, 100 + i, name.c_str());
      }
      if (!::AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(windows), L"从运行中的窗口添加"))
        ::DestroyMenu(windows);
    }
  }
  RECT r{};
  ::GetWindowRect(::GetDlgItem(s->window, kAddGameButton), &r);
  // With no window candidates, open the picker instead of a one-entry menu.
  const UINT cmd = !temporary && ::GetMenuItemCount(menu) == 1 && ::GetMenuItemID(menu, 0) == 2
                       ? 2u
                       : ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, r.left,
                                          r.bottom, 0, s->window, nullptr);
  ::DestroyMenu(menu);
  if (!cmd || s->closing || !::IsWindow(s->window)) return;
  if (cmd == 1 && temporary) {
    RegisterGame(s, current.exe, &current);
  } else if (cmd == 2) {
    RegisterFiles(s, PickProgramFiles(s, L"添加程序 · 可多选 .exe 文件", {}, true));
  } else if (cmd >= 100 && cmd - 100 < query.games.size()) {
    const auto& game = query.games[cmd - 100];
    RegisterGame(s, game.exe, &game);
  }
}

void ChooseMonitor(AppState* state) {
  const auto* game = SelectedGame(state);
  if (!game || game->profile < 0) return;
  const int index = game->profile;
  const auto monitors = state->screens;
  const auto monitor_ids = state->screen_ids;
  const int current_slot = ResolveProfileMonitorSlot(state, &state->library.profiles[index]);
  HMENU menu = ::CreatePopupMenu();
  if (!menu) return;
  for (size_t i = 0; i < monitors.size(); ++i) {
    const bool selected = static_cast<int>(i) == current_slot;
    ::AppendMenuW(menu, MF_STRING | (selected ? MF_CHECKED : 0), i + 1, monitors[i].c_str());
  }
  RECT r{};
  ::GetWindowRect(state->monitor, &r);
  const UINT choice = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, r.left, r.bottom,
                                       0, state->window, nullptr);
  ::DestroyMenu(menu);
  const auto* current = SelectedGame(state);
  if (!choice || choice > monitors.size() || !current || index != current->profile ||
      monitors != state->screens)
    return;
  auto p = state->library.profiles[index];
  p.monitor = static_cast<int>(choice) - 2;
  p.monitor_id = (p.monitor >= 0 && static_cast<size_t>(p.monitor + 1) < monitor_ids.size())
                     ? monitor_ids[static_cast<size_t>(p.monitor + 1)]
                     : std::wstring();
  if (!SaveProfile(state, p)) {
    SetStatus(state, L"显示器设置保存失败");
    return;
  }
  state->library.profiles[index] = std::move(p);
  state->saved_layout_key.clear();
  SyncMonitorCombo(state);
  RefreshLive(state, true);
  SetStatus(state, L"显示器已更改，下次设为壁纸生效");
}

void ResetSelectedLayout(AppState* state) {
  const GameWindow* game = SelectedGame(state);
  if (game == nullptr || game->profile < 0) {
    MessageBoxW(state->window, L"请先在列表里选择一个游戏。", L"Galatea", MB_OK);
    return;
  }
  const Profile& profile = state->library.profiles[game->profile];
  const std::wstring key = EffectiveLayoutKey(state, *game);
  const std::filesystem::path path = wlp::app::LayoutFilePath(state->data_directory, key);
  std::error_code error;
  const bool removed = std::filesystem::remove(path, error);
  UiLog(L"ResetSelectedLayout " + profile.name + L" key=" + key + L" removed=" + std::to_wstring(removed));
  state->saved_layout_key.clear();
  if (error) {
    SetStatus(state, L"清除 " + profile.name + L" 的布局失败");
  } else {
    SetStatus(state, removed ? L"已清除 " + profile.name + L" 的布局，下次恢复默认"
                             : profile.name + L" 已是默认布局");
  }
}

bool CanRestoreFromBoss(const AppState* state) {
  if (state->boss_hotkey.empty()) return false;
  // Tray-only startup may have had no visible status poll yet. Verify the
  // recovery shortcut against a live host at the time of hiding the panel.
  for (const auto& [hwnd, host] : state->hosts) {
    if (!host.controls_ready || host.restore_until || host.stop_sent ||
        ::WaitForSingleObject(host.process, 0) != WAIT_TIMEOUT || !WindowStillMatches(host.game))
      continue;
    HostHotkeyStatusSnapshot status;
    const auto path = wlp::app::HotkeyStatusFile(state->data_directory, host.pid);
    if (wlp::app::ReadHostHotkeyStatusFile(path.wstring(), &status) && status.boss.registered() &&
        EqualNoCase(status.boss.spec, state->boss_hotkey))
      return true;
  }
  return false;
}

void ToggleBossFromUi(AppState* state) {
  if (!CanRestoreFromBoss(state)) {
    SetStatus(state, L"老板键尚未就绪，无法隐藏窗口");
    return;
  }
  for (const auto& [game, entry] : state->hosts) {
    if (WindowStillMatches(entry.game) && SendHostAction(entry, HostAction::Boss) == ERROR_SUCCESS) {
      SetStatus(state, L"已切换隐藏/恢复状态");
      return;
    }
  }
  SetStatus(state, L"当前没有运行中的壁纸游戏");
}

std::optional<bool> SharedBossMode() {
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  return false;
#else
  const HANDLE event = ::OpenEventW(SYNCHRONIZE, FALSE, wlp::app::kBossActiveEvent);
  if (event == nullptr) return std::nullopt;
  const DWORD result = ::WaitForSingleObject(event, 0);
  ::CloseHandle(event);
  if (result == WAIT_OBJECT_0) return true;
  if (result == WAIT_TIMEOUT) return false;
  return std::nullopt;
#endif
}

void UpdateBossMode(AppState* state, bool hidden) {
  if (hidden == state->boss_hidden) return;
  state->boss_hidden = hidden;
  if (hidden) {
    state->visible_before_boss = ::IsWindowVisible(state->window) != FALSE;
    RemoveTrayIcon(state);
    ::ShowWindow(state->window, SW_HIDE);
  } else {
    AddTrayIcon(state);
    if (state->visible_before_boss) ::ShowWindow(state->window, SW_SHOWNOACTIVATE);
    state->visible_before_boss = false;
  }
  UiLog(hidden ? L"boss mode on" : L"boss mode off");
}

// ---------------------------------------------------------------------------
// Single instance: find/activate the existing control panel
// ---------------------------------------------------------------------------

struct PanelSearch {
  HWND hwnd = nullptr;
  DWORD pid = 0;
};

BOOL CALLBACK FindControlPanelProc(HWND hwnd, LPARAM param) {
  auto* search = reinterpret_cast<PanelSearch*>(param);
  wchar_t window_class[128]{};
  ::GetClassNameW(hwnd, window_class, static_cast<int>(std::size(window_class)));
  if (wcscmp(window_class, kWindowClass) != 0) return TRUE;
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (pid == ::GetCurrentProcessId()) return TRUE;
  search->hwnd = hwnd;
  search->pid = pid;
  return FALSE;
}

HWND FindControlPanelWindow() {
  PanelSearch search;
  ::EnumWindows(&FindControlPanelProc, reinterpret_cast<LPARAM>(&search));
  return search.hwnd;
}

// Shows the existing panel when the user explicitly launched the app again.
// If the existing panel is in boss mode it stays hidden (the host owns that
// state) and the second process just exits; either way there is one tray icon.
bool ActivateExistingInstance(HWND existing) {
  if (existing == nullptr || ::IsWindow(existing) == FALSE) return false;
  DWORD pid = 0;
  ::GetWindowThreadProcessId(existing, &pid);
  if (pid != 0) ::AllowSetForegroundWindow(pid);
  DWORD_PTR result = 0;
  const LRESULT delivered =
      ::SendMessageTimeoutW(existing, g_activate_message, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK, 2000, &result);
  if (delivered != 0 && result == 2) {
    UiLog(L"single-instance: existing panel is in boss mode; leaving it hidden");
    return true;
  }
  if (delivered != 0 && result == 1) {
    UiLog(L"single-instance: existing panel raised by activation message");
    return true;
  }
  if (SharedBossMode().value_or(false)) return true;
  // Old build without the activation handler: fall back to the documented
  // ShowWindow/SetForegroundWindow behaviour (this launch is user triggered).
  UiLog(L"single-instance: activation message not handled (delivered=" + std::to_wstring(delivered) +
        L"); falling back to ShowWindow");
  ::ShowWindow(existing, ::IsIconic(existing) != FALSE ? SW_RESTORE : SW_SHOWNORMAL);
  ::SetForegroundWindow(existing);
  return true;
}

// ---------------------------------------------------------------------------
// Hotkey saving with preflight + live reload across running hosts
// ---------------------------------------------------------------------------

void StopRecording(AppState* state) {
  const int id = state->view.recording;
  if (!id) return;
  state->view.recording = 0;
  Caption(state, id, L"录制");
  RequestPaint(state);
}

void ToggleRecording(AppState* state, int id) {
  const int previous = state->view.recording;
  StopRecording(state);
  if (previous == id) return;
  ::SetFocus(::GetDlgItem(state->window, id));
  state->view.recording = id;
  Caption(state, id, L"取消");
  SetStatus(state, L"");
}

bool CaptureShortcut(AppState* state, HWND control, UINT message, WPARAM wparam) {
  const int id = state->view.recording;
  if (!id || ::GetDlgItem(state->window, id) != control) return false;
  const bool boss = id == kRecordBoss;
  const bool keyboard = message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
  if (keyboard && (wparam == VK_ESCAPE || wparam == VK_TAB)) {
    StopRecording(state);
    return wparam == VK_ESCAPE;
  }
  ParsedHotkey key;
  key.ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
  key.shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
  key.alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
  if (keyboard) {
    key.virtual_key = static_cast<UINT>(wparam);
    if (key.virtual_key == VK_MENU || key.virtual_key == VK_SHIFT || key.virtual_key == VK_CONTROL)
      return true;
    if (KeyboardKeyToken(key.virtual_key) == L"?") return true;
    if (key.alt && key.virtual_key == VK_F4) return false;
  } else if (boss && message == WM_XBUTTONDOWN) {
    key.kind = HotkeyKind::MouseButton;
    key.mouse_button = GET_XBUTTON_WPARAM(wparam) == XBUTTON1 ? 4 : 5;
  } else if (boss && message == WM_MBUTTONDOWN) {
    key.kind = HotkeyKind::MouseButton;
    key.mouse_button = 3;
  } else if (boss && message == WM_MOUSEWHEEL) {
    key.kind = HotkeyKind::MouseWheel;
    key.wheel_delta = GET_WHEEL_DELTA_WPARAM(wparam);
  } else
    return false;
  const auto check = CheckHotkey(CanonicalHotkey(key), boss);
  StopRecording(state);
  if (!IsUsableHotkey(check)) {
    SetStatus(state, check.message);
    return true;
  }
  const HWND edit = ::GetDlgItem(state->window, kBossHotkeyEdit + (id - kRecordBoss));
  ::SetWindowTextW(edit, FriendlyKey(check.canonical).c_str());
  ::SetFocus(edit);
  ::SendMessageW(edit, EM_SETSEL, 0, -1);
  SetStatus(state, L"已录制，点「保存」生效");
  return true;
}

std::vector<PinTarget> PinTargets(const AppState* state) {
  using namespace wlp::interaction::detail;
  std::vector<PinTarget> games;
  for (const auto& [game, host] : state->hosts) {
    if (!host.controls_ready || host.restore_until || host.stop_sent ||
        ::WaitForSingleObject(host.process, 0) != WAIT_TIMEOUT || !WindowStillMatches(host.game))
      continue;
    const auto layer = FindHostLayer(host.pid);
    if (!layer) continue;
    const auto source = ::GetPropW(layer, live_snapshot_detail::kHostGameProperty);
    if (source && source != game) continue;
    const auto mode = reinterpret_cast<ULONG_PTR>(::GetPropW(layer, live_snapshot_detail::kHostModeProperty));
    if (mode == live_snapshot_detail::kHostNative) continue;
    games.push_back({game, layer, FloatingSurface(layer), PinRequested(layer)});
  }
  return games;
}

// Registered by the panel, never by each host. This keeps switching multiple
// games independent of launch order and works with mixed integrity levels.
void ReleasePanelKeys(AppState* s) {
  for (int i = 0; i < static_cast<int>(s->panel_bindings.size()); ++i) {
    if (s->panel_bindings[i]) ::UnregisterHotKey(s->window, kSinglePinKey + i);
    s->panel_bindings[i] = 0;
  }
  s->panel_keys_active = false;
  s->next_panel_key_retry = 0;
}

void SyncPanelKeys(AppState* s) {
  const bool active =
      !s->closing && !s->boss_hidden && std::any_of(s->hosts.begin(), s->hosts.end(), [](const auto& entry) {
        return entry.second.controls_ready && !entry.second.restore_until && !entry.second.stop_sent;
      });
  if (!active) {
    if (s->panel_keys_active) ReleasePanelKeys(s);
    return;
  }
  const auto now = ::GetTickCount64();
  if (s->panel_keys_active && (!s->next_panel_key_retry || now < s->next_panel_key_retry)) return;
  const bool retry = s->panel_keys_active;
  s->panel_keys_active = true;
  s->next_panel_key_retry = 0;
  const std::wstring* specs[] = {&s->pin_hotkey, &s->pin_all_hotkey, &s->pause_keyboard_hotkey};
  for (int i = 0; i < static_cast<int>(std::size(specs)); ++i) {
    const auto& spec = *specs[i];
    if (spec.empty() || s->panel_bindings[i]) continue;
    const auto parsed = CheckHotkey(spec, false);
    if (!IsUsableHotkey(parsed)) continue;
    const auto mods = HotkeyModifiers(parsed.parsed);
    const UINT key = parsed.parsed.virtual_key;
    if (::RegisterHotKey(s->window, kSinglePinKey + i, mods | MOD_NOREPEAT, key)) {
      s->panel_bindings[i] = MAKELPARAM(mods, key);
      if (retry) RequestPaint(s);
    } else {
      // Reassigning a host shortcut to the panel can race a pending live reload.
      s->next_panel_key_retry = now + (retry ? 3500 : 500);
      if (!retry) {
        SetStatus(s, FriendlyKey(spec) + L" 已被占用，请在快捷键页面更换");
        UiLog(L"could not register panel shortcut " + spec);
      }
    }
  }
  if (retry && !s->next_panel_key_retry && s->status_text.find(L"占用") != std::wstring::npos)
    SetStatus(s, L"快捷键已恢复可用");
}

void TogglePinnedGames(AppState* s, bool all) {
  if (s->closing || s->boss_hidden || s->view.recording || SharedBossMode().value_or(false)) return;
  const auto games = PinTargets(s);
  if (games.empty()) return;
  const auto* selected = SelectedGame(s);
  POINT at{};
  HWND surface = ::GetCursorPos(&at) ? ::GetAncestor(::WindowFromPoint(at), GA_ROOT) : nullptr;
  const HWND recipient =
      all ? nullptr
          : PinRecipient(games, selected ? selected->hwnd : nullptr, surface, ::GetShellWindow(), at);
  if (!all && !recipient) {
    SetStatus(s, L"请先选中或指向要置顶的游戏");
    return;
  }
  VisitPinChanges(games, all, recipient, [&](HWND game, bool pin) {
    const auto found = s->hosts.find(game);
    if (found == s->hosts.end()) return;
    const auto error = SendHostAction(found->second, pin ? HostAction::PinLayer : HostAction::UnpinLayer);
    if (error != ERROR_SUCCESS) SetStatus(s, HostActionError(error));
  });
  ArmLiveFeedback(s);
}

void ReportLoadedHotkeyState(AppState* state) {
  bool shown = false;
  for (const HotkeyField& field : kHotkeys) {
    const HotkeyCheck check = CheckHotkey(state->*(field.value), field.boss);
    if (TrimCopy(state->*(field.value)).empty()) {
      state->*(field.value) = L"";
      ::SetWindowTextW(state->*(field.edit), L"");
      continue;
    }
    if (!IsUsableHotkey(check)) {
      ::SetWindowTextW(state->*(field.edit), (state->*(field.value)).c_str());
      UiLog(std::wstring(L"invalid configured hotkey ") + field.key + L": " + check.message);
      if (!shown) {
        SetStatus(state, std::wstring(field.label) + L"无效：" + check.message);
        shown = true;
      }
      continue;
    }
    state->*(field.value) = check.canonical;
    ::SetWindowTextW(state->*(field.edit), FriendlyKey(check.canonical).c_str());
  }
}

void SaveAllHotkeys(AppState* state) {
  std::vector<HotkeyCheck> requested;
  std::set<std::wstring> combinations;
  const bool host_running = std::any_of(state->hosts.begin(), state->hosts.end(), [](const auto& pair) {
    return ::WaitForSingleObject(pair.second.process, 0) == WAIT_TIMEOUT;
  });
  const auto held_by_us = [&](const std::wstring& canonical) {
    for (const HotkeyField& existing : kHotkeys) {
      const bool active = existing.panel ? state->panel_keys_active : host_running;
      if (!active) continue;
      const HotkeyCheck cur = CheckHotkey(state->*(existing.value), existing.boss);
      if (IsUsableHotkey(cur) && EqualNoCase(cur.canonical, canonical)) return true;
    }
    return false;
  };
  for (const HotkeyField& field : kHotkeys) {
    wchar_t text[256]{};
    ::GetWindowTextW(state->*(field.edit), text, static_cast<int>(std::size(text)));
    if (wlp::app::TrimWideCopy(text).empty()) {
      requested.emplace_back();  // An explicitly empty INI value disables just this action.
      continue;
    }
    HotkeyCheck check = CheckHotkey(text, field.boss);
    if (!held_by_us(check.canonical)) ProbeHotkey(check);
    if (!IsUsableHotkey(check)) {
      SetStatus(state, std::wstring(field.label) + L"未保存：" + check.message);
      ::SetFocus(state->*(field.edit));
      ::MessageBeep(MB_ICONERROR);
      return;
    }
    if (!combinations.insert(check.canonical).second) {
      SetStatus(state, std::wstring(field.label) + L"与其他快捷键重复");
      ::SetFocus(state->*(field.edit));
      ::MessageBeep(MB_ICONERROR);
      return;
    }
    requested.push_back(std::move(check));
  }

  const HotkeyCheck& boss = requested.front();
  if (boss.result == HotkeyResult::Dangerous && boss.canonical != state->boss_hotkey) {
    const std::wstring question = L"老板键 " + FriendlyKey(boss.canonical) + L" 可能影响日常操作。\n\n" +
                                  boss.message + L"\n\n确定使用吗？";
    if (::MessageBoxW(state->window, question.c_str(), L"确认老板键",
                      MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) {
      SetStatus(state, L"已取消保存");
      return;
    }
  }

  std::vector<IniSection> sections;
  if (!wlp::LoadIniForUpdate(state->settings_path, &sections)) {
    SetStatus(state, L"无法读取 ui-settings.ini，快捷键未保存");
    return;
  }
  for (size_t i = 0; i < std::size(kHotkeys); ++i) {
    SetIniValue(sections, L"hotkeys", kHotkeys[i].key, requested[i].canonical);
  }
  if (!SaveIniDocument(state->settings_path, sections)) {
    SetStatus(state, L"快捷键保存失败，请检查配置目录权限");
    ::MessageBeep(MB_ICONERROR);
    return;
  }
  for (size_t i = 0; i < std::size(kHotkeys); ++i) {
    state->*(kHotkeys[i].value) = requested[i].canonical;
    ::SetWindowTextW(state->*(kHotkeys[i].edit), FriendlyKey(requested[i].canonical).c_str());
  }
  RefreshTrayTip(state);
  RefreshLive(state, true);
  ReleasePanelKeys(state);
  SyncPanelKeys(state);
  const auto result = SyncRunningHosts(state, HostAction::ReloadHotkeys);
  UiLog(L"saved shortcuts reloaded=" + std::to_wstring(result.sent) + L" failed=" +
        std::to_wstring(result.failed));
  if (state->next_panel_key_retry) {
    SetStatus(state, L"快捷键已保存，部分按键被占用，将自动重试");
  } else if (result.failed) {
    SetStatus(state, L"快捷键已保存，部分窗口同步失败，" + HostActionError(result.error));
  } else if (result.pending) {
    SetStatus(state, L"快捷键已保存，正在接管的窗口就绪后会自动同步");
  } else if (result.sent) {
    SetStatus(state, L"已保存并同步到运行中的壁纸");
  } else {
    SetStatus(state, L"快捷键已保存");
  }
}

void PollHostHotkeyStatus(AppState* state) {
  bool changed = false;
  for (const auto& [game, host] : state->hosts) {
    const auto path = wlp::app::HotkeyStatusFile(state->data_directory, host.pid);
    const auto updated = LastWriteTime(path);
    auto previous = state->host_hotkey_status.find(host.pid);
    if (updated == 0) {
      if (previous != state->host_hotkey_status.end()) state->host_hotkey_status.erase(previous);
      continue;
    }
    if (previous != state->host_hotkey_status.end() && previous->second.updated == updated) continue;
    HostHotkeyStatusSnapshot status;
    if (!wlp::app::ReadHostHotkeyStatusFile(path.wstring(), &status)) continue;
    status.updated = updated;
    if (previous == state->host_hotkey_status.end() || !(previous->second == status)) {
      changed = true;
      UiLog(L"host " + std::to_wstring(host.pid) + L" hotkeys: boss=" + status.boss.result + L"|" +
            status.boss.spec + L" layout=" + status.layout.result + L" focus=" + status.focus.result +
            L" interact=" + status.interact.result);
    }
    state->host_hotkey_status.insert_or_assign(host.pid, std::move(status));
  }
  if (!changed || state->host_hotkey_status.empty()) return;

  struct TrackedHotkey {
    const wchar_t* label;
    HostHotkeyEntryStatus HostHotkeyStatusSnapshot::* member;
    const std::wstring& configured;
  };
  const TrackedHotkey tracked[] = {
      {L"老板键", &HostHotkeyStatusSnapshot::boss, state->boss_hotkey},
      {L"编辑布局快捷键", &HostHotkeyStatusSnapshot::layout, state->layout_hotkey},
      {L"切回游戏快捷键", &HostHotkeyStatusSnapshot::focus, state->focus_hotkey},
      {L"鼠标交互快捷键", &HostHotkeyStatusSnapshot::interact, state->interact_hotkey},
  };
  for (const auto& item : tracked) {
    if (item.configured.empty()) continue;
    const HostHotkeyEntryStatus* registered = nullptr;
    const HostHotkeyEntryStatus* failure = nullptr;
    for (const auto& [pid, snap] : state->host_hotkey_status) {
      const auto& entry = snap.*(item.member);
      if (entry.result.empty() || entry.result == L"disabled") continue;
      if (entry.registered()) {
        registered = &entry;
        break;
      }
      if (!failure) failure = &entry;
    }
    if (!registered && failure) {
      SetStatus(state, HostHotkeyEntryStatusText(item.label, *failure));
      return;
    }
    if (registered && item.member == &HostHotkeyStatusSnapshot::boss && !registered->spec.empty() &&
        !EqualNoCase(registered->spec, item.configured)) {
      SetStatus(state, L"当前壁纸仍使用老板键 " + FriendlyKey(registered->spec) +
                           L"，新按键将在下次设为壁纸生效");
      return;
    }
  }
}

void OnTaskbarCreated(AppState* state) {
  UiLog(L"TaskbarCreated received (boss_hidden=" + std::wstring(state->boss_hidden ? L"1" : L"0") +
        L", tray_ready=" + std::wstring(state->tray_ready ? L"1" : L"0") + L")");
  // Explorer rebuilt its tray; our cached "ready" state is stale. Always force
  // a fresh NIM_ADD unless boss mode is supposed to keep the icon hidden.
  state->tray_ready = false;
  if (state->window != nullptr) ::KillTimer(state->window, kTrayRetryTimerId);
  state->tray_retry_count = 0;
  if (state->boss_hidden) {
    UiLog(L"TaskbarCreated: suppressed because boss mode is active");
    return;
  }
  if (state->closing) return;
  AddTrayIcon(state);
}

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------

// Native buttons and list items remain real tab stops with names. They blit
// from the same Direct2D frame as the parent for consistent clipping.
// Native edits keep their own text, selection, Chinese IME and caret.
void UpdatePanelFonts(AppState* state) {
  state->laid_out_size.reset();
  HIGHCONTRASTW contrast{sizeof(contrast), 0, nullptr};
  state->view.high_contrast = ::SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                              (contrast.dwFlags & HCF_HIGHCONTRASTON) != 0;
  BOOL animate = TRUE;
  ::SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animate, 0);
  state->animations = animate && !state->view.high_contrast;
  if (state->field_brush) ::DeleteObject(state->field_brush);
  state->field_brush =
      ::CreateSolidBrush(state->view.high_contrast ? ::GetSysColor(COLOR_WINDOW) : kPanelBackground);
  if (state->edit_brush) ::DeleteObject(state->edit_brush);
  state->edit_brush =
      ::CreateSolidBrush(state->view.high_contrast ? ::GetSysColor(COLOR_WINDOW) : kFieldBackground);
  const HFONT previous = state->panel_font;
  state->panel_font =
      ::CreateFontW(-DpiScale(state, 15), 0, 0, 0, FW_MEDIUM, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                    OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
  for (int id = kGamesList; id < kEndOfControls; ++id) {
    const auto child = ::GetDlgItem(state->window, id);
    if (!child) continue;
    ::SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(state->panel_font), FALSE);
    if (HotkeyEdit(id))
      ::SendMessageW(child, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(DpiScale(state, 14), DpiScale(state, 14)));
  }
  if (previous) ::DeleteObject(previous);
  ::SendMessageW(state->games, LB_SETITEMHEIGHT, 0, DpiScale(state, kGameRow));
  state->dirty = true;
}

void GatherPanel(AppState* state) {
  auto& v = state->view;
  const auto& layout = state->viewport.layout;
  RECT r{};
  ::GetClientRect(state->window, &r);
  v.width = r.right;
  v.height = r.bottom;
  v.scroll_x = state->scroll_x;
  v.scroll_y = state->scroll_y;
  v.top = std::max(0, static_cast<int>(::SendMessageW(state->games, LB_GETTOPINDEX, 0, 0)));
  v.maximized = ::IsZoomed(state->window) != FALSE;
  const auto focused = ::GetFocus();
  v.focus = 0;
  for (int id = kGamesList; id < kEndOfControls; ++id) {
    if (!layout.Visible(id)) continue;
    const auto child = ::GetDlgItem(state->window, id);
    if (!child) continue;
    if ((state->keyboard_focus || HotkeyEdit(id)) && child == focused) v.focus = id;
    auto& item = v.controls[ControlIndex(id)];
    item.enabled = ::IsWindowEnabled(child) != FALSE;
    if (OptionSwitch(id)) item.checked = ::SendMessageW(child, BM_GETCHECK, 0, 0) == BST_CHECKED;
  }
  if (const auto* profile = CurrentProfile(state)) {
    v.fullscreen = profile->fullscreen;
    v.default_interactive = profile->interactive;
    v.default_keyboard = profile->keyboard;
    v.auto_attach = profile->auto_attach;
  } else {
    v.fullscreen = true;
    v.default_interactive = true;
    v.default_keyboard = false;
    v.auto_attach = false;
  }
  v.auto_takeover = state->auto_takeover;
  v.shortcut = FriendlyKey(state->boss_hotkey, false);
  v.interact_shortcut = FriendlyKey(state->interact_hotkey, false);
  auto panel_key = [&](int index, const std::wstring& spec) {
    return !spec.empty() && state->panel_keys_active && !state->panel_bindings[index]
               ? std::wstring(L"快捷键已占用")
               : FriendlyKey(spec, false);
  };
  v.pin_shortcut = panel_key(0, state->pin_hotkey);
  v.pause_keyboard_shortcut = panel_key(2, state->pause_keyboard_hotkey);
  v.shortcuts_dirty = false;
  if (v.page == Page::Shortcuts) {
    for (const auto& field : kHotkeys) {
      wchar_t text[256]{};
      ::GetWindowTextW(state->*(field.edit), text, static_cast<int>(std::size(text)));
      if (FriendlyKey(state->*(field.value)) != text) {
        v.shortcuts_dirty = true;
        break;
      }
    }
  }
}

bool EnsureFrame(AppState* state) {
  if (!state->ready || state->suspended || state->rendering || state->closing || state->laying_out)
    return false;
  if (!state->dirty && state->scene.Frame()) return true;
  state->rendering = true;
  GatherPanel(state);
  const auto* damage = ::IsRectEmpty(&state->damage) ? nullptr : &state->damage;
  const bool ok = state->scene.Render(state->viewport.layout, state->view, state->dpi, damage);
  state->damage = {};
  state->rendering = false;
  state->dirty = !ok;
  return ok;
}

void PaintPart(AppState* state, HWND child, HDC dc, const RECT& paint) {
  if (state->suspended) return;
  POINT origin{};
  if (state->window != child) ::MapWindowPoints(child, state->window, &origin, 1);
  if (EnsureFrame(state)) {
    ::BitBlt(dc, paint.left, paint.top, paint.right - paint.left, paint.bottom - paint.top,
             state->scene.Frame(), origin.x + paint.left, origin.y + paint.top, SRCCOPY);
  } else {
    ::FillRect(dc, &paint, ::GetSysColorBrush(COLOR_WINDOW));
    ::DrawTextW(dc, L"Galatea  ·  正在准备画面…", -1, const_cast<RECT*>(&paint),
                DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  }
}

void Tween(AppState* state, int id) {
  ::KillTimer(state->window, kTweenTimer);
  state->view.progress = 1;
  state->view.animation = 0;
  if (!state->animations || state->suspended || !::IsWindowVisible(state->window)) return;
  state->view.animation = id;
  state->view.progress = 0;
  state->tween_start = ::GetTickCount64();
  ::SetTimer(state->window, kTweenTimer, 15, nullptr);
}

PanelScroll ScrollMetrics(const AppState* s) {
  const auto& area = s->viewport;
  return MeasureScroll(area.layout, s->laid_out_size ? s->laid_out_size->first : area.width, area.height,
                       s->dpi, s->scroll_y);
}

void PositionControls(AppState* state) {
  const auto& layout = state->viewport.layout;
  const int bottom = ScrollMetrics(state).bottom;
  const int top = FixedHeader(layout);
  const auto place = [&](HDWP batch, int id) {
    HWND child = ::GetDlgItem(state->window, id);
    if (!child) return batch;
    RECT r = ControlBounds(layout, id, state->scroll_x, state->scroll_y);
    const bool show = layout.Visible(id) && (FixedControl(id) || (r.bottom > top && r.top < bottom)) &&
                      ShortcutFits(layout, id, state->scroll_y, bottom);
    if (!show) {
      if ((::GetWindowLongPtrW(child, GWL_STYLE) & WS_VISIBLE) != 0) ::ShowWindow(child, SW_HIDE);
      return batch;
    }
    int w = r.right - r.left;
    int h = r.bottom - r.top;
    if (id == kGamesList) {
      const int rows = std::max(1, static_cast<int>(state->games_list.size()));
      h = std::min(h, rows * layout.row);
    }
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOREDRAW;
    const int x = r.left, y = r.top;
    if (batch)
      batch = ::DeferWindowPos(batch, child, nullptr, x, y, w, h, flags);
    else
      ::SetWindowPos(child, nullptr, x, y, w, h, flags);
    // Hide or clip scrolled native hit targets before they reach the title bar.
    if (!FixedControl(id)) {
      HRGN clip = (r.top < top || r.bottom > bottom)
                      ? ::CreateRectRgn(0, std::max(0, top - y), w, std::min(h, bottom - y))
                      : nullptr;
      if (!::SetWindowRgn(child, clip, FALSE) && clip) ::DeleteObject(clip);
    }
    return batch;
  };
  HDWP batch = ::BeginDeferWindowPos(static_cast<int>(kControlCount));
  for (int id = kGamesList; batch && id < kEndOfControls; ++id) batch = place(batch, id);
  if (!batch || !::EndDeferWindowPos(batch)) {
    for (int id = kGamesList; id < kEndOfControls; ++id) place(nullptr, id);
  }
  state->dirty = true;
}

void LayoutPanel(AppState* state) {
  if (state->laying_out || !state->games) return;
  RECT client{};
  if (!::GetClientRect(state->window, &client) || client.right <= 0 || client.bottom <= 0) return;
  const int bar_w = DpiScale(state, 12);
  const int bar_h = 0;
  const int full_width = client.right;
  const int full_height = client.bottom;
  const std::pair size{full_width, full_height};
  if (state->laid_out_size == size) return;
  state->laying_out = true;
  state->laid_out_size = size;
  auto& v = state->view;
  state->viewport =
      LayoutViewport(full_width, full_height, bar_w, bar_h, state->dpi, v.page, v.run, v.Context());
  ::SendMessageW(state->games, LB_SETITEMHEIGHT, 0, state->viewport.layout.row);
  SyncMixer(state, !state->dragging_volume);
  state->scroll_x =
      std::clamp(state->scroll_x, 0, std::max(0, state->viewport.layout.width - state->viewport.width));
  state->scroll_y = std::clamp(state->scroll_y, 0, ScrollMetrics(state).limit);
  PositionControls(state);
  state->laying_out = false;
  RequestPaint(state);
}

void ScrollTo(AppState* state, int axis, int position) {
  const auto& view = state->viewport;
  const int limit = axis == SB_VERT ? ScrollMetrics(state).limit : view.layout.width - view.width;
  position = std::clamp(position, 0, std::max(0, limit));
  auto& current = axis == SB_VERT ? state->scroll_y : state->scroll_x;
  if (current == position) return;
  current = position;
  state->laying_out = true;
  PositionControls(state);
  state->laying_out = false;
  RequestPaint(state);
}

void ScrollPanel(AppState* state, int axis, UINT action, int line_count = 1) {
  const auto& area = state->viewport;
  const auto scroll = ScrollMetrics(state);
  const bool vertical = axis == SB_VERT;
  const int page = vertical ? scroll.bottom - FixedHeader(area.layout) : area.width;
  const int step = DpiScale(state, 24) * line_count;
  int position = vertical ? state->scroll_y : state->scroll_x;
  switch (action) {
    case SB_LINEUP:
      position -= step;
      break;
    case SB_LINEDOWN:
      position += step;
      break;
    case SB_PAGEUP:
      position -= page;
      break;
    case SB_PAGEDOWN:
      position += page;
      break;
    case SB_TOP:
      position = 0;
      break;
    case SB_BOTTOM:
      position = vertical ? scroll.limit : area.layout.width - area.width;
      break;
    default:
      return;
  }
  ScrollTo(state, axis, position);
}

void RevealControl(AppState* state, int id) {
  const auto& layout = state->viewport.layout;
  const int top = FixedHeader(layout);
  const int bottom = ScrollMetrics(state).bottom;
  const auto& row = layout[ShortcutRecord(id)];
  if (row.top - state->scroll_y < top)
    ScrollTo(state, SB_VERT, row.top - top);
  else if (row.bottom - state->scroll_y > bottom)
    ScrollTo(state, SB_VERT, row.bottom - bottom + DpiScale(state, 6));
  if (layout[id].left - state->scroll_x < 0)
    ScrollTo(state, SB_HORZ, layout[id].left);
  else if (layout[id].right - state->scroll_x > state->viewport.width)
    ScrollTo(state, SB_HORZ, layout[id].right - state->viewport.width);
}

void ResizePanel(AppState* state, const RECT& requested, HMONITOR preferred = nullptr) {
  MONITORINFO monitor{sizeof(monitor), {}, {}, 0};
  const HMONITOR target = preferred ? preferred : ::MonitorFromRect(&requested, MONITOR_DEFAULTTONEAREST);
  const RECT rect =
      ::GetMonitorInfoW(target, &monitor) ? ClampToWorkArea(requested, monitor.rcWork) : requested;
  const bool already_laying_out = state->laying_out;
  state->laying_out = true;
  ::SetWindowPos(state->window, nullptr, rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top,
                 SWP_NOZORDER | SWP_NOACTIVATE);
  state->laying_out = already_laying_out;
  LayoutPanel(state);
}

void Visit(AppState* state, Page page) {
  const auto last = state->view.page;
  if (page == last) {
    ScrollTo(state, SB_VERT, 0);
    ScrollTo(state, SB_HORZ, 0);
    return;
  }
  if (last == Page::Home || last == Page::Profile) state->last_game_page = last;
  CancelPlacement(state);
  StopRecording(state);
  FlushVolume(state);
  if ((page == Page::Home || page == Page::Profile) && (last == Page::Home || last == Page::Profile)) {
    Tween(state, page == Page::Home ? kHomePage : kProfilePage);
  } else {
    ::KillTimer(state->window, kTweenTimer);
    state->view.animation = 0;
  }
  state->view.page = page;
  state->view.hover = 0;
  state->view.down = 0;
  state->view.hover_row = -1;
  state->view.hover_mute = -1;
  state->view.hover_path = false;
  state->scroll_x = 0;
  state->scroll_y = 0;
  state->laid_out_size.reset();
  if (page == Page::Profile) {
    // The login switch lives on Preferences. Read it once when opening a profile.
    state->view.controls[ControlIndex(kLoginCheck)].checked = IsAutostartEnabled();
  } else if (page == Page::Preferences) {
    ::SendDlgItemMessageW(state->window, kLoginCheck, BM_SETCHECK,
                          IsAutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
    ::SendDlgItemMessageW(state->window, kAutoTakeoverCheck, BM_SETCHECK,
                          state->auto_takeover ? BST_CHECKED : BST_UNCHECKED, 0);
  }
  SetStatus(state, L"");
  RefreshLive(state, true);
  LayoutPanel(state);
}

void PlayerVolumeAt(AppState* state, HWND control, int x, bool commit) {
  RECT client{};
  ::GetClientRect(control, &client);
  const int inset = DpiScale(state, kVolumeInset);
  const int width = std::max(1, static_cast<int>(client.right) - inset * 2);
  const int value = ::MulDiv(std::clamp(x - inset, 0, width), 100, width);
  QueueVolume(state, ::GetDlgCtrlID(control), value, commit);
}

void CancelPlacement(AppState* s) {
  ::KillTimer(s->window, kPlacementTimer);
  if (!s->placement) return;
  s->placement.reset();
  s->view.previewing = false;
  s->view.down = 0;
  if (::GetCapture() == ::GetDlgItem(s->window, kPreviewMap)) ::ReleaseCapture();
  RequestPaint(s);
}

MapProjection CurrentMap(const AppState* s) {
  RECT r = s->viewport.layout[kPreviewMap];
  ::OffsetRect(&r, -r.left, -r.top);
  return {r, s->view.live.canvas, s->dpi};
}

// A requested 1623 x 1014 tile can present as 1622 x 1014. Use the host's
// actual fit rules when comparing a placement to the layer's window region.
RECT PresentedPicture(RECT destination, SIZE source) {
  if (source.cx <= 0 || source.cy <= 0 || ::IsRectEmpty(&destination)) return destination;
  const wp::SizeU pixels{static_cast<uint32_t>(source.cx), static_cast<uint32_t>(source.cy)};
  return wlp::app::PictureLayout(destination, pixels).full;
}

void FinishPlacement(AppState* s) {
  if (!s->placement) return;
  const auto edit = *s->placement;
  const RECT desired = s->view.preview;
  CancelPlacement(s);
  if (::EqualRect(&desired, &edit.original.tile)) return;
  const auto* game = SelectedGame(s);
  const auto* host = game && game->identity() == edit.game ? FindGameHost(s, *game) : nullptr;
  const auto layer = host && host->pid == edit.host_pid ? FindHostLayer(host->pid) : nullptr;
  const auto now = layer && layer == edit.layer ? ReadLiveSnapshot(layer, game->hwnd) : LiveSnapshot{};
  const bool normal =
      now.mode == LiveMode::Wallpaper || now.mode == LiveMode::Disabled || now.mode == LiveMode::Popup;
  if (!layer || !normal || !WindowStillMatches(edit.game) || !now.has_tile ||
      !wlp::app::SameSize(now.canvas, edit.original.canvas) ||
      !wlp::app::SameSize(now.source, edit.original.source) || !::EqualRect(&now.tile, &edit.original.tile)) {
    SetStatus(s, L"画面已切换，刚才的调整未保存。");
    RefreshLive(s, true);
    return;
  }
  if (!wlp::app::PublishPanelPicture(s->window, host->pid, layer, now.canvas, desired)) {
    SetStatus(s, L"画面调整发送失败");
    return;
  }
  const auto result = SendHostAction(*host, HostAction::PlacePicture);
  if (result != ERROR_SUCCESS)
    SetStatus(s, L"画面调整失败：" + HostActionError(result));
  else {
    s->waiting_for_tile = std::pair{
        edit.game, wlp::interaction::detail::ReachablePicture(PresentedPicture(desired, now.source),
                                                              now.canvas, ::GetDpiForWindow(layer))};
    ArmLiveFeedback(s);
  }
}

void FillSelectedPicture(AppState* s) {
  if (s->view.page != Page::Home || s->boss_hidden || !s->view.live.has_tile) return;
  CancelPlacement(s);
  const auto* game = SelectedGame(s);
  const auto* host = game ? FindGameHost(s, *game) : nullptr;
  const auto layer = host ? FindHostLayer(host->pid) : nullptr;
  if (!layer || !host || !game || !WindowStillMatches(game->identity())) {
    SetStatus(s, L"该游戏未处于壁纸模式");
    return;
  }
  const auto real = ReadLiveSnapshot(layer, game->hwnd);
  const bool normal =
      real.mode == LiveMode::Wallpaper || real.mode == LiveMode::Disabled || real.mode == LiveMode::Popup;
  if (!normal || !real.has_tile || real.canvas.cx <= 0 || real.canvas.cy <= 0) {
    SetStatus(s, L"当前无法调整画面尺寸");
    RefreshLive(s, true);
    return;
  }
  const SIZE aspect = real.source.cx > 0 && real.source.cy > 0
                          ? real.source
                          : SIZE{real.tile.right - real.tile.left, real.tile.bottom - real.tile.top};
  const RECT full = PresentedPicture({0, 0, real.canvas.cx, real.canvas.cy}, aspect);
  UINT dpi = ::GetDpiForWindow(layer);
  if (!dpi) dpi = s->dpi;
  const RECT target = wlp::interaction::detail::ReachablePicture(full, real.canvas, dpi);
  if (::EqualRect(&target, &real.tile)) {
    SetStatus(s, L"画面已是铺满尺寸");
    return;
  }
  if (!wlp::app::PublishPanelPicture(s->window, host->pid, layer, real.canvas, full)) {
    SetStatus(s, L"画面调整发送失败");
    return;
  }
  const auto result = SendHostAction(*host, HostAction::PlacePicture);
  if (result != ERROR_SUCCESS) {
    SetStatus(s, L"画面调整失败：" + HostActionError(result));
    return;
  }
  s->waiting_for_tile = std::pair{game->identity(), target};
  ArmLiveFeedback(s);
}

void OpenExecutableFolder(AppState* s, const std::wstring& path) {
  if (path.empty()) return;
#ifdef WLP_UI_PRIVATE_DESKTOP_TEST
  (void)s;
  return;
#else
  if (!wlp::app::ExecutableFile(path)) {
    SetStatus(s, L"文件不存在，请重新选择程序");
    return;
  }
  const std::wstring params = L"/select,\"" + path + L"\"";
  ::ShellExecuteW(s->window, L"open", L"explorer.exe", params.c_str(), nullptr, SW_SHOWNORMAL);
#endif
}

void ShowGameContextMenu(AppState* s, int row, POINT screen) {
  if (row < 0 || row >= static_cast<int>(s->games_list.size())) return;
  if (row != s->view.selected) {
    ::SendMessageW(s->games, LB_SETCURSEL, static_cast<WPARAM>(row), 0);
    FlushVolume(s);
    SetStatus(s, L"");
    SyncSelectedControls(s);
    RefreshLive(s, true);
    RequestPaint(s);
  }
  const auto* game = SelectedGame(s);
  if (!game) return;
  HMENU menu = ::CreatePopupMenu();
  if (!menu) return;
  const auto& v = s->view;
  const bool active = v.run == RunState::Active;
  const bool native = active && v.live.mode == LiveMode::Native;
  const bool editing = active && v.live.mode == LiveMode::Editing;
  if (v.run == RunState::Offline) {
    const bool ready = !v.path.empty() && !v.path_missing;
    ::AppendMenuW(menu, MF_STRING | (v.launching ? MF_GRAYED : 0), 1, ready ? L"启动游戏" : L"选择启动程序…");
  } else if (v.run == RunState::Running) {
    ::AppendMenuW(menu, MF_STRING, 2, L"设为壁纸");
  } else if (active && !v.restoring) {
    ::AppendMenuW(menu, MF_STRING, 3, native ? L"切回壁纸" : L"切回游戏");
    if (!native && !editing) {
      ::AppendMenuW(menu, MF_STRING | (v.live.pinned ? MF_CHECKED : 0), 4, L"始终置顶");
      ::AppendMenuW(menu,
                    MF_STRING | (v[kInteractButton].checked ? MF_CHECKED : 0) |
                        (v[kInteractButton].enabled ? 0 : MF_GRAYED),
                    5, L"鼠标交互");
      ::AppendMenuW(menu,
                    MF_STRING | (v[kKeyboardButton].checked ? MF_CHECKED : 0) |
                        (v[kKeyboardButton].enabled ? 0 : MF_GRAYED),
                    12, L"键盘接管");
    }
    ::AppendMenuW(menu, MF_STRING, 6, L"停止壁纸");
  } else if (v.run == RunState::Starting && !v.restoring) {
    ::AppendMenuW(menu, MF_STRING, 6, L"取消接管");
  }
  if (::GetMenuItemCount(menu) > 0) ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, 7, L"游戏设置");
  if (game->profile >= 0 && wlp::app::IsCustomKey(s->library.profiles[game->profile].section))
    ::AppendMenuW(menu, MF_STRING, 8, L"管理游戏…");
  if (!v.path.empty() && !v.path_missing) ::AppendMenuW(menu, MF_STRING, 9, L"打开所在文件夹");
  if (s->hosts.size() > 1) {
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const auto targets = PinTargets(s);
    if (!targets.empty())
      ::AppendMenuW(menu, MF_STRING, 10, AllPinned(targets) ? L"全部放回桌面" : L"全部置顶");
    ::AppendMenuW(menu, MF_STRING, 11, L"停止全部壁纸");
  }
  const UINT cmd =
      ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, screen.x, screen.y, 0,
                       s->window, nullptr);
  ::DestroyMenu(menu);
  if (!cmd || s->closing || !::IsWindow(s->window)) return;
  switch (cmd) {
    case 1:
      if (v.path.empty() || v.path_missing) {
        ChooseProgram(s);
      } else {
        LaunchSelected(s);
      }
      break;
    case 2:
      StartSelected(s);
      SyncActionButtons(s);
      ArmLiveFeedback(s);
      break;
    case 3:
      RequestSelectedHostAction(s, HostAction::Focus);
      break;
    case 4:
      RequestSelectedHostAction(s, v.live.pinned ? HostAction::UnpinLayer : HostAction::PinLayer);
      break;
    case 5:
      RequestSelectedHostAction(
          s, v[kInteractButton].checked ? HostAction::DisablePassthrough : HostAction::EnablePassthrough);
      break;
    case 12:
      RequestSelectedHostAction(
          s, v[kKeyboardButton].checked ? HostAction::DisableKeyboard : HostAction::EnableKeyboard);
      break;
    case 6:
      StopSelected(s);
      SyncActionButtons(s);
      ArmLiveFeedback(s);
      break;
    case 7:
      Visit(s, Page::Profile);
      break;
    case 8:
      if (const auto* cur = SelectedGame(s);
          cur && cur->profile >= 0 && wlp::app::IsCustomKey(s->library.profiles[cur->profile].section))
        ManageGame(s, cur->profile);
      break;
    case 9:
      OpenExecutableFolder(s, s->view.path);
      break;
    case 10:
      TogglePinnedGames(s, true);
      break;
    case 11:
      StopAllHosts(s);
      SyncActionButtons(s);
      SetStatus(s, L"正在还原全部游戏窗口…");
      break;
  }
  RequestPaint(s);
}

bool BeginPlacement(AppState* s, POINT point, bool drag) {
  if (s->view.page != Page::Home || s->boss_hidden || !s->view.live.has_tile) return false;
  if (s->placement) {
    if (!drag) return !s->placement->drag;
    FinishPlacement(s);
  }
  if (s->waiting_for_tile) return false;
  const auto* game = SelectedGame(s);
  const auto* host = game ? FindGameHost(s, *game) : nullptr;
  const auto layer = host ? FindHostLayer(host->pid) : nullptr;
  if (!layer || !host || !game) return false;
  const auto real = ReadLiveSnapshot(layer, game->hwnd);
  if (!real.has_tile || !(real == s->view.live)) {
    RefreshLive(s, true);
    return false;
  }
  const auto projection = CurrentMap(s);
  if (drag && !::PtInRect(&projection.screen, point)) return false;
  UINT dpi = ::GetDpiForWindow(layer);
  if (!dpi) dpi = s->dpi;
  const auto initial = BeginMove(projection, real.tile, point, s->dpi, dpi);
  s->placement = AppState::Placement{game->identity(), host->pid, layer, real, initial, drag};
  s->view.previewing = true;
  s->view.preview = drag ? initial.At(projection.Canvas(point)) : real.tile;
  return true;
}

bool HandleMap(AppState* s, HWND window, UINT msg, WPARAM wp, LPARAM lp) {
  namespace geo = wlp::interaction::detail;
  const bool dragging = s->placement && s->placement->drag;
  const POINT point{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
  auto& v = s->view;
  switch (msg) {
    case WM_SETCURSOR: {
      if (!::IsWindowEnabled(window)) return false;
      POINT here{};
      ::GetCursorPos(&here);
      ::ScreenToClient(window, &here);
      const auto map = CurrentMap(s);
      const auto edge = dragging ? s->placement->start.resize : map.Corners(v.live.tile, here, s->dpi);
      const auto tile = map.Display(v.live.tile);
      const auto cursor = edge.horizontal && edge.vertical
                              ? (edge.horizontal == edge.vertical ? IDC_SIZENWSE : IDC_SIZENESW)
                          : (dragging || ::PtInRect(&tile, here)) ? IDC_SIZEALL
                          : ::PtInRect(&map.screen, here)         ? IDC_CROSS
                                                                  : IDC_ARROW;
      ::SetCursor(::LoadCursorW(nullptr, cursor));
      return true;
    }
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
      s->keyboard_focus = false;
      ::SetFocus(window);
      if (BeginPlacement(s, point, true)) {
        ::SetCapture(window);
        if (::GetCapture() != window) CancelPlacement(s);
        RequestPaint(s);
      }
      return true;
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
      if (dragging) {
        v.preview = s->placement->start.At(CurrentMap(s).Canvas(point));
        if (msg == WM_LBUTTONUP)
          FinishPlacement(s);
        else
          RequestPart(s, kPreviewMap);
        return true;
      }
      break;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
      if (dragging) CancelPlacement(s);
      break;
    case WM_MOUSEWHEEL:
    case WM_KEYDOWN: {
      if (dragging) return true;
      if (msg == WM_KEYDOWN && (wp == '0' || wp == VK_NUMPAD0)) {
        FillSelectedPicture(s);
        return true;
      }
      if (msg == WM_KEYDOWN && wp == 'C') {
        RequestSelectedHostAction(s, HostAction::Center);
        return true;
      }
      if (msg == WM_KEYDOWN && wp != VK_LEFT && wp != VK_RIGHT && wp != VK_UP && wp != VK_DOWN &&
          wp != VK_ADD && wp != VK_SUBTRACT && wp != VK_OEM_MINUS && wp != VK_OEM_PLUS)
        return false;
      POINT local = point;
      if (msg == WM_MOUSEWHEEL) {
        ::ScreenToClient(window, &local);
        const auto screen = CurrentMap(s).screen;
        if (!::PtInRect(&screen, local)) return false;
      }
      if (!BeginPlacement(s, local, false)) return true;
      const auto current = v.preview;
      const auto canvas = v.live.canvas;
      const UINT dpi = s->placement->start.target_dpi;
      if (msg == WM_KEYDOWN && wp >= VK_LEFT && wp <= VK_DOWN) {
        const int step = (::GetKeyState(VK_SHIFT) & 0x8000) ? 10 : 1;
        const POINT delta{wp == VK_LEFT    ? -step
                          : wp == VK_RIGHT ? step
                                           : 0,
                          wp == VK_UP     ? -step
                          : wp == VK_DOWN ? step
                                          : 0};
        v.preview = geo::DragTile(current, current, {0, 0}, delta, {}, canvas, dpi);
      } else {
        POINT anchor{(current.left + current.right) / 2, (current.top + current.bottom) / 2};
        if (msg == WM_MOUSEWHEEL) {
          const auto where = CurrentMap(s).Canvas(local);
          if (::PtInRect(&current, where)) anchor = where;
        }
        const int delta = msg == WM_MOUSEWHEEL                  ? GET_WHEEL_DELTA_WPARAM(wp)
                          : (wp == VK_ADD || wp == VK_OEM_PLUS) ? WHEEL_DELTA
                                                                : -WHEEL_DELTA;
        v.preview = geo::RoundTile(
            geo::ZoomTile(geo::PreciseTile(current), current, anchor, delta, canvas, dpi), canvas);
      }
      ::SetTimer(s->window, kPlacementTimer, 140, nullptr);
      RequestPart(s, kPreviewMap);
      return true;
    }
  }
  return false;
}

LRESULT CALLBACK NativePart(HWND child, UINT message, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR data) {
  auto* state = reinterpret_cast<AppState*>(data);
  const int id = ::GetDlgCtrlID(child);
  auto& v = state->view;
  const bool edit = HotkeyEdit(id);
  if (message == WM_NCDESTROY) {
    ::RemoveWindowSubclass(child, NativePart, kPanelSubclass);
    return ::DefSubclassProc(child, message, wp, lp);
  }
  if (!state->ready || state->closing) return ::DefSubclassProc(child, message, wp, lp);
  if (v.recording == id && message == WM_KILLFOCUS) StopRecording(state);
  if (v.recording == id &&
      (message == WM_XBUTTONDOWN || message == WM_MBUTTONDOWN || message == WM_MOUSEWHEEL) &&
      CaptureShortcut(state, child, message, wp))
    return TRUE;
  if (id == kPreviewMap && HandleMap(state, child, message, wp, lp))
    return message == WM_SETCURSOR ? TRUE : 0;
  switch (message) {
    case WM_ERASEBKGND:
      if (!edit) return 1;
      break;
    case WM_PAINT:
    case WM_PRINTCLIENT:
      if (!edit) {
        PAINTSTRUCT ps{};
        HDC dc = message == WM_PAINT ? ::BeginPaint(child, &ps) : reinterpret_cast<HDC>(wp);
        if (message == WM_PRINTCLIENT) ::GetClientRect(child, &ps.rcPaint);
        if (dc) PaintPart(state, child, dc, ps.rcPaint);
        if (message == WM_PAINT) ::EndPaint(child, &ps);
        return 0;
      }
      break;
    case WM_SETCURSOR:
      if (!edit && LOWORD(lp) == HTCLIENT && ::IsWindowEnabled(child)) {
        ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_MOUSEMOVE: {
      if (VolumeControl(id) && state->dragging_volume == id) {
        PlayerVolumeAt(state, child, GET_X_LPARAM(lp), false);
        return 0;
      }
      if (v.hover_mute != -1 || v.hover_path) {
        v.hover_mute = -1;
        v.hover_path = false;
        RequestPaint(state);
      }
      int row = -1;
      if (id == kGamesList) {
        const LRESULT item = ::SendMessageW(child, LB_ITEMFROMPOINT, 0, lp);
        if (!HIWORD(item)) row = LOWORD(item);
      }
      if (v.hover != id || v.hover_row != row) {
        v.hover = id;
        v.hover_row = row;
        const bool game_item = id == kGamesList && row >= 0 && static_cast<size_t>(row) < v.games.size();
        if (state->tooltip && (game_item || v.MixerRow(id) >= 0 || id == kChoosePath)) {
          auto& tip = state->tips[ControlIndex(id)];
          if (v.MixerRow(id) >= 0) {
            tip = v[id].caption;
          } else if (game_item) {
            const auto& game = v.games[static_cast<size_t>(row)];
            tip = game.name + L" · " + game.detail;
          } else {
            tip = v.custom ? L"修改名称、程序路径和自动接管，或移出列表" : L"选择游戏 .exe 文件";
            if (!v.path.empty()) tip += L"\n" + v.path;
          }
          TOOLINFOW info{};
          info.cbSize = sizeof(info);
          info.hwnd = state->window;
          info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
          info.uId = reinterpret_cast<UINT_PTR>(child);
          info.lpszText = tip.data();
          ::SendMessageW(state->tooltip, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&info));
        }
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, child, 0};
        ::TrackMouseEvent(&track);
        RequestPaint(state);
      }
      break;
    }
    case WM_MOUSELEAVE:
      if (v.hover == id) {
        v.hover = 0;
        v.hover_row = -1;
        RequestPaint(state);
      }
      break;
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
      state->keyboard_focus = false;
      v.down = id;
      RequestPaint(state);
      if (VolumeControl(id)) {
        ::SetFocus(child);
        ::SetCapture(child);
        state->dragging_volume = id;
        PlayerVolumeAt(state, child, GET_X_LPARAM(lp), false);
        return 0;
      }
      if (id == kGamesList) FlushVolume(state);
      break;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
    case WM_LBUTTONUP: {
      if (v.down == id) {
        v.down = 0;
        RequestPaint(state);
      }
      if (VolumeControl(id) && state->dragging_volume == id) {
        state->dragging_volume = 0;
        if (message == WM_LBUTTONUP)
          PlayerVolumeAt(state, child, GET_X_LPARAM(lp), true);
        else
          FlushVolume(state);
        if (::GetCapture() == child) ::ReleaseCapture();
        return 0;
      }
      if (id == kGamesList && message == WM_LBUTTONUP && v.page != Page::Home && v.page != Page::Profile) {
        const LRESULT result = ::DefSubclassProc(child, message, wp, lp);
        Visit(state, Page::Home);
        return result;
      }
      break;
    }
    case WM_RBUTTONUP:
      if (id == kGamesList) {
        const LRESULT item = ::SendMessageW(child, LB_ITEMFROMPOINT, 0, lp);
        if (!HIWORD(item)) {
          POINT screen{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
          ::ClientToScreen(child, &screen);
          ShowGameContextMenu(state, LOWORD(item), screen);
          return 0;
        }
      }
      break;
    case WM_MOUSEWHEEL:
      if (VolumeControl(id) && ScrollMixer(state, GET_WHEEL_DELTA_WPARAM(wp))) return 0;
      if (id == kGamesList) {
        const auto& layout = state->viewport.layout;
        const int rows = (layout[kGamesList].bottom - layout[kGamesList].top) / layout.row;
        const int last = static_cast<int>(state->games_list.size()) - rows;
        if (last > 0) {
          auto& delta = state->list_wheel_delta;
          delta += GET_WHEEL_DELTA_WPARAM(wp);
          const int next =
              static_cast<int>(::SendMessageW(child, LB_GETTOPINDEX, 0, 0)) - delta / WHEEL_DELTA;
          delta %= WHEEL_DELTA;
          ::SendMessageW(child, LB_SETTOPINDEX, std::clamp(next, 0, last), 0);
          v.hover_row = -1;
          return 0;
        }
      }
      if (state->viewport.height < state->viewport.layout.height) {
        return ::SendMessageW(state->window, message, wp, lp);
      }
      if (VolumeControl(id) && ::GetFocus() != child) return 0;
      break;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
      if (message == WM_SETFOCUS && !FixedControl(id) && !state->laying_out) {
        ::PostMessageW(state->window, kApplyFocus, static_cast<WPARAM>(id), 0);
      }
      RequestPaint(state);
      break;
    case WM_KEYDOWN:
      if (VolumeControl(id) && (wp == 'M' || wp == VK_VOLUME_MUTE)) {
        ToggleMixerMute(state, id - kVolumeTrackbar);
        return 0;
      }
      if (wp == VK_RETURN && id == kGamesList) {
        Visit(state, Page::Home);
        return 0;
      }
      if (wp == VK_RETURN && edit) {
        SaveAllHotkeys(state);
        return 0;
      }
      if (wp == VK_RETURN && !VolumeControl(id)) {
        ::SendMessageW(child, BM_CLICK, 0, 0);
        return 0;
      }
      if (!edit && (wp == VK_PRIOR || wp == VK_NEXT) && !VolumeControl(id) && id != kGamesList) {
        ScrollPanel(state, SB_VERT, wp == VK_PRIOR ? SB_PAGEUP : SB_PAGEDOWN);
        return 0;
      }
      break;
    case WM_VSCROLL:
    case LB_SETTOPINDEX:
      if (id == kGamesList && !state->laying_out) RequestPaint(state);
      break;
    case BM_SETSTATE:
      if (id != kGamesList && !VolumeControl(id) && !edit) {
        const bool changed = wp ? v.down != id : v.down == id;
        if (changed) {
          v.down = wp ? id : 0;
          RequestPaint(state);
        }
      }
      break;
  }
  // A native BUTTON sends WM_DRAWITEM or paints its checkbox directly
  // from these messages, while the old game's geometry is still current.
  // Keep its keyboard, accessibility and check state. Defer only its pixels
  // until the shared frame contains the new layout and all action states.
  if (!edit && id != kGamesList && !VolumeControl(id) &&
      (message == WM_ENABLE || message == WM_SETTEXT || message == BM_SETCHECK || message == BM_SETSTATE) &&
      ::IsWindowVisible(child)) {
    if (message == BM_SETCHECK && ::SendMessageW(child, BM_GETCHECK, 0, 0) == static_cast<LRESULT>(wp))
      return 0;
    ::DefSubclassProc(child, WM_SETREDRAW, FALSE, 0);
    const auto result = ::DefSubclassProc(child, message, wp, lp);
    ::DefSubclassProc(child, WM_SETREDRAW, TRUE, 0);
    ::InvalidateRect(child, nullptr, FALSE);
    return result;
  }
  return ::DefSubclassProc(child, message, wp, lp);
}

HWND MakePanelControl(AppState* state, ControlId id, const wchar_t* type, const wchar_t* caption, DWORD style,
                      const wchar_t* help = L"") {
  const auto child =
      ::CreateWindowExW(0, type, caption, WS_CHILD | style, 0, 0, 0, 0, state->window,
                        reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), state->instance, nullptr);
  state->view.controls[ControlIndex(id)].caption = caption;
  ::SetWindowSubclass(child, NativePart, kPanelSubclass, reinterpret_cast<DWORD_PTR>(state));
  if (*help && state->tooltip) {
    auto& tip = state->tips[ControlIndex(id)];
    tip = help;
    TOOLINFOW info{};
    info.cbSize = sizeof(info);
    info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    info.hwnd = state->window;
    info.uId = reinterpret_cast<UINT_PTR>(child);
    info.lpszText = tip.data();
    ::SendMessageW(state->tooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
  }
  return child;
}

// Create only the native inputs required by visible mixer slots. Hidden slots
// stay reusable on resize and never get a tab stop in the active layout.
void EnsureMixerControl(AppState* state, int id) {
  if (::GetDlgItem(state->window, id)) return;
  const auto bar = MakePanelControl(state, static_cast<ControlId>(id), TRACKBAR_CLASSW, L"游戏音量",
                                    WS_TABSTOP | TBS_HORZ | TBS_NOTICKS, L"游戏音量");
  if (!bar) return;
  ::SendMessageW(bar, WM_SETFONT, reinterpret_cast<WPARAM>(state->panel_font), FALSE);
  ::SendMessageW(bar, TBM_SETRANGE, FALSE, MAKELPARAM(0, 100));
  ::SendMessageW(bar, TBM_SETPAGESIZE, 0, 5);
}

void CreateControls(AppState* state) {
  state->tooltip = ::CreateWindowExW(
      WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT,
      CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, state->window, nullptr, state->instance, nullptr);
  if (state->tooltip) {
    ::SendMessageW(state->tooltip, TTM_SETMAXTIPWIDTH, 0, DpiScale(state, 320));
    ::SendMessageW(state->tooltip, TTM_SETDELAYTIME, TTDT_INITIAL, 550);
  }
  const auto button = [&](ControlId id, const wchar_t* caption, const wchar_t* help = L"") {
    return MakePanelControl(state, id, L"BUTTON", caption, WS_TABSTOP | BS_OWNERDRAW, help);
  };
  const auto check = [&](ControlId id, const wchar_t* caption, bool value, const wchar_t* help = L"") {
    auto child = MakePanelControl(state, id, L"BUTTON", caption, WS_TABSTOP | BS_AUTOCHECKBOX, help);
    ::SendMessageW(child, BM_SETCHECK, value ? BST_CHECKED : BST_UNCHECKED, 0);
    return child;
  };
  state->view.version = L"v" + Utf8ToWide(WLP_VERSION_STRING);
  state->games = MakePanelControl(
      state, kGamesList, L"LISTBOX", L"",
      WS_TABSTOP | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS, L"选择游戏（右键快捷操作）");
  button(kRefreshButton, L"刷新游戏", L"重新扫描游戏并刷新运行状态");
  button(kAddGameButton, L"添加游戏", L"选择 .exe 或运行中窗口，也可直接拖入");
  button(kBossButton, L"老板键", L"一键隐藏所有壁纸游戏、控制台和托盘图标，再按恢复");
  button(kShortcutsPage, L"快捷键");
  button(kPreferencesPage, L"通用设置");
  button(kAdminTaskButton, L"接管权限", L"配置免确认计划任务，自动接管高权限游戏时免弹窗");
  button(kBackButton, L"返回", L"返回刚才的游戏页面");
  button(kHomePage, L"壁纸控制");
  button(kProfilePage, L"游戏设置");
  button(kLaunchButton, L"启动游戏");
  button(kStartButton, L"设为壁纸");
  button(kFocusButton, L"切回游戏", L"在壁纸和游戏窗口之间切换");
  button(kStopButton, L"停止壁纸", L"还原为普通窗口，游戏继续运行");
  button(kLayoutButton, L"在桌面编辑", L"直接在桌面上拖动或缩放壁纸，调好后点「完成编辑」");
  button(kPreviewMap, L"预览并调整壁纸布局");
  button(kSmaller, L"缩小", L"缩小画面，保持游戏原始分辨率");
  button(kLarger, L"放大", L"放大画面，保持游戏原始分辨率");
  button(kCenter, L"居中", L"画面居中（快捷键 C）");
  button(kFillScreen, L"铺满", L"按比例铺满显示器（快捷键 0）");
  button(kRaise, L"前置", L"放到同层其他游戏前面");
  button(kUndo, L"还原", L"恢复到本次设为壁纸前的布局");
  check(kInteractButton, L"鼠标交互", false, L"只影响当前窗口，默认值在游戏设置里修改");
  check(kKeyboardButton, L"键盘接管", false, L"鼠标移入画面后接管键盘，移出即释放。只影响当前窗口");
  check(kPinButton, L"始终置顶", false, L"浮在普通应用上方，再点一次放回桌面");
  state->monitor = button(kMonitorCombo, L"选择显示器", L"选择下次设为壁纸时显示的屏幕");
  state->fullscreen_check =
      check(kFullscreenCheck, L"显示器全分辨率", true, L"游戏保持整屏渲染，缩放只改变壁纸显示区域");
  state->borderless_check = check(kBorderlessCheck, L"无边框窗口", true);
  state->remember_position_check = check(kRememberPosCheck, L"记住窗口位置", true, L"还原游戏时回到上次窗口位置");
  state->auto_attach_check =
      check(kAutoAttachCheck, L"自动接管", true, L"游戏启动后自动设为壁纸（需开启通用设置总开关）");
  state->interactive_check = check(kInteractiveCheck, L"默认鼠标交互", true, L"保存默认值，并同步到当前壁纸");
  state->keyboard_check =
      check(kKeyboardCheck, L"鼠标移入接管键盘", false, L"鼠标移出画面即释放键盘。此设置同步到该游戏的所有壁纸窗口");
  state->mute_check = check(kMuteCheck, L"接管时静音", false, L"下次设为壁纸时静音，拖动音量条可恢复");
  state->auto_launch_check =
      check(kAutoLaunchCheck, L"登录时启动游戏", false, L"登录 Windows 后启动一次，需先设置程序路径");
  button(kResetLayoutButton, L"清除布局", L"清除已保存的位置和大小，下次恢复默认");
  button(kChoosePath, L"选择程序", L"选择游戏 .exe 或管理自定义游戏");
  for (size_t i = 0; i < std::size(kHotkeys); ++i) {
    const auto& field = kHotkeys[i];
    auto child = MakePanelControl(state, static_cast<ControlId>(kBossHotkeyEdit + i), L"EDIT",
                                  (state->*field.value).c_str(), ES_AUTOHSCROLL | WS_TABSTOP, field.label);
    ::SendMessageW(child, EM_SETLIMITTEXT, 255, 0);
    state->*field.edit = child;
  }
  for (int id = kRecordBoss; id <= kRecordPauseKeyboard; ++id)
    button(static_cast<ControlId>(id), L"录制",
           id == kRecordBoss ? L"支持组合键、鼠标侧键或滚轮，Esc 取消" : L"按下组合键，Esc 取消");
  button(kDefaultHotkeys, L"恢复默认值");
  button(kSaveSettingsButton, L"保存");
  check(kLoginCheck, L"随 Windows 启动", IsAutostartEnabled());
  check(kAutoTakeoverCheck, L"自动接管游戏", state->auto_takeover);
  state->hide_taskbar = check(kHideTaskbarCheck, L"隐藏游戏任务栏图标", state->option_hide_taskbar);
  state->audio_duck = check(kAudioDuckCheck, L"自动降低游戏音量", state->option_audio_duck);
  state->eco = check(kEcoCheck, L"遮挡时节能", state->option_eco);
  button(kFolderButton, L"配置目录", L"打开配置、布局和日志文件夹");
  button(kExitButton, L"退出", L"停止所有壁纸并还原游戏窗口，游戏继续运行");
  button(kMinimizeButton, L"最小化", L"最小化到任务栏");
  button(kMaximizeButton, L"最大化或还原", L"最大化或还原");
  button(kCloseButton, L"收进托盘", L"收进托盘，壁纸继续运行");
  RebuildMonitors(state);
}

void ToggleLogin(AppState* state) {
  const bool enabled = !IsAutostartEnabled();
  if (SetAutostartEnabled(enabled)) {
    SetStatus(state, enabled ? L"已开启随 Windows 启动" : L"已取消随 Windows 启动");
  } else {
    SetStatus(state, L"修改开机启动设置失败");
  }
  ::SendDlgItemMessageW(state->window, kLoginCheck, BM_SETCHECK,
                        IsAutostartEnabled() ? BST_CHECKED : BST_UNCHECKED, 0);
  RequestPaint(state);
}

void ToggleAutotakeover(AppState* state) {
  const bool enable = !state->auto_takeover;
  if (WriteIni(state->settings_path, L"ui", L"auto_takeover", enable ? L"1" : L"0")) {
    state->auto_takeover = enable;
    SetStatus(state, enable ? L"已开启自动接管游戏" : L"已关闭自动接管游戏");
  } else
    SetStatus(state, L"设置保存失败");
  ::SendDlgItemMessageW(state->window, kAutoTakeoverCheck, BM_SETCHECK,
                        state->auto_takeover ? BST_CHECKED : BST_UNCHECKED, 0);
  RefreshLive(state, true);
  RequestPaint(state);
}

void OpenDataFolder() {
  const auto directory = AppDataDirectory();
  ::ShellExecuteW(nullptr, L"open", directory.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void OnCommand(AppState* state, int id, int notification) {
  if (!state->ready || state->closing) return;
  if (id >= kGamesList && id < kEndOfControls && !::IsWindowEnabled(::GetDlgItem(state->window, id))) return;
  if (HotkeyEdit(id)) {
    if (notification == EN_CHANGE && state->view.page == Page::Shortcuts) SetStatus(state, L"");
    return;
  }
  if (OptionSwitch(id) && notification == BN_CLICKED) Tween(state, id);
  switch (id) {
    case kBackButton:
      Visit(state, state->last_game_page);
      break;
    case kHomePage:
      Visit(state, Page::Home);
      break;
    case kProfilePage:
      Visit(state, Page::Profile);
      break;
    case kPreferencesPage:
      Visit(state, Page::Preferences);
      break;
    case kShortcutsPage:
      Visit(state, Page::Shortcuts);
      break;
    case kAdminTaskButton:
      ShowTaskMenu(state);
      break;
    case kAddGameButton:
      ShowLibraryMenu(state);
      break;
    case kRefreshButton:
      ReloadGamePacks(state);
      AdoptExistingHosts(state);
      RefreshGames(state);
      BeginInstallationScan(state, true);
      SyncActionButtons(state);
      break;
    case kStartButton:
      StartSelected(state);
      SyncActionButtons(state);
      ArmLiveFeedback(state);
      break;
    case kStopButton:
      StopSelected(state);
      SyncActionButtons(state);
      ArmLiveFeedback(state);
      break;
    case kLayoutButton:
      RequestSelectedHostAction(state, HostAction::Layout);
      break;
    case kSmaller:
      RequestSelectedHostAction(state, HostAction::ZoomOut);
      break;
    case kLarger:
      RequestSelectedHostAction(state, HostAction::ZoomIn);
      break;
    case kCenter:
      RequestSelectedHostAction(state, HostAction::Center);
      break;
    case kFillScreen:
      FillSelectedPicture(state);
      break;
    case kRaise:
      RequestSelectedHostAction(state, HostAction::RaiseLayer);
      break;
    case kUndo:
      RequestSelectedHostAction(state, HostAction::RestoreLayout);
      break;
    case kBossButton:
      ToggleBossFromUi(state);
      break;
    case kFocusButton:
      RequestSelectedHostAction(state, HostAction::Focus);
      break;
    case kPinButton: {
      const bool pin = ::SendDlgItemMessageW(state->window, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
      RequestSelectedHostAction(state, pin ? HostAction::PinLayer : HostAction::UnpinLayer);
      break;
    }
    case kKeyboardButton: {
      const bool active = ::SendDlgItemMessageW(state->window, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
      RequestSelectedHostAction(state, active ? HostAction::EnableKeyboard : HostAction::DisableKeyboard);
      break;
    }
    case kInteractButton: {
      const bool active = ::SendDlgItemMessageW(state->window, id, BM_GETCHECK, 0, 0) == BST_CHECKED;
      RequestSelectedHostAction(state,
                                active ? HostAction::EnablePassthrough : HostAction::DisablePassthrough);
      break;
    }
    case kBorderlessCheck:
    case kFullscreenCheck:
    case kAutoAttachCheck:
    case kMuteCheck:
    case kAutoLaunchCheck:
    case kRememberPosCheck:
    case kInteractiveCheck:
    case kKeyboardCheck:
      if (notification == BN_CLICKED) {
        SaveProfileCheckboxes(state, id);
        if (id == kInteractiveCheck || id == kKeyboardCheck) ArmLiveFeedback(state);
      }
      break;
    case kMinimizeButton:
      ::ShowWindow(state->window, SW_MINIMIZE);
      return;
    case kCloseButton:
      HideToTray(state);
      return;
    case kMaximizeButton:
      ::ShowWindow(state->window, ::IsZoomed(state->window) ? SW_RESTORE : SW_MAXIMIZE);
      break;
    case kExitButton:
      if ((state->hosts.empty() && !state->pending_admin) ||
          ::MessageBoxW(state->window, L"退出将停止所有壁纸并还原游戏窗口，游戏会继续运行。确定退出吗？",
                        L"退出 Galatea", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) == IDOK)
        ExitControlPanel(state);
      return;
    case kLaunchButton:
      if (state->view.path.empty() || state->view.path_missing)
        ChooseProgram(state);
      else
        LaunchSelected(state);
      break;
    case kChoosePath: {
      const auto* selected = SelectedGame(state);
      if (selected && selected->profile >= 0 &&
          wlp::app::IsCustomKey(state->library.profiles[selected->profile].section))
        ManageGame(state, selected->profile);
      else
        ChooseProgram(state);
      break;
    }
    case kResetLayoutButton: {
      const auto* game = SelectedGame(state);
      const int profile = game ? game->profile : -1;
      if (profile < 0) break;
      const auto title = L"清除 " + state->library.profiles[profile].name + L" 的布局";
      if (::MessageBoxW(state->window, L"下次接管将使用默认布局。要清除已保存的位置和尺寸吗？", title.c_str(),
                        MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON2) == IDOK) {
        const auto* current = SelectedGame(state);
        if (current && current->profile == profile && state->selected_actions &&
            state->selected_actions->reset_layout && !FindGameHost(state, *current)) {
          ResetSelectedLayout(state);
          state->saved_layout_key.clear();
          RefreshLive(state, true);
        }
      }
      break;
    }
    case kLoginCheck:
      ToggleLogin(state);
      break;
    case kAutoTakeoverCheck:
      ToggleAutotakeover(state);
      break;
    case kFolderButton:
      OpenDataFolder();
      break;
    case kHideTaskbarCheck:
    case kAudioDuckCheck:
    case kEcoCheck:
      if (notification == BN_CLICKED) SaveUiOptions(state);
      break;
    case kMonitorCombo:
      ChooseMonitor(state);
      break;
    case kRecordBoss:
    case kRecordFocus:
    case kRecordLayout:
    case kRecordInteract:
    case kRecordPin:
    case kRecordPinAll:
    case kRecordPauseKeyboard:
      ToggleRecording(state, id);
      break;
    case kDefaultHotkeys:
      ::SetWindowTextW(state->boss_hotkey_edit, FriendlyKey(kDefaultBossHotkey).c_str());
      ::SetWindowTextW(state->layout_hotkey_edit, L"Ctrl + Alt + F9");
      ::SetWindowTextW(state->focus_hotkey_edit, L"Ctrl + Alt + F10");
      ::SetWindowTextW(state->interact_hotkey_edit, L"Ctrl + Alt + F12");
      ::SetWindowTextW(state->pin_hotkey_edit, L"Ctrl + Alt + F8");
      ::SetWindowTextW(state->pin_all_hotkey_edit, L"Ctrl + Alt + F7");
      ::SetWindowTextW(state->pause_keyboard_hotkey_edit, FriendlyKey(wlp::app::kDefaultPauseKeyboardHotkey).c_str());
      SetStatus(state, L"已填入默认值，点「保存」生效");
      break;
    case kSaveSettingsButton:
      SaveAllHotkeys(state);
      break;
    case kGamesList:
      if (notification == LBN_SELCHANGE) {
        FlushVolume(state);
        SetStatus(state, L"");
        SyncSelectedControls(state);
        Visit(state, state->view.page == Page::Profile ? Page::Profile : Page::Home);
      } else if (notification == LBN_DBLCLK && state->view.run == RunState::Running) {
        StartSelected(state);
        SyncActionButtons(state);
      }
      break;
    default:
      return;
  }
  RequestPaint(state);
}

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

enum TrayAction : UINT { kShowPanel = 1, kHideAll, kStopAll, kOpenSettings, kQuitPanel, kPinAll, kPauseKeyboards };

HMENU CreateTrayMenu(bool active, bool stoppable, std::wstring_view shortcut, std::wstring_view pin_key = {},
                     bool pinned = false, std::wstring_view pause_key = {}, bool can_pin = false) {
  auto menu = ::CreatePopupMenu();
  if (!menu) return nullptr;
  ::AppendMenuW(menu, MF_STRING, kShowPanel, L"打开 Galatea");
  ::SetMenuDefaultItem(menu, kShowPanel, FALSE);
  if (active || stoppable) {
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    if (active) {
      const auto add = [&](UINT id, std::wstring label, std::wstring_view spec) {
        if (!spec.empty()) label += L"\t" + FriendlyKey(spec, false);
        ::AppendMenuW(menu, MF_STRING, id, label.c_str());
      };
      if (!shortcut.empty()) add(kHideAll, L"隐藏全部", shortcut);
      if (can_pin || !pin_key.empty()) add(kPinAll, pinned ? L"全部放回桌面" : L"全部置顶", pin_key);
      add(kPauseKeyboards, L"暂停全部键盘接管", pause_key);
    }
    if (stoppable) ::AppendMenuW(menu, MF_STRING, kStopAll, L"停止全部壁纸");
  }
  ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  ::AppendMenuW(menu, MF_STRING, kOpenSettings, L"通用设置");
  ::AppendMenuW(menu, MF_STRING, kQuitPanel, stoppable ? L"退出并还原" : L"退出 Galatea");
  return menu;
}

void ShowTrayMenu(AppState* state, POINT point) {
  const HWND hwnd = state->window;
  const bool active = std::any_of(state->hosts.begin(), state->hosts.end(), [](const auto& entry) {
    return entry.second.controls_ready && !entry.second.restore_until;
  });
  const auto targets = PinTargets(state);
  const HMENU menu = CreateTrayMenu(
      active, !state->hosts.empty() || state->pending_admin,
      CanRestoreFromBoss(state) ? std::wstring_view(state->boss_hotkey) : std::wstring_view{},
      targets.empty() || !state->panel_bindings[1] ? std::wstring_view{} : std::wstring_view(state->pin_all_hotkey),
      AllPinned(targets), state->panel_bindings[2] ? std::wstring_view(state->pause_keyboard_hotkey)
                                                  : std::wstring_view{}, !targets.empty());
  if (!menu) return;
  ::SetForegroundWindow(hwnd);
  const UINT command = ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, point.x,
                                        point.y, 0, hwnd, nullptr);
  ::DestroyMenu(menu);
  if (state->closing || !::IsWindow(hwnd)) return;
  ::PostMessageW(hwnd, WM_NULL, 0, 0);
  switch (command) {
    case kPauseKeyboards:
      PauseAllKeyboards(state);
      break;
    case kPinAll:
      TogglePinnedGames(state, true);
      break;
    case kShowPanel:
      ShowFromTray(state);
      break;
    case kOpenSettings:
      ShowFromTray(state);
      Visit(state, Page::Preferences);
      break;
    case kHideAll:
      ToggleBossFromUi(state);
      break;
    case kStopAll:
      StopAllHosts(state);
      SyncActionButtons(state);
      SetStatus(state, L"正在还原全部游戏窗口…");
      break;
    case kQuitPanel:
      OnCommand(state, kExitButton, BN_CLICKED);
      break;
  }
}

void ReportAdminStartFailure(AppState* state, DWORD error) {
  SetStatus(state, error == ERROR_CANCELLED ? L"已取消权限更改" : L"无法启动权限脚本");
}

void WatchAdminTask(AppState* state, HANDLE process, bool remove) {
  state->admin_task_process.reset(process);
  state->removing_admin_task = remove;
  Enable(state, kAdminTaskButton, false);
  Caption(state, kAdminTaskButton, remove ? L"移除中…" : L"安装中…");
  SetStatus(state, remove ? L"正在移除免确认任务…" : L"正在安装免确认任务…");
  ::SetTimer(state->window, kAdminTaskTimer, 250, nullptr);
}

void PollAdminTask(AppState* state) {
  if (!state->admin_task_process) return;
  const HANDLE process = state->admin_task_process.get();
  const DWORD wait = ::WaitForSingleObject(process, 0);
  if (wait == WAIT_TIMEOUT) return;
  DWORD code = 0;
  const bool known = wait == WAIT_OBJECT_0 && ::GetExitCodeProcess(process, &code);
  state->admin_task_process.reset();
  ::KillTimer(state->window, kAdminTaskTimer);
  last_admin_task_check = 0;
  Enable(state, kAdminTaskButton, true);
  Caption(state, kAdminTaskButton, L"接管权限");
  if (!known) {
    SetStatus(state, L"无法确认操作结果，请重新打开「接管权限」查看");
  } else if (code == 0) {
    SetStatus(state, state->removing_admin_task ? L"已移除免确认任务" : L"已安装并验证免确认任务");
  } else if (code == 2 && !state->removing_admin_task) {
    SetStatus(state, L"找不到管理员宿主，安装失败，请重新安装 Galatea");
  } else if (code == 3) {
    SetStatus(state, L"免确认任务验证失败，请重新打开「接管权限」检查");
  } else {
    const std::wstring action = state->removing_admin_task ? L"移除" : L"安装";
    SetStatus(state, action + L"失败，请检查计划任务服务和管理员权限（" + std::to_wstring(code) + L"）");
  }
}

void ShowTaskMenu(AppState* state) {
  if (state->admin_task_process) return;
  const HWND hwnd = state->window;
  const auto menu = ::CreatePopupMenu();
  if (!menu) return;
  const bool installed = AdminBrokerTaskAvailable(true);
  ::AppendMenuW(menu, MF_STRING, 10, installed ? L"已安装，重新安装免确认任务…" : L"安装免确认任务…");
  ::AppendMenuW(menu, MF_STRING, 11, L"移除免确认任务…");
  RECT r{};
  ::GetWindowRect(::GetDlgItem(hwnd, kAdminTaskButton), &r);
  const UINT command =
      ::TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, r.left, r.bottom, 0, hwnd, nullptr);
  ::DestroyMenu(menu);
  if (state->closing || !::IsWindow(hwnd)) return;
  if (command == 10 || command == 11) {
    const std::wstring script = ModuleDirectory() + L"\\tools\\install-admin-task.ps1";
    std::error_code error;
    if (!std::filesystem::is_regular_file(script, error)) {
      SetStatus(state, L"缺少安装脚本，请重新安装 Galatea");
    } else {
      std::wstring parameters = L"-NoProfile -ExecutionPolicy Bypass -File \"" + script + L"\"";
      if (command == 11)
        parameters += L" -Uninstall";
      else
        parameters += L" -ExePath \"" + ModuleDirectory() + L"\\GalateaHostAdmin.exe\"";
      wchar_t system[MAX_PATH]{};
      const auto count = ::GetSystemDirectoryW(system, MAX_PATH);
      if (!count || count >= MAX_PATH) {
        SetStatus(state, L"无法定位系统目录，未更改接管权限");
        return;
      }
      const auto powershell = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
      SHELLEXECUTEINFOW execute{};
      execute.cbSize = sizeof(execute);
      execute.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOCLOSEPROCESS;
      execute.hwnd = hwnd;
      execute.lpVerb = L"runas";
      execute.lpFile = powershell.c_str();
      execute.lpParameters = parameters.c_str();
      execute.nShow = SW_HIDE;
      if (!::ShellExecuteExW(&execute)) {
        ReportAdminStartFailure(state, ::GetLastError());
      } else if (!execute.hProcess) {
        SetStatus(state, L"无法确认权限脚本状态，请重新打开「接管权限」查看");
      } else {
        WatchAdminTask(state, execute.hProcess, command == 11);
      }
    }
  }
}

void PollHosts(AppState* state) {
  const auto now = ::GetTickCount64();
  bool restoring = false;
  for (auto it = state->hosts.begin(); it != state->hosts.end();) {
    auto& host = it->second;
    if (::WaitForSingleObject(host.process, 0) == WAIT_TIMEOUT) {
      if (!host.controls_ready) {
        host.controls_ready = HostControlsReady(host.pid);
        if (host.controls_ready) {
          state->takeovers.CancelPendingRecovery(host.game);
          if (const auto error = FlushHostControls(host); error != ERROR_SUCCESS)
            SetStatus(state, L"窗口设置同步失败，" + HostActionError(error));
        }
      }
      if (host.restore_until) {
        if (now >= host.restore_until) {
          host.restore_until = 0;
          host.stop_sent = false;
          SetStatus(state, L"还原游戏窗口超时，请重试停止壁纸");
        } else {
          if (!host.stop_sent) host.stop_sent = SendHostAction(host, HostAction::Stop) == ERROR_SUCCESS;
          restoring = true;
        }
      }
      ++it;
      continue;
    }
    DWORD exit_code = 0;
    ::GetExitCodeProcess(host.process, &exit_code);
    ::CloseHandle(host.process);
    state->host_hotkey_status.erase(host.pid);
    const bool intentional = state->takeovers.WasStopped(host.game);
    const bool interrupted = !intentional && exit_code != 0 && WindowStillMatches(host.game);
    bool scheduled_recovery = false;
    if (interrupted) {
      state->interrupted.insert(host.game);
      if (state->auto_takeover && !state->closing && !state->boss_hidden) {
        const auto game_it = std::find_if(state->games_list.begin(), state->games_list.end(),
                                          [&](const GameWindow& gw) { return gw.identity() == host.game; });
        if (game_it != state->games_list.end() && game_it->profile >= 0 &&
            state->library.profiles[game_it->profile].enabled &&
            state->library.profiles[game_it->profile].auto_attach) {
          scheduled_recovery = state->takeovers.ScheduleCrashRecovery(host.game, now);
        }
      }
    } else {
      state->interrupted.erase(host.game);
    }
    wlp::app::ClearPanelPayload(state->window, host.pid);
    it = state->hosts.erase(it);
    SetStatus(state, scheduled_recovery ? L"壁纸已中断，将在 10 秒后尝试自动恢复"
                     : interrupted      ? L"壁纸已中断，可重新设为壁纸"
                     : intentional      ? L"已停止壁纸，游戏继续运行"
                                        : L"壁纸已停止");
    UiLog(L"host exited code=" + std::to_wstring(exit_code) +
          (scheduled_recovery ? L" (recovery scheduled)" : L""));
  }
  if (!restoring) ::KillTimer(state->window, kHostExitTimer);
  SyncPanelKeys(state);
}

void PollPendingTakeover(AppState* state, ULONGLONG now) {
  if (!state->pending_admin || now - state->pending_admin->started <= 10000) return;
  AppState::PendingAdminHost pending = std::move(*state->pending_admin);
  state->pending_admin.reset();
  if (pending.cancelled) return;
  if (pending.allow_uac && !state->boss_hidden && !state->hosts.contains(pending.game.hwnd) &&
      WindowStillMatches(pending.game.identity())) {
    UiLog(L"admin broker did not attach in time; falling back to manual UAC");
    SetStatus(state, L"免确认任务未响应，正在请求管理员权限…");
    StartHostForGame(state, pending.game, /*automatic=*/false, /*force_uac=*/true);
    const auto it = state->hosts.find(pending.game.hwnd);
    if (it != state->hosts.end() && it->second.game == pending.game.identity())
      it->second.pending = pending.pending;
  } else {
    SetStatus(state, L"自动接管超时，请手动点击「设为壁纸」");
  }
}

void PollPanel(AppState* state) {
  if (state->closing) return;
  const ULONGLONG now = ::GetTickCount64();
  PollHosts(state);
  PollAdminTask(state);
  const bool registry_changed = ManagedRegistryChanged(state, now);
  if (registry_changed || state->pending_admin) {
#ifndef WLP_UI_PRIVATE_DESKTOP_TEST
    if (registry_changed) (void)wlp::app::PruneStaleManagedFiles(state->data_directory);
#endif
    AdoptExistingHosts(state);
  }
  if (!state->hosts.empty() || state->boss_hidden) {
    UpdateBossMode(state, SharedBossMode().value_or(state->boss_hidden && !state->hosts.empty()));
  }
  const bool visible = ::IsWindowVisible(state->window) && !::IsIconic(state->window);
  if (state->scan.result.valid()) FinishInstallationScan(state);
  if (state->discovery.IsDue(now, visible, state->auto_takeover, state->boss_hidden)) {
    RefreshGames(state, /*report=*/false);
  }
  PollPendingTakeover(state, now);
  AutoTakeoverStep(state);
  SyncPanelKeys(state);
  if (visible) {
    SyncActionButtons(state);
    PollHostHotkeyStatus(state);
    RefreshLayoutStatus(state);
  }
}

void ResumePanel(AppState* state) {
  state->suspended = false;
  state->dirty = true;
  if (!state->ready || state->closing) return;
  SyncActionButtons(state);
  RefreshLive(state, true);
  ::SetTimer(state->window, kLiveTimer, 550, nullptr);
}

void SuspendPanel(AppState* state) {
  KeepPanelAccessible(state, false);
  state->suspended = true;
  CancelPlacement(state);
  state->waiting_for_tile.reset();
  StopRecording(state);
  FlushVolume(state);
  ::KillTimer(state->window, kLiveTimer);
  ::KillTimer(state->window, kTweenTimer);
  state->view.animation = 0;
  state->view.hover = 0;
  state->view.hover_row = -1;
  state->view.hover_mute = -1;
  state->view.hover_path = false;
  state->view.down = 0;
  state->scene.Release();
}

std::pair<int, bool> HitTestCustom(const AppState* state, POINT pt) {
  const auto& layout = state->viewport.layout;
  const auto& v = state->view;
  for (int i = 0; i < layout.mixer_rows; ++i) {
    if (v.MixerRow(kVolumeTrackbar + i) < 0) continue;
    const RECT mute = MixerMuteBounds(layout, i, state->dpi, state->scroll_x);
    if (::PtInRect(&mute, pt)) return {i, false};
  }
  if (v.page == Page::Profile && !v.path.empty() && !v.path_missing && !::IsRectEmpty(&layout.game_path)) {
    RECT path = layout.game_path;
    ::OffsetRect(&path, -state->scroll_x, -state->scroll_y);
    const int top = FixedHeader(layout);
    const int bottom = ScrollMetrics(state).bottom;
    if (pt.y >= top && pt.y < bottom && ::PtInRect(&path, pt)) return {-1, true};
  }
  return {-1, false};
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  auto* state = g_state;
  if (state == nullptr) return ::DefWindowProcW(hwnd, message, wparam, lparam);

  // Registered messages (values are only known at runtime).
  if (g_taskbar_created_message != 0 && message == g_taskbar_created_message) {
    OnTaskbarCreated(state);
    return 0;
  }
  if (g_activate_message != 0 && message == g_activate_message) {
    if (state->boss_hidden) {
      UiLog(L"activate request ignored: boss mode is active");
      return 2;
    }
    if (state->closing) return 2;
    ShowFromTray(state);
    UiLog(L"activate request: panel raised");
    return 1;
  }
  if (g_quit_message != 0 && message == g_quit_message) {
    UiLog(L"quit request received; shutting down");
    ExitControlPanel(state);
    return 0;
  }

  switch (message) {
    case WM_ACTIVATE:
      if (LOWORD(wparam) == WA_INACTIVE)
        KeepPanelAccessible(state, false);
      else if (state->ready)
        ArmLiveFeedback(state);
      break;
    case WM_DROPFILES:
      if (!state->closing && !state->boss_hidden)
        DropPrograms(state, reinterpret_cast<HDROP>(wparam));
      else
        ::DragFinish(reinterpret_cast<HDROP>(wparam));
      return 0;
    case WM_NCCALCSIZE:
      if (wparam) {
        auto* sz = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
        if (::IsZoomed(hwnd)) {
          MONITORINFO m{sizeof(m), {}, {}, 0};
          if (::GetMonitorInfoW(::MonitorFromRect(&sz->rgrc[0], MONITOR_DEFAULTTONEAREST), &m))
            sz->rgrc[0] = m.rcWork;
        }
        return 0;
      }
      break;
    case WM_NCHITTEST: {
      POINT p{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ::ScreenToClient(hwnd, &p);
      RECT r{};
      ::GetClientRect(hwnd, &r);
      if (!::PtInRect(&r, p)) return ::DefWindowProcW(hwnd, message, wparam, lparam);
      if (!::IsZoomed(hwnd)) {
        const int edge = DpiScale(state, 6);
        const bool left = p.x < edge, right = p.x >= r.right - edge, up = p.y < edge,
                   bottom = p.y >= r.bottom - edge;
        if (up) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
        if (bottom) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
      }
      if (p.y < DpiScale(state, kBarHeight)) {
        const HWND part = ::ChildWindowFromPointEx(hwnd, p, CWP_SKIPINVISIBLE);
        if (!part || part == hwnd) return HTCAPTION;
      }
      return HTCLIENT;
    }
    case WM_GETMINMAXINFO: {
      auto* sizes = reinterpret_cast<MINMAXINFO*>(lparam);
      const auto dpi = state->window ? state->dpi : ::GetDpiForWindow(hwnd);
      sizes->ptMinTrackSize = {ScaleForDpi(kMinPanelWidth + 18, dpi ? dpi : 96),
                               ScaleForDpi(kMinPanelHeight, dpi ? dpi : 96)};
      return 0;
    }
    case WM_CREATE: {
      state->window = hwnd;
      state->dpi = ::GetDpiForWindow(hwnd);
      if (!state->dpi) state->dpi = 96;
      const BOOL dark = TRUE;
      ::DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
      const auto corner = DWMWCP_ROUND;
      ::DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));
      const MARGINS glass{0, 0, 1, 0};
      ::DwmExtendFrameIntoClientArea(hwnd, &glass);
      UpdatePanelIcons(state);
      CreateControls(state);
      UpdatePanelFonts(state);
      MONITORINFO screen{sizeof(screen), {}, {}, 0};
      const auto display = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      ::GetMonitorInfoW(display, &screen);
      const int w = DpiScale(state, kDefaultPanelWidth), h = DpiScale(state, kDefaultPanelHeight);
      const int left = (screen.rcWork.left + screen.rcWork.right - w) / 2;
      const int top = (screen.rcWork.top + screen.rcWork.bottom - h) / 2;
      ResizePanel(state, {left, top, left + w, top + h}, display);
#ifndef WLP_UI_PRIVATE_DESKTOP_TEST
      (void)wlp::app::PruneStaleManagedFiles(state->data_directory);
      RecoverUnmanagedUiAudio(state);
#endif
      (void)ManagedRegistryChanged(state, ::GetTickCount64());
      AdoptExistingHosts(state);
      RefreshGames(state, false);
      UpdateBossMode(state, SharedBossMode().value_or(false));
      SetStatus(state, L"");
      ReportLoadedHotkeyState(state);
      AddTrayIcon(state);
      state->ready = true;
      ::DragAcceptFiles(hwnd, TRUE);
      BeginInstallationScan(state);
      state->laid_out_size.reset();
      LayoutPanel(state);
      ::SetTimer(hwnd, kRefreshTimerId, kRefreshIntervalMs, nullptr);
      if (state->startup_pending) ::PostMessageW(hwnd, kStartConfiguredGames, 0, 0);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      const auto dc = ::BeginPaint(hwnd, &ps);
      if (dc) PaintPart(state, hwnd, dc, ps.rcPaint);
      ::EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_PRINTCLIENT: {
      RECT client{};
      ::GetClientRect(hwnd, &client);
      PaintPart(state, hwnd, reinterpret_cast<HDC>(wparam), client);
      return 0;
    }
    case WM_MEASUREITEM:
      if (wparam == kGamesList) {
        reinterpret_cast<MEASUREITEMSTRUCT*>(lparam)->itemHeight = DpiScale(state, kGameRow);
        return TRUE;
      }
      break;
    case WM_DRAWITEM: {
      const auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lparam);
      if (item && item->CtlID >= kGamesList && item->CtlID < kEndOfControls) {
        if (state->ready && item->hDC && !state->laying_out && !state->rendering &&
            ::IsWindowVisible(item->hwndItem))
          PaintPart(state, item->hwndItem, item->hDC, item->rcItem);
        return TRUE;
      }
      break;
    }
    case WM_SHOWWINDOW:
      if (wparam && !::IsIconic(hwnd))
        ResumePanel(state);
      else
        SuspendPanel(state);
      break;
    case WM_DISPLAYCHANGE:
      if (state->ready) {
        RebuildMonitors(state);
        SyncMonitorCombo(state);
        RefreshLive(state, true);
        state->laid_out_size.reset();
        LayoutPanel(state);
      }
      break;
    case kApplyFocus: {
      const int id = static_cast<int>(wparam);
      const auto& layout = state->viewport.layout;
      if (id >= kGamesList && id < kEndOfControls && layout.Visible(id) && !FixedControl(id) &&
          ::GetFocus() == ::GetDlgItem(hwnd, id)) {
        RevealControl(state, id);
      }
      return 0;
    }
    case kStartConfiguredGames:
      StartConfiguredGames(state);
      return 0;
    case WM_SIZE:
      if (wparam == SIZE_MINIMIZED) {
        SuspendPanel(state);
      } else {
        LayoutPanel(state);
        if (state->suspended && ::IsWindowVisible(hwnd)) ResumePanel(state);
      }
      return 0;
    case WM_DPICHANGED: {
      const UINT dpi = HIWORD(wparam);
      if (dpi != 0 && dpi != state->dpi) {
        state->scroll_x = ::MulDiv(state->scroll_x, static_cast<int>(dpi), static_cast<int>(state->dpi));
        state->scroll_y = ::MulDiv(state->scroll_y, static_cast<int>(dpi), static_cast<int>(state->dpi));
        state->dpi = dpi;
        UpdatePanelIcons(state);
        UpdatePanelFonts(state);
      }
      if (lparam)
        ResizePanel(state, *reinterpret_cast<const RECT*>(lparam));
      else
        LayoutPanel(state);
      return 0;
    }
    case WM_SETTINGCHANGE:
      if (wparam == SPI_SETNONCLIENTMETRICS || wparam == SPI_SETHIGHCONTRAST ||
          wparam == SPI_SETCLIENTAREAANIMATION) {
        if (wparam == SPI_SETNONCLIENTMETRICS) UpdatePanelIcons(state);
        UpdatePanelFonts(state);
        LayoutPanel(state);
      } else if (wparam == SPI_SETWORKAREA && ::IsIconic(hwnd) == FALSE && ::IsZoomed(hwnd) == FALSE) {
        RECT rect{};
        if (::GetWindowRect(hwnd, &rect)) ResizePanel(state, rect);
      }
      break;
    case WM_COMMAND:
      OnCommand(state, LOWORD(wparam), HIWORD(wparam));
      return 0;
    case WM_CTLCOLORBTN:
    case WM_CTLCOLORLISTBOX:
    case WM_CTLCOLOREDIT:
    case WM_CTLCOLORSTATIC: {
      const HDC dc = reinterpret_cast<HDC>(wparam);
      const bool hc = state->view.high_contrast;
      const bool edit = message == WM_CTLCOLOREDIT;
      ::SetTextColor(dc, hc ? ::GetSysColor(COLOR_WINDOWTEXT) : kPanelForeground);
      ::SetBkColor(dc, hc ? ::GetSysColor(COLOR_WINDOW) : (edit ? kFieldBackground : kPanelBackground));
      ::SetBkMode(dc, OPAQUE);
      return reinterpret_cast<LRESULT>(edit && state->edit_brush ? state->edit_brush : state->field_brush);
    }
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT) {
        POINT pt{};
        if (::GetCursorPos(&pt) && ::ScreenToClient(hwnd, &pt)) {
          const auto [mute, path] = HitTestCustom(state, pt);
          if (mute >= 0 || path) {
            ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
          }
        }
      }
      break;
    case WM_LBUTTONDOWN: {
      const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      const auto bar = ScrollMetrics(state);
      if (::PtInRect(&bar.track, pt)) {
        if (::PtInRect(&bar.thumb, pt)) {
          state->thumb_anchor = pt.y - bar.thumb.top;
          ::SetCapture(hwnd);
        } else {
          ScrollPanel(state, SB_VERT, pt.y < bar.thumb.top ? SB_PAGEUP : SB_PAGEDOWN);
        }
        return 0;
      }
      const auto [mute, path] = HitTestCustom(state, pt);
      if (mute >= 0) {
        ToggleMixerMute(state, mute);
        return 0;
      }
      if (path) {
        OpenExecutableFolder(state, state->view.path);
        return 0;
      }
      break;
    }
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
      if (state->thumb_anchor >= 0) {
        const auto bar = ScrollMetrics(state);
        const int delta = GET_Y_LPARAM(lparam) - bar.track.top - state->thumb_anchor;
        if (bar.Travel() > 0) ScrollTo(state, SB_VERT, ::MulDiv(delta, bar.limit, bar.Travel()));
        if (message == WM_LBUTTONUP) {
          state->thumb_anchor = -1;
          if (::GetCapture() == hwnd) ::ReleaseCapture();
        }
        return 0;
      }
      if (message == WM_MOUSEMOVE) {
        const POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
        const auto [mute, path] = HitTestCustom(state, pt);
        if (state->view.hover_mute != mute || state->view.hover_path != path) {
          state->view.hover_mute = mute;
          state->view.hover_path = path;
          if (mute >= 0 || path) {
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            ::TrackMouseEvent(&track);
          }
          RequestPaint(state);
        }
      }
      break;
    case WM_MOUSELEAVE:
      if (state->view.hover_mute != -1 || state->view.hover_path) {
        state->view.hover_mute = -1;
        state->view.hover_path = false;
        RequestPaint(state);
      }
      break;
    case WM_CAPTURECHANGED:
    case WM_CANCELMODE:
      state->thumb_anchor = -1;
      break;
    case WM_HSCROLL:
      if (auto control = reinterpret_cast<HWND>(lparam);
          control && ::GetParent(control) == hwnd && VolumeControl(::GetDlgCtrlID(control))) {
        const int value = static_cast<int>(::SendMessageW(control, TBM_GETPOS, 0, 0));
        QueueVolume(state, ::GetDlgCtrlID(control), value, LOWORD(wparam) == TB_ENDTRACK);
      } else if (!lparam)
        ScrollPanel(state, SB_HORZ, LOWORD(wparam));
      return 0;
    case WM_VSCROLL:
      if (!lparam) ScrollPanel(state, SB_VERT, LOWORD(wparam));
      return 0;
    case WM_MOUSEWHEEL: {
      POINT point{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      if (::ScreenToClient(hwnd, &point)) {
        point.x += state->scroll_x;
        if (::PtInRect(&state->viewport.layout.mixer, point) &&
            ScrollMixer(state, GET_WHEEL_DELTA_WPARAM(wparam)))
          return 0;
      }
      if (!ScrollMetrics(state).limit) break;
      state->wheel_delta += GET_WHEEL_DELTA_WPARAM(wparam);
      const int notches = state->wheel_delta / WHEEL_DELTA;
      state->wheel_delta %= WHEEL_DELTA;
      if (notches == 0) return 0;
      UINT lines = 3;
      ::SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
      if (lines == WHEEL_PAGESCROLL) {
        ScrollPanel(state, SB_VERT, notches > 0 ? SB_PAGEUP : SB_PAGEDOWN);
      } else if (lines > 0) {
        ScrollPanel(state, SB_VERT, notches > 0 ? SB_LINEUP : SB_LINEDOWN,
                    std::abs(notches) * static_cast<int>(std::min(lines, 100u)));
      }
      return 0;
    }
    case WM_TIMER:
      if (wparam == kAdminTaskTimer) {
        PollAdminTask(state);
        return 0;
      }
      if (wparam == kInstallTimer) {
        FinishInstallationScan(state);
        return 0;
      }
      if (wparam == kStatusTimer) {
        SetStatus(state, L"");
        return 0;
      }
      if (wparam == kHostExitTimer) {
        PollHosts(state);
        SyncActionButtons(state);
        return 0;
      }
      if (wparam == kPlacementTimer) {
        FinishPlacement(state);
        return 0;
      }
      if (wparam == kVolumeTimer) {
        FlushVolume(state);
        return 0;
      }
      if (wparam == kLiveTimer) {
        if (state->suspended || !::IsWindowVisible(hwnd) || state->closing) {
          ::KillTimer(hwnd, kLiveTimer);
          return 0;
        }
        const auto now = ::GetTickCount64();
        if (state->live_burst_until && now > state->live_burst_until) {
          state->live_burst_until = 0;
          ::SetTimer(hwnd, kLiveTimer, 550, nullptr);
          RefreshLive(state, true);
          if (state->waiting_for_tile) {
            state->waiting_for_tile.reset();
            SetStatus(state, L"未收到新布局确认，已同步当前位置");
          }
        } else if (state->live_burst_until || state->view.page == Page::Home) {
          RefreshLive(state);
        }
        return 0;
      }
      if (wparam == kTweenTimer) {
        const int animated = state->view.animation;
        const float t = static_cast<float>(::GetTickCount64() - state->tween_start) / 235.f;
        if (t >= 1.f || !state->animations || !::IsWindowVisible(hwnd)) {
          state->view.animation = 0;
          state->view.progress = 1;
          ::KillTimer(hwnd, kTweenTimer);
        } else {
          state->view.progress = 1.f - std::exp(-6.8f * t) * std::cos(t * 7.1f);
        }
        if (animated) RequestPart(state, animated);
        return 0;
      }
      if (wparam == kTrayRetryTimerId) {
        ::KillTimer(hwnd, kTrayRetryTimerId);
        AddTrayIcon(state);
        return 0;
      }
      if (wparam == kRefreshTimerId) {
        PollPanel(state);
      }
      return 0;
    case kTrayMessage:
      if (lparam == WM_LBUTTONUP) {
        ShowFromTray(state);
      } else if (lparam == WM_RBUTTONUP) {
        POINT point{};
        ::GetCursorPos(&point);
        ShowTrayMenu(state, point);
      }
      return 0;
    case kUiBossMessage: {
      UpdateBossMode(state, SharedBossMode().value_or(wparam != 0));
      return 0;
    }
    case WM_CLOSE:
      HideToTray(state);
      return 0;
    case WM_QUERYENDSESSION:
      return TRUE;
    case WM_ENDSESSION:
      if (wparam != 0) {
        ExitControlPanel(state);
        return 0;
      }
      break;
    case WM_HOTKEY:
      if (wparam >= kSinglePinKey && wparam <= kPauseKeyboardKey) {
        if (lparam && lparam == state->panel_bindings[wparam - kSinglePinKey]) {
          if (wparam == kPauseKeyboardKey) {
            if (!state->view.recording && !state->closing && !state->boss_hidden) PauseAllKeyboards(state);
          } else {
            TogglePinnedGames(state, wparam == kAllPinKey);
          }
        }
        return 0;
      }
      break;
    case WM_DESTROY:
      state->closing = true;
      ReleasePanelKeys(state);
      state->scan.thread.request_stop();
      ::KillTimer(hwnd, kAdminTaskTimer);
      ::KillTimer(hwnd, kInstallTimer);
      FlushVolume(state);
      ::KillTimer(hwnd, kRefreshTimerId);
      if (state->managed_changes != INVALID_HANDLE_VALUE) {
        ::FindCloseChangeNotification(state->managed_changes);
        state->managed_changes = INVALID_HANDLE_VALUE;
      }
      StopAllHosts(state);
      wlp::app::PublishSelectedHostPid(hwnd, 0);
      RemoveTrayIcon(state);
      if (state->audio) {
        state->audio->Shutdown();
        state->audio.reset();
      }
#ifndef WLP_UI_PRIVATE_DESKTOP_TEST
      {
        std::error_code ec;
        std::filesystem::remove(wlp::app::UiAudioStateFile(state->data_directory), ec);
      }
#endif
      ::PostQuitMessage(0);
      return 0;
    case WM_NCDESTROY:
      state->scene.Release();
      if (state->field_brush) {
        ::DeleteObject(state->field_brush);
        state->field_brush = nullptr;
      }
      if (state->edit_brush) {
        ::DeleteObject(state->edit_brush);
        state->edit_brush = nullptr;
      }
      if (state->panel_font) {
        ::DeleteObject(state->panel_font);
        state->panel_font = nullptr;
      }
      break;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, message, wparam, lparam);
}

// ---------------------------------------------------------------------------
// Hidden command-line helpers (no window, used by no-foreground automation and
// for support diagnostics).
// ---------------------------------------------------------------------------

int RunHotkeyValidation(const std::wstring& spec) {
  HotkeyCheck check = CheckHotkey(spec, /*boss=*/true);
  ProbeHotkey(check);
  UiLog(L"validate-hotkey input=\"" + spec + L"\" result=" + HotkeyResultName(check.result) +
        L" canonical=\"" + check.canonical + L"\" error=" + std::to_wstring(check.error) + L" detail=" +
        check.message);
  switch (check.result) {
    case HotkeyResult::Ok:
      return 0;
    case HotkeyResult::SyntaxError:
    case HotkeyResult::Reserved:
      return 1;
    case HotkeyResult::Conflict:
      return 2;
    case HotkeyResult::Dangerous:
      return 3;
  }
  return 1;
}

// One-shot migration helper: reads the (possibly legacy ANSI/GBK) profile and
// settings INI files and rewrites them as UTF-8 with BOM. Idempotent; exposed as
// `Galatea --ini-migrate` for installers and tests.
int RunIniMigration() {
  AppState state;
  g_state = &state;
  LoadProfiles(&state);
  std::vector<IniSection> settings;
  bool ok = wlp::LoadIniForUpdate(state.settings_path, &settings);
  for (const Profile& profile : state.library.profiles) {
    if (!ok || !SaveProfile(&state, profile)) {
      ok = false;
      break;
    }
  }
  if (ok) {
    for (const auto& field : kHotkeys) SetIniValue(settings, L"hotkeys", field.key, state.*(field.value));
    SetIniValue(settings, L"ui", L"hide_taskbar", state.option_hide_taskbar ? L"1" : L"0");
    SetIniValue(settings, L"ui", L"audio_duck", state.option_audio_duck ? L"1" : L"0");
    SetIniValue(settings, L"ui", L"eco", state.option_eco ? L"1" : L"0");
    SetIniValue(settings, L"ui", L"auto_takeover", state.auto_takeover ? L"1" : L"0");
    ok = SaveIniDocument(state.settings_path, settings);
  }
  UiLog(ok ? L"ini migration: profiles + settings rewritten as UTF-8" : L"ini migration failed");
  g_state = nullptr;
  return ok ? 0 : 1;
}

int RunTrayQuery() {
  const HWND panel = FindControlPanelWindow();
  if (panel == nullptr) {
    UiLog(L"query-tray: no WlpNativeControlPanel window found");
    return 2;
  }
  NOTIFYICONIDENTIFIER identifier{};
  identifier.cbSize = sizeof(identifier);
  identifier.hWnd = panel;
  identifier.uID = kTrayIconId;
  RECT rect{};
  const HRESULT result = ::Shell_NotifyIconGetRect(&identifier, &rect);
  const bool present = SUCCEEDED(result);
  UiLog(L"query-tray hwnd=" + HexWindow(panel) + L" visible=" +
        std::wstring(::IsWindowVisible(panel) != FALSE ? L"1" : L"0") + L" tray_present=" +
        std::wstring(present ? L"1" : L"0") + L" hr=" + std::to_wstring(static_cast<long long>(result)));
  return present ? 0 : 1;
}

int RunQuitRequest() {
  const HWND panel = FindControlPanelWindow();
  if (panel == nullptr) {
    UiLog(L"quit: no WlpNativeControlPanel window found");
    return 1;
  }
  if (::PostMessageW(panel, g_quit_message, 0, 0) == FALSE) {
    UiLog(L"quit: PostMessage failed error=" + std::to_wstring(::GetLastError()));
    return 2;
  }
  UiLog(L"quit: requested shutdown of " + HexWindow(panel));
  return 0;
}

int RunControlPanel(HINSTANCE instance, int show_command, bool start_hidden, StartupMode startup_mode) {
  AppState state;
  g_state = &state;
  state.instance = instance;
  HANDLE instance_mutex = ::CreateMutexW(nullptr, FALSE, kSingleInstanceMutex);
  const DWORD mutex_error = ::GetLastError();
  const bool already_running = instance_mutex != nullptr && mutex_error == ERROR_ALREADY_EXISTS;
  if (instance_mutex == nullptr) {
    UiLog(L"single-instance mutex create failed error=" + std::to_wstring(mutex_error) +
          L"; continuing without it");
  }
  const HWND existing = FindControlPanelWindow();
  if (already_running || existing != nullptr) {
    if (start_hidden) {
      // A hidden start is only an automation/diagnostic path: never steal the
      // foreground from the element that is already running.
      UiLog(L"single-instance: hidden start ignored, a control panel already exists");
      if (instance_mutex != nullptr) ::CloseHandle(instance_mutex);
      g_state = nullptr;
      return 0;
    }
    UiLog(L"single-instance: control panel already running (mutex_already_exists=" +
          std::wstring(already_running ? L"1" : L"0") + L"); activating it");
    const bool activated = ActivateExistingInstance(existing);
    if (instance_mutex != nullptr) ::CloseHandle(instance_mutex);
    g_state = nullptr;
    return activated ? 0 : 2;
  }

  LoadProfiles(&state);
  state.startup_pending = wlp::app::AllowsStartupLaunch(startup_mode, state.auto_takeover);
  INITCOMMONCONTROLSEX controls{};
  controls.dwSize = sizeof(controls);
  controls.dwICC = ICC_BAR_CLASSES | ICC_STANDARD_CLASSES;
  ::InitCommonControlsEx(&controls);

  WNDCLASSEXW window_class{};
  window_class.cbSize = sizeof(window_class);
  window_class.lpfnWndProc = &WndProc;
  window_class.hInstance = instance;
  window_class.lpszClassName = kWindowClass;
  window_class.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
  window_class.hbrBackground = nullptr;
  window_class.hIcon = ::LoadIconW(instance, MAKEINTRESOURCEW(IDI_GALATEA));
  window_class.hIconSm = static_cast<HICON>(::LoadImageW(instance, MAKEINTRESOURCEW(IDI_GALATEA), IMAGE_ICON,
                                                         ::GetSystemMetrics(SM_CXSMICON),
                                                         ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
  if (::RegisterClassExW(&window_class) == 0) {
    UiLog(L"RegisterClassEx failed error=" + std::to_wstring(::GetLastError()));
    if (instance_mutex != nullptr) ::CloseHandle(instance_mutex);
    g_state = nullptr;
    return 1;
  }

  HWND window = ::CreateWindowExW(0, kWindowClass, kWindowTitle, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
                                  CW_USEDEFAULT, CW_USEDEFAULT, kDefaultPanelWidth, kDefaultPanelHeight,
                                  nullptr, nullptr, instance, nullptr);
  if (window == nullptr) {
    UiLog(L"CreateWindowEx failed error=" + std::to_wstring(::GetLastError()));
    if (instance_mutex != nullptr) ::CloseHandle(instance_mutex);
    g_state = nullptr;
    return 1;
  }
  if (start_hidden || state.boss_hidden) {
    ::ShowWindow(window, SW_HIDE);
  } else {
    ::ShowWindow(window, show_command == 0 ? SW_SHOW : show_command);
  }
  ::UpdateWindow(window);

  MSG message{};
  while (::GetMessageW(&message, nullptr, 0, 0) > 0) {
    if (message.message == WM_KEYDOWN || message.message == WM_SYSKEYDOWN) {
      state.keyboard_focus = true;
      const HWND focus = ::GetFocus();
      const int id = ::GetDlgCtrlID(focus);
      if (state.view.recording && CaptureShortcut(&state, focus, message.message, message.wParam)) continue;
      if (message.wParam == VK_TAB) {
        const int step = (::GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1;
        auto it = std::find(kTabOrder.begin(), kTabOrder.end(), id);
        for (size_t i = 0; i < kControlCount; ++i) {
          if (step > 0) {
            if (it == kTabOrder.end() || ++it == kTabOrder.end()) it = kTabOrder.begin();
          } else {
            if (it == kTabOrder.begin()) it = kTabOrder.end();
            --it;
          }
          const int next = *it;
          const auto& layout = state.viewport.layout;
          if (!layout.Visible(next) || !::IsWindowEnabled(::GetDlgItem(window, next))) continue;
          if (!FixedControl(next)) RevealControl(&state, next);
          ::SetFocus(::GetDlgItem(window, next));
          if (HotkeyEdit(next)) ::SendDlgItemMessageW(window, next, EM_SETSEL, 0, -1);
          break;
        }
        continue;
      }
      if (message.wParam == VK_ESCAPE && !state.boss_hidden && ::IsWindowVisible(window)) {
        if (state.placement)
          CancelPlacement(&state);
        else if (state.view.page != Page::Home)
          Visit(&state, Page::Home);
        else
          HideToTray(&state);
        continue;
      }
    }
    ::TranslateMessage(&message);
    ::DispatchMessageW(&message);
  }
  if (instance_mutex != nullptr) ::CloseHandle(instance_mutex);
  g_state = nullptr;
  return static_cast<int>(message.wParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int show_command) {
  ::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  // Registered message ids are shared with the shell/host; resolve them before
  // dispatching any command or creating the window.
  g_taskbar_created_message = ::RegisterWindowMessageW(kTaskbarCreatedMessageName);
  g_activate_message = ::RegisterWindowMessageW(kActivateMessageName);
  g_quit_message = ::RegisterWindowMessageW(kQuitMessageName);

  const std::vector<std::wstring> arguments = CommandLineArguments();
  int exit_code = 0;
  std::wstring validate_spec;
  bool have_validate = false;
  GetArgumentValue(arguments, L"--validate-hotkey", &validate_spec, &have_validate);
  if (have_validate) {
    exit_code = RunHotkeyValidation(validate_spec);
  } else if (HasArgument(arguments, L"--query-tray")) {
    exit_code = RunTrayQuery();
  } else if (HasArgument(arguments, L"--quit")) {
    exit_code = RunQuitRequest();
  } else if (HasArgument(arguments, L"--ini-migrate")) {
    exit_code = RunIniMigration();
  } else if (HasArgument(arguments, L"--autostart-enable")) {
    exit_code = SetAutostartEnabled(true) ? 0 : 1;
  } else if (HasArgument(arguments, L"--autostart-disable")) {
    exit_code = SetAutostartEnabled(false) ? 0 : 1;
  } else if (HasArgument(arguments, L"--autostart-query")) {
    exit_code = IsAutostartEnabled() ? 0 : 1;
  } else {
    exit_code = RunControlPanel(instance, show_command, HasArgument(arguments, L"--hidden"),
                                ResolveStartupMode(arguments));
  }

  ::CoUninitialize();
  return exit_code;
}
