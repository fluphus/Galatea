// Galatea wallpaper host.
//
// SAFETY: this executable is inert by default. It never creates a window or
// touches the desktop unless invoked as:
//     GalateaHost host --apply --confirm-desktop-mutation
// `probe`, `plan`, `selftest` are read-only / pure CPU and are the only modes
// that are safe for automated checks and CI.
#include <windows.h>
#include <objbase.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#pragma comment(lib, "shell32.lib")

#include "app/admin_request.h"
#include "app/capture_idle.h"
#include "app/capture_surface.h"
#include "app/floating_game.h"
#include "app/game_audio_worker.h"
#include "app/game_session.h"
#include "app/host_cli.h"
#include "app/host_hotkeys.h"
#include "app/host_signals.h"
#include "app/host_tray.h"
#include "app/hotkey_spec.h"
#include "app/layout_adjustment.h"
#include "app/layout_store.h"
#include "app/managed_files.h"
#include "app/panel_payload.h"
#include "app/ui_control_state.h"
#include "audio/AudioPolicy.h"
#include "audio/AudioSessionController.h"
#include "common/config.h"
#include "common/error.h"
#include "common/format.h"
#include "common/ini_document.h"
#include "common/log.h"
#include "common/selftest.h"
#include "common/win32_util.h"
#include "desktop/compose_target.h"
#include "desktop/desktop_host.h"
#include "desktop/topology.h"
#include "interaction/desktop_hit_test.h"
#include "interaction/game_mouse.h"
#include "interaction/pointer_router.h"
#include "pipeline/area_downscale.h"
#include "pipeline/common.h"
#include "pipeline/d3d11_context.h"
#include "pipeline/wgc_capture.h"
#include "power/PowerStateDetector.h"

#ifndef WLP_VERSION_STRING
#define WLP_VERSION_STRING "0.0.0-dev"
#endif
#ifndef WLP_BUILD_CONFIG
#define WLP_BUILD_CONFIG "unknown"
#endif

namespace {

using wlp::AppConfig;
using wlp::Error;
using wlp::Format;
using wlp::Status;
using wlp::app::AudioPowerMode;
using wlp::app::BossState;
using wlp::app::CaptureWindowIdentity;
using wlp::app::EcoQos;
using wlp::app::GameWindow;
using wlp::app::HostAction;
using wlp::app::HostCliOptions;
using wlp::app::HostCommand;
using wlp::app::HostSignalSecurity;
using wlp::app::HostTrayIcon;
using wlp::app::HotkeyModifiers;
using wlp::app::InputHotkey;
using wlp::app::InputHotkeyKind;
using wlp::app::IsReservedKeyboardHotkey;
using wlp::app::ParseInputHotkey;
using wlp::app::TrayCommand;
using wlp::app::WindowSnapshot;
using wlp::interaction::PointerRouter;
using wlp::win32::ConsoleStream;
using wlp::win32::ConsoleWriteLine;
using wlp::win32::UniqueHandle;

struct LoadedConfig {
  AppConfig config;
  std::vector<std::wstring> warnings;
  std::wstring path;
};

bool FileExists(const std::wstring& path) {
  const DWORD attributes = ::GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

bool LoadAppConfig(const HostCliOptions& options, LoadedConfig* loaded) {
  loaded->config = AppConfig{};
  std::wstring path = options.config_path;
  bool explicit_path = options.config_path_explicit;
  if (path.empty()) {
    path = wlp::win32::GetLocalAppDataPath() + L"\\config.ini";
  }
  loaded->path = path;
  if (explicit_path || FileExists(path)) {
    wlp::Result<wlp::ConfigLoadResult> result = wlp::LoadConfigFile(path);
    if (!result.ok()) {
      if (explicit_path) {
        loaded->warnings.push_back(
            Format(L"failed to load config '{}': {}", path, result.error().ToString()));
        return false;
      }
      loaded->warnings.push_back(
          Format(L"failed to load config '{}': {} (using defaults)", path,
                 result.error().ToString()));
    } else {
      wlp::ConfigLoadResult config_result = std::move(result).value();
      loaded->config = config_result.config;
      loaded->warnings = std::move(config_result.warnings);
    }
  } else {
    loaded->warnings.push_back(Format(L"config '{}' not found (using defaults)", path));
  }

  if (loaded->config.log.file_path.empty()) {
    loaded->config.log.file_path = wlp::DefaultLogFilePath();
  }
  if (options.log_level.has_value()) loaded->config.log.level = *options.log_level;
  if (options.no_log_file) loaded->config.log.to_file = false;
  if (options.force_transparent.has_value()) {
    loaded->config.host.force_transparent = *options.force_transparent;
  }
  if (options.send_052c_timeout_ms.has_value()) {
    loaded->config.host.send_052c_timeout_ms = *options.send_052c_timeout_ms;
  }
  if (options.monitor_index.has_value()) {
    loaded->config.host.monitor_index = *options.monitor_index;
  }
  if (!options.monitor_id.empty()) {
    loaded->config.host.monitor_id = options.monitor_id;
  }
  return true;
}

void InitializeLogger(const LoadedConfig& loaded) {
  wlp::LogOptions log_options;
  log_options.level = loaded.config.log.level;
  log_options.to_debugger = loaded.config.log.to_debugger;
  log_options.to_file = loaded.config.log.to_file;
  log_options.file_path = loaded.config.log.file_path;
  log_options.truncate_file = false;
  const Status status = wlp::Logger::Instance().Initialize(log_options);
  if (!status.ok()) {
    ConsoleWriteLine(Format(L"warning: logger init failed: {}", status.error().ToString()),
                     ConsoleStream::Err);
    wlp::LogOptions debugger_only;
    debugger_only.level = loaded.config.log.level;
    debugger_only.to_debugger = true;
    debugger_only.to_file = false;
    wlp::Logger::Instance().Initialize(debugger_only);
  }
  for (const std::wstring& warning : loaded.warnings) {
    wlp::LogWarn(L"config: {}", warning);
    ConsoleWriteLine(Format(L"config warning: {}", warning), ConsoleStream::Err);
  }
}

void LogStartup(const HostCliOptions& options, const LoadedConfig& loaded) {
  const wlp::win32::VersionInfo os_version = wlp::win32::GetOsVersion();
  wlp::LogInfo(L"GalateaHost {} starting (build {}, pid {}, os build {})",
               wlp::win32::Utf8ToWide(WLP_VERSION_STRING),
               wlp::win32::Utf8ToWide(WLP_BUILD_CONFIG), ::GetCurrentProcessId(),
               os_version.build);
  wlp::LogInfo(L"command={} config='{}' log='{}'",
               options.command == HostCommand::Probe      ? L"probe"
               : options.command == HostCommand::Plan     ? L"plan"
               : options.command == HostCommand::Host     ? L"host"
               : options.command == HostCommand::Selftest ? L"selftest"
                                                          : L"other",
               loaded.path, wlp::Logger::Instance().file_path());
}

std::wstring BoolText(bool value) { return value ? L"yes" : L"no"; }

int RunProbe(const AppConfig& config) {
  (void)config;
  wlp::desktop::DesktopHost host;
  const wlp::Result<wlp::desktop::DesktopObservation> result = host.Probe();
  if (!result.ok()) {
    ConsoleWriteLine(Format(L"probe failed: {}", result.error().ToString()), ConsoleStream::Err);
    return 1;
  }
  const wlp::desktop::DesktopObservation& obs = host.observation();
  ConsoleWriteLine(Format(L"OS build:            {} ({})", obs.os_build,
                          obs.os_build_known ? L"known" : L"unknown"));
  ConsoleWriteLine(Format(L"Progman:             0x{:X} exstyle=0x{:08X} raised={}",
                          reinterpret_cast<uintptr_t>(obs.progman), obs.progman_ex_style,
                          BoolText(obs.raised_exstyle)));
  ConsoleWriteLine(
      Format(L"SHELLDLL_DefView:    0x{:X} present={} exstyle=0x{:08X} layered={} visible={}",
             reinterpret_cast<uintptr_t>(obs.defview), BoolText(obs.defview_present),
             obs.defview_ex_style, BoolText(obs.defview_layered), BoolText(obs.defview_visible)));
  ConsoleWriteLine(Format(L"WorkerW:             0x{:X} present={} visible={} fullscreen={}",
                          reinterpret_cast<uintptr_t>(obs.workerw), BoolText(obs.workerw_present),
                          BoolText(obs.workerw_visible), BoolText(obs.workerw_fullscreen)));
  ConsoleWriteLine(
      Format(L"GetCurrentMonitorTopologyId export: {}", BoolText(obs.has_topology_id_export)));
  ConsoleWriteLine(
      Format(L"Progman direct children (top->bottom, {}):", obs.progman_children.size()));
  for (size_t i = 0; i < obs.progman_children.size(); ++i) {
    const wlp::desktop::DesktopChild& child = obs.progman_children[i];
    ConsoleWriteLine(Format(L"  [{}] 0x{:X} class='{}' title='{}' pid={} style=0x{:08X} "
                            L"ex=0x{:08X} visible={} rect={}",
                            i, reinterpret_cast<uintptr_t>(child.hwnd), child.class_name,
                            child.title, child.process_id, child.style, child.ex_style,
                            BoolText(child.visible), wlp::win32::RectToString(child.rect)));
  }
  const std::vector<wlp::win32::MonitorInfo> monitors = wlp::win32::EnumerateMonitors();
  ConsoleWriteLine(Format(L"Monitors ({}):", monitors.size()));
  for (size_t i = 0; i < monitors.size(); ++i) {
    ConsoleWriteLine(Format(L"  [{}] '{}' id='{}' rect={} work={} primary={}", i,
                            monitors[i].device_name, monitors[i].stable_id,
                            wlp::win32::RectToString(monitors[i].rect),
                            wlp::win32::RectToString(monitors[i].work),
                            BoolText(monitors[i].primary)));
  }
  return 0;
}

int RunPlan(const AppConfig& config) {
  wlp::desktop::DesktopHost host;
  const wlp::Result<wlp::desktop::DesktopObservation> result = host.Probe();
  if (!result.ok()) {
    ConsoleWriteLine(Format(L"probe failed: {}", result.error().ToString()), ConsoleStream::Err);
    return 1;
  }
  const wlp::desktop::HostPlan plan = host.BuildPlan(config.host);
  ConsoleWriteLine(Format(L"plan.status:          {}", wlp::desktop::ToString(plan.status)));
  ConsoleWriteLine(Format(L"plan.mode:            {}", wlp::desktop::ToString(plan.mode)));
  ConsoleWriteLine(
      Format(L"force_transparent:    {}", wlp::desktop::ToString(plan.force_transparent)));
  ConsoleWriteLine(
      Format(L"send 0x052C:          {}",
             BoolText(plan.force_transparent ==
                      wlp::desktop::ForceTransparentAction::SendMessage052C)));
  ConsoleWriteLine(Format(L"create WS_CHILD:      {}", BoolText(plan.create_child_window)));
  ConsoleWriteLine(Format(L"SetParent(Progman):   {}", BoolText(plan.parent_to_progman)));
  ConsoleWriteLine(Format(L"insert below DefView: {} (anchor present: {})",
                          BoolText(plan.insert_below_defview),
                          BoolText(plan.insert_below_defview)));
  ConsoleWriteLine(L"z-order correction:   own layer only (leave WorkerW in place)");
  ConsoleWriteLine(Format(L"DirectComposition:    {}", BoolText(plan.use_dcomp)));
  ConsoleWriteLine(Format(L"summary: {}", plan.summary));
  for (const std::wstring& warning : plan.warnings) {
    ConsoleWriteLine(Format(L"warning: {}", warning), ConsoleStream::Err);
  }
  return plan.status == wlp::desktop::PlanStatus::Ready ? 0 : 2;
}

struct CaptureTarget {
  HWND hwnd = nullptr;
  DWORD pid = 0;
};

bool ContainsNoCaseInsensitive(std::wstring_view text, std::wstring_view needle) {
  if (needle.empty()) return true;
  const size_t count = text.size();
  if (needle.size() > count) return false;
  for (size_t i = 0; i + needle.size() <= count; ++i) {
    bool match = true;
    for (size_t j = 0; j < needle.size(); ++j) {
      if (::towlower(text[i + j]) != ::towlower(needle[j])) {
        match = false;
        break;
      }
    }
    if (match) return true;
  }
  return false;
}

struct FindCaptureWindowContext {
  DWORD pid = 0;
  std::wstring class_name;
  std::wstring title;
  HWND best = nullptr;
  LONG best_area = 0;
};

BOOL CALLBACK EnumCaptureWindowsProc(HWND hwnd, LPARAM lparam) {
  auto* context = reinterpret_cast<FindCaptureWindowContext*>(lparam);
  if (context == nullptr || hwnd == nullptr || ::IsWindowVisible(hwnd) == FALSE) {
    return TRUE;
  }
  DWORD pid = 0;
  ::GetWindowThreadProcessId(hwnd, &pid);
  if (context->pid != 0 && pid != context->pid) return TRUE;

  wchar_t class_name[256]{};
  ::GetClassNameW(hwnd, class_name, 256);
  if (!context->class_name.empty() && _wcsicmp(class_name, context->class_name.c_str()) != 0) {
    return TRUE;
  }
  if (wcscmp(class_name, L"Progman") == 0 || wcscmp(class_name, L"WorkerW") == 0 ||
      wcscmp(class_name, L"Shell_TrayWnd") == 0 ||
      wcscmp(class_name, L"Shell_SecondaryTrayWnd") == 0) {
    return TRUE;
  }
  wchar_t title[512]{};
  ::GetWindowTextW(hwnd, title, 512);
  if (!context->title.empty() && !ContainsNoCaseInsensitive(title, context->title)) {
    return TRUE;
  }

  RECT rect{};
  if (::GetWindowRect(hwnd, &rect) == FALSE) return TRUE;
  const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
  if (area > context->best_area) {
    context->best_area = area;
    context->best = hwnd;
  }
  return TRUE;
}

Status ResolveCaptureTarget(const HostCliOptions& options, CaptureTarget* target) {
  if (target == nullptr) {
    return Status(Error(E_INVALIDARG, L"ResolveCaptureTarget", L"null target"));
  }
  if (options.capture_hwnd.has_value()) {
    const HWND hwnd = reinterpret_cast<HWND>(options.capture_hwnd.value());
    if (hwnd == nullptr || ::IsWindow(hwnd) == FALSE || ::GetAncestor(hwnd, GA_ROOT) != hwnd) {
      return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                          L"ResolveCaptureTarget", L"--capture-hwnd is not a valid window"));
    }
    target->hwnd = hwnd;
    ::GetWindowThreadProcessId(hwnd, &target->pid);
    if (options.capture_pid && *options.capture_pid != target->pid) {
      return Status(Error(E_INVALIDARG, L"ResolveCaptureTarget",
                          L"--capture-hwnd no longer belongs to --capture-pid"));
    }
    return Status::Ok();
  }

  FindCaptureWindowContext context{};
  context.pid = options.capture_pid.value_or(0);
  context.class_name = options.capture_class;
  context.title = options.capture_title;
  if (context.pid == 0 && context.class_name.empty() && context.title.empty()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"ResolveCaptureTarget",
                        L"capture mode needs --capture-hwnd/--capture-pid/--capture-class/"
                        L"--capture-title"));
  }
  ::EnumWindows(&EnumCaptureWindowsProc, reinterpret_cast<LPARAM>(&context));
  if (context.best == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_NOT_FOUND)),
                        L"ResolveCaptureTarget", L"no matching visible top-level window"));
  }
  target->hwnd = context.best;
  ::GetWindowThreadProcessId(context.best, &target->pid);
  return Status::Ok();
}

Status ResolveCaptureTargetWithTimeout(const HostCliOptions& options, uint32_t timeout_ms,
                                       CaptureTarget* target) {
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  Status last = Status(Error(E_FAIL, L"ResolveCaptureTargetWithTimeout", L"not resolved"));
  do {
    last = ResolveCaptureTarget(options, target);
    if (last.ok()) return last;
    ::Sleep(250);
  } while (::GetTickCount64() < deadline);
  return last;
}

void RemoveHostFile(const std::filesystem::path& path) {
  std::error_code error;
  std::filesystem::remove(path, error);
}

void RegisterManagedGame(const CaptureWindowIdentity& target, const std::wstring& layout_key) {
  const auto path = wlp::app::ManagedGameFile(::GetCurrentProcessId());
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  const auto pending = path.wstring() + L".tmp";
  std::ofstream file(pending, std::ios::binary | std::ios::trunc);
  file << "hwnd=0x" << std::hex << reinterpret_cast<uintptr_t>(target.hwnd) << "\n"
       << "pid=" << std::dec << target.pid << "\n"
       << "created=" << target.created << "\n"
       << "host_created=" << wlp::app::ProcessCreationTime(::GetCurrentProcessId()) << "\n";
  if (!layout_key.empty()) {
    file << "layout_key=" << wlp::win32::WideToUtf8(layout_key) << "\n";
  }
  file.close();
  if (!file || !::MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    RemoveHostFile(pending);
    wlp::LogWarn(L"cannot publish the managed target");
  }
}

std::wstring AudioLockName(const CaptureWindowIdentity& target) {
  return L"Local\\WlpGameAudioV2_" + std::to_wstring(target.pid) + L"_" +
         std::to_wstring(target.created);
}

void RecoverAudio(const CaptureWindowIdentity& target, wp::audio::AudioSessionController& audio) {
  const auto path = wlp::app::AudioStateFile(target);
  std::error_code error;
  if (!std::filesystem::exists(path, error)) return;
  wp::audio::SessionRestoreStore previous;
  if (previous.LoadFromFile(wlp::win32::WideToUtf8(path.wstring()))) {
    audio.RefreshSessions();
    const auto sessions = audio.GameSessions();
    auto& store = audio.restoreStore();
    for (const auto& entry : previous.entries()) {
      const auto match = std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.processId == target.pid &&
               session.instanceIdentifier == entry.instanceIdentifier;
      });
      if (entry.modified && entry.processId == target.pid && match != sessions.end()) {
        store.RememberIfAbsent(entry.instanceIdentifier, {}, entry.processId, entry.originalMute,
                               entry.originalVolume);
        store.MarkModified(entry.instanceIdentifier);
      }
    }
    if (audio.RestoreAllOriginal()) {
      ConsoleWriteLine(L"audio journal: restored session values owed by a previous run");
    }
    if (audio.restoreStore().modifiedCount() == 0) RemoveHostFile(path);
  }
}

wp::power::PowerUiState ToPowerUiState(AudioPowerMode mode) {
  switch (mode) {
    case AudioPowerMode::Locked:
      return wp::power::PowerUiState::Locked;
    case AudioPowerMode::DisplayOff:
      return wp::power::PowerUiState::DisplayOff;
    case AudioPowerMode::Suspended:
      return wp::power::PowerUiState::Suspended;
    default:
      return wp::power::PowerUiState::ActiveVisible;
  }
}

class GameAudio {
 public:
  GameAudio(const CaptureWindowIdentity& target, const HostCliOptions& options,
            HostSignalSecurity& security)
      : target_(target),
        lease_(security.Mutex(AudioLockName(target).c_str())),
        duck_(options.audio_duck),
        start_muted_(options.start_muted),
        volume_(options.game_volume),
        data_dir_(wlp::win32::GetLocalAppDataPath()) {
    policy_config_.duckVolume =
        std::clamp(static_cast<float>(options.audio_duck_volume) / 100.0F, 0.0F, 1.0F);
    policy_config_.muteWhenLocked = options.mute_when_locked;
    policy_config_.muteWhenDisplayOff = options.mute_when_display_off;
    policy_config_.muteWhenSuspended = options.mute_when_suspended;
    // Ignore Wallpaper Engine and any user-configured background processes by default
    // so --audio-duck never falsely ducks the game due to coexisting wallpapers.
    ignore_exes_ = {L"wallpaper32.exe", L"wallpaper64.exe", L"webwallpaper32.exe", L"ui32.exe"};
    for (const auto& extra : options.audio_duck_ignore) {
      ignore_exes_.push_back(extra);
    }
  }

  ~GameAudio() {
    if (!owns_lease_) return;
    controller_.Shutdown();
    Persist();
    ::ReleaseMutex(lease_.get());
  }

  void SetVolume(int volume) {
    volume = std::clamp(volume, 0, 100);
    start_muted_ = volume == 0;
    user_unmuted_ = volume > 0;
    volume_ = volume;
    dirty_ = true;
  }

  void Tick(ULONGLONG now, bool muted, bool native,
            AudioPowerMode power_mode = AudioPowerMode::ActiveVisible) {
    if (!target_.Matches()) return;
    if (!owns_lease_) {
      if (now < next_acquire_ || !lease_) return;
      next_acquire_ = now + 1000;
      if (!wlp::app::TryAcquire(lease_)) return;
      owns_lease_ = true;
      std::string error;
      if (!controller_.Initialize(&error)) {
        wlp::LogWarn(L"game audio unavailable: {}", wlp::win32::Utf8ToWide(error));
        ::ReleaseMutex(lease_.get());
        owns_lease_ = false;
        lease_.reset();
        return;
      }
      controller_.SetGamePids({target_.pid});
      RecoverAudio(target_, controller_);
      next_ignore_refresh_ = 0;
    }
    const bool power_mute_candidate = power_mode != AudioPowerMode::ActiveVisible;
    // The worker coalesces unchanged requests and owns the polling interval.
    if (!dirty_ && !muted && !muted_ && !duck_ && !start_muted_ && volume_ < 0 &&
        !power_mute_candidate) {
      return;
    }
    if (duck_ && now >= next_ignore_refresh_) {
      next_ignore_refresh_ = now + 2000;
      RefreshDuckIgnorePids();
    }
    const auto scan = controller_.Scan();
    if (!target_.Matches()) return;
    std::vector<std::string> sessions;
    for (const auto& session : scan.sessions) {
      if (session.isGameSession) sessions.push_back(session.instanceIdentifier);
    }
    wp::audio::AudioPolicyInput input{};
    input.powerState = ToPowerUiState(power_mode);
    input.interactionMode = native;
    input.otherAppsPlaying = scan.otherAppsPlaying;
    const auto policy = wp::audio::EvaluatePolicy(policy_config_, input);
    const bool power_muted = policy.mode == wp::audio::AudioTargetMode::Mute;
    const bool ducked = duck_ && policy.mode == wp::audio::AudioTargetMode::Duck;
    const bool effective_muted = muted || power_muted || start_muted_ || volume_ == 0;
    if (!dirty_ && sessions == sessions_ && effective_muted == muted_ && ducked == ducked_) return;

    const float base_volume =
        volume_ >= 0 ? static_cast<float>(volume_) / 100.0F : 1.0F;
    const float desired_volume = ducked ? base_volume * policy.targetVolume : base_volume;
    const bool duck_transition = !dirty_ && sessions == sessions_ && !effective_muted && !muted_ &&
                                 ducked != ducked_;

    if (duck_transition) {
      // Smoothly ramp game session volume when entering/leaving ducking so audio
      // transitions are gentle rather than abrupt jumps.
      const float from_volume = ducked ? base_volume : base_volume * policy_config_.duckVolume;
      constexpr int kFadeSteps = 6;
      constexpr DWORD kStepMs = 25;
      for (int step = 1; step <= kFadeSteps; ++step) {
        if (!target_.Matches()) break;
        const float t = static_cast<float>(step) / static_cast<float>(kFadeSteps);
        controller_.SetGameVolume(from_volume + (desired_volume - from_volume) * t);
        if (step < kFadeSteps) ::Sleep(kStepMs);
      }
      if (!ducked && volume_ < 0) {
        controller_.RestoreAllOriginal();
      }
      ducked_ = ducked;
      Persist();
      return;
    }

    controller_.RestoreAllOriginal();
    if (volume_ >= 0 || effective_muted || ducked) {
      auto& store = controller_.restoreStore();
      for (const auto& session : controller_.GameSessions()) {
        if (!session.controllable) continue;
        store.RememberIfAbsent(session.instanceIdentifier, {}, session.processId, session.muted,
                               session.volume);
        store.MarkModified(session.instanceIdentifier);
      }
      Persist();
    }
    if (effective_muted) {
      if (volume_ >= 0) controller_.SetGameVolume(base_volume);
      controller_.SetGameMuted(true);
    } else {
      if (user_unmuted_) controller_.SetGameMuted(false);
      if (volume_ >= 0) controller_.SetGameVolume(base_volume);
      if (ducked) controller_.SetGameVolume(desired_volume);
    }
    sessions_ = std::move(sessions);
    dirty_ = false;
    muted_ = effective_muted;
    ducked_ = ducked;
    Persist();
  }

 private:
  void RefreshDuckIgnorePids() {
    auto ignored = wlp::app::ResolveProcessIdsByExeNames(ignore_exes_);
    for (uint32_t sibling_pid : wlp::app::CollectManagedGamePids(data_dir_, target_.pid)) {
      if (std::find(ignored.begin(), ignored.end(), sibling_pid) == ignored.end()) {
        ignored.push_back(sibling_pid);
      }
    }
    auto cfg = controller_.config();
    if (cfg.ignoredProcessIds != ignored) {
      cfg.ignoredProcessIds = std::move(ignored);
      controller_.SetConfig(cfg);
    }
  }

  void Persist() {
    const auto path = wlp::app::AudioStateFile(target_);
    if (controller_.restoreStore().modifiedCount() == 0) {
      RemoveHostFile(path);
      return;
    }
    const auto pending = path.wstring() + L".tmp";
    if (!controller_.SaveRestoreState(wlp::win32::WideToUtf8(pending)) ||
        !::MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      RemoveHostFile(pending);
      wlp::LogWarn(L"game audio recovery journal could not be saved");
    }
  }

  CaptureWindowIdentity target_;
  UniqueHandle lease_;
  bool owns_lease_ = false;
  wp::audio::AudioSessionController controller_;
  wp::audio::AudioPolicyConfig policy_config_{};
  std::vector<std::wstring> ignore_exes_;
  std::filesystem::path data_dir_;
  std::vector<std::string> sessions_;
  bool duck_ = false;
  bool start_muted_ = false;
  bool user_unmuted_ = false;
  int volume_ = -1;
  ULONGLONG next_acquire_ = 0;
  ULONGLONG next_ignore_refresh_ = 0;
  bool muted_ = false;
  bool ducked_ = false;
  bool dirty_ = true;
};

class ParkGuardian {
 public:
  bool Start(const CaptureWindowIdentity& target) {
    wchar_t exe[32768]{};
    const DWORD chars = ::GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    if (!chars || chars == std::size(exe)) return false;
    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    UniqueHandle release(::CreateEventW(&inherit, TRUE, FALSE, nullptr));
    UniqueHandle owner(::OpenProcess(SYNCHRONIZE, TRUE, ::GetCurrentProcessId()));
    if (!release || !owner) return false;
    HANDLE inherited[] = {owner.get(), release.get()};
    SIZE_T bytes = 0;
    ::InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<std::byte> attributes(bytes);
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!::InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) return false;
    const auto cleanup = wlp::win32::MakeScopeExit(
        [&] { ::DeleteProcThreadAttributeList(startup.lpAttributeList); });
    if (!::UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                     inherited, sizeof(inherited), nullptr, nullptr)) {
      return false;
    }
    std::wstring command = Format(L"\"{}\" __park-guardian {} {} {} {} {}", exe,
                                  reinterpret_cast<uintptr_t>(owner.get()),
                                  reinterpret_cast<uintptr_t>(release.get()),
                                  reinterpret_cast<uintptr_t>(target.hwnd), target.pid,
                                  target.created);
    PROCESS_INFORMATION child{};
    if (!::CreateProcessW(exe, command.data(), nullptr, nullptr, TRUE,
                          EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, nullptr,
                          &startup.StartupInfo, &child)) {
      return false;
    }
    ::CloseHandle(child.hThread);
    process_.reset(child.hProcess);
    release_ = std::move(release);
    return true;
  }

  void Complete() {
    if (!release_) return;
    ::SetEvent(release_.get());
    (void)::WaitForSingleObject(process_.get(), 300);
  }

 private:
  UniqueHandle process_;
  UniqueHandle release_;
};

int RunParkGuardian(int argc, wchar_t** argv) {
  if (argc != 7) return 2;
  uint64_t args[5]{};
  for (size_t i = 0; i < std::size(args); ++i) {
    wchar_t* end = nullptr;
    args[i] = ::wcstoull(argv[i + 2], &end, 10);
    if (!args[i] || !end || *end != L'\0') return 2;
  }
  UniqueHandle owner(reinterpret_cast<HANDLE>(args[0]));
  UniqueHandle release(reinterpret_cast<HANDLE>(args[1]));
  const CaptureWindowIdentity target{reinterpret_cast<HWND>(args[2]), static_cast<DWORD>(args[3]),
                                     args[4]};
  HANDLE handles[] = {release.get(), owner.get()};
  if (::WaitForMultipleObjects(static_cast<DWORD>(std::size(handles)), handles, FALSE, INFINITE) !=
      WAIT_OBJECT_0 + 1) {
    return 0;
  }
  HostSignalSecurity security;
  BossState boss(security);
  (void)boss.Poll();
  UniqueHandle lease = security.Mutex(target.LockName().c_str());
  if (!wlp::app::TryAcquire(lease)) return 0;
  const auto unlock = wlp::win32::MakeScopeExit([&] { ::ReleaseMutex(lease.get()); });
  if (!target.Matches()) {
    RemoveHostFile(target.StatePath(L"original"));
    return 0;
  }
  const auto journal = target.StatePath(L"original");
  WindowSnapshot original;
  if (wlp::app::LoadWindowSnapshot(journal, &original) && original.RestoreAndVerify(target.hwnd)) {
    RemoveHostFile(journal);
  }
  std::error_code error;
  if (std::filesystem::exists(wlp::app::AudioStateFile(target), error)) {
    auto audio_lease = security.Mutex(AudioLockName(target).c_str());
    if (!wlp::app::TryAcquire(audio_lease)) return 0;
    const auto unlock_audio =
        wlp::win32::MakeScopeExit([&] { ::ReleaseMutex(audio_lease.get()); });
    wp::audio::AudioSessionController audio;
    if (audio.Initialize()) {
      audio.SetGamePids({target.pid});
      RecoverAudio(target, audio);
    }
  }
  (void)wlp::app::PruneStaleManagedFiles(wlp::win32::GetLocalAppDataPath());
  return 0;
}

class CaptureHotkeys {
 public:
  CaptureHotkeys(HostSignalSecurity& security, const HostCliOptions& options)
      : entries_{{{HostAction::Boss, options.boss_hotkey},
                  {HostAction::Focus, options.focus_hotkey},
                  {HostAction::TogglePassthrough, options.interact_hotkey},
                  {HostAction::Layout, options.layout_hotkey}}} {
    ParseEntries(security);
  }

  ~CaptureHotkeys() {
    UnregisterAll();
    RemoveHostFile(wlp::app::HotkeyStatusFile(::GetCurrentProcessId()));
  }

  // Reloads hotkey specs live (e.g. when the user saves changes in Galatea)
  // so existing hosts and newly started hosts never split bindings.
  bool Reload(HostSignalSecurity& security, const std::wstring& boss, const std::wstring& focus,
              const std::wstring& interact, const std::wstring& layout) {
    const std::array<std::wstring, 4> next{boss, focus, interact, layout};
    bool changed = false;
    for (size_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].spec != next[i]) changed = true;
    }
    if (!changed) return false;
    UnregisterAll();
    for (size_t i = 0; i < entries_.size(); ++i) {
      entries_[i].spec = next[i];
      entries_[i].key = {};
      entries_[i].status = {};
      entries_[i].registered = false;
    }
    ParseEntries(security);
    next_retry_ = 0;
    (void)Refresh(::GetTickCount64());
    WriteStatusFile();
    return true;
  }

  bool Refresh(ULONGLONG now) {
    if (now < next_retry_) return false;
    const bool previously_owned_mouse = owns_mouse_;
    next_retry_ = now + 1500;
    bool status_dirty = false;
    for (auto& entry : entries_) {
      if (entry.spec.empty() || entry.registered || entry.status == L"invalid") continue;
      if (entry.key.kind != InputHotkeyKind::Keyboard) {
        owns_mouse_ = wlp::app::TryAcquire(mouse_owner_);
        entry.registered = owns_mouse_;
        status_dirty |= UpdateStatus(entry, owns_mouse_ ? L"mouse-ok" : L"conflict");
        continue;
      }
      entry.registered = ::RegisterHotKey(nullptr, static_cast<int>(entry.action),
                                          HotkeyModifiers(entry.key) | MOD_NOREPEAT,
                                          entry.key.virtual_key) != FALSE;
      status_dirty |= UpdateStatus(entry, entry.registered ? L"ok" : L"conflict");
    }
    if (status_dirty) WriteStatusFile();
    return owns_mouse_ != previously_owned_mouse;
  }

  void BindMouse(PointerRouter& pointer) const {
    if (!owns_mouse_) {
      pointer.SetBossHotkey(0, 0);
    } else {
      const auto& key = entries_.front().key;
      static constexpr UINT kMouseButtons[]{VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1,
                                            VK_XBUTTON2};
      const UINT button = key.kind == InputHotkeyKind::MouseWheel
                              ? (key.wheel_delta > 0 ? 0x100 : 0x101)
                              : kMouseButtons[key.mouse_button - 1];
      pointer.SetBossHotkey(button, HotkeyModifiers(key));
    }
    BindReservedHotkeys(pointer);
  }

  void BindReservedHotkeys(PointerRouter& pointer) const {
    std::vector<PointerRouter::ReservedHotkey> reserved;
    const auto add_key = [&](const InputHotkey& key) {
      if (key.valid && key.kind == InputHotkeyKind::Keyboard && key.virtual_key != 0) {
        const PointerRouter::ReservedHotkey item{key.virtual_key, HotkeyModifiers(key)};
        if (std::find(reserved.begin(), reserved.end(), item) == reserved.end()) {
          reserved.push_back(item);
        }
      }
    };
    for (const auto& entry : entries_) {
      if (entry.status != L"invalid") add_key(entry.key);
    }
    // Also reserve the panel's global shortcuts so hover keyboard forwarding
    // never swallows them before RegisterHotKey fires.
    std::wstring pin_spec = L"ctrl+alt+f8";
    std::wstring pin_all_spec = L"ctrl+alt+f7";
    std::wstring pause_spec = wlp::app::kDefaultPauseKeyboardHotkey;
    const std::wstring settings_path =
        (std::filesystem::path(wlp::win32::GetLocalAppDataPath()) / L"ui-settings.ini").wstring();
    std::vector<wlp::IniSection> sections;
    if (wlp::LoadIniDocument(settings_path, &sections)) {
      pin_spec = wlp::IniGetValue(sections, L"hotkeys", L"pin", pin_spec);
      pin_all_spec = wlp::IniGetValue(sections, L"hotkeys", L"pin_all", pin_all_spec);
      pause_spec = wlp::IniGetValue(sections, L"hotkeys", L"pause_keyboard", pause_spec);
    }
    InputHotkey parsed{};
    if (ParseInputHotkey(pin_spec, &parsed)) add_key(parsed);
    parsed = {};
    if (ParseInputHotkey(pin_all_spec, &parsed)) add_key(parsed);
    parsed = {};
    if (ParseInputHotkey(pause_spec, &parsed)) add_key(parsed);
    pointer.SetReservedHotkeys(std::move(reserved));
  }

  bool Accepts(const MSG& message, HWND layer) const {
    if (message.hwnd == layer) {
      return message.wParam >= static_cast<WPARAM>(HostAction::Focus) &&
             message.wParam <= static_cast<WPARAM>(HostAction::Layout);
    }
    if (message.hwnd) return false;
    const auto item = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& entry) {
      return static_cast<WPARAM>(entry.action) == message.wParam;
    });
    return item != entries_.end() && item->registered &&
           item->key.kind == InputHotkeyKind::Keyboard &&
           LOWORD(message.lParam) == HotkeyModifiers(item->key) &&
           HIWORD(message.lParam) == item->key.virtual_key;
  }

  wlp::app::RoutedHotkeyBindings RoutedBindings() const {
    wlp::app::RoutedHotkeyBindings result{};
    for (size_t i = 0; i < result.size(); ++i) {
      const auto entry = std::find_if(entries_.begin(), entries_.end(), [&](const Entry& item) {
        return item.action == wlp::app::kRoutedHotkeyActions[i];
      });
      if (entry != entries_.end() && entry->key.valid && entry->status != L"invalid") {
        result[i] = MAKELPARAM(HotkeyModifiers(entry->key), entry->key.virtual_key);
      }
    }
    return result;
  }

  const std::wstring& boss_spec() const { return entries_.front().spec; }

 private:
  struct Entry {
    HostAction action;
    std::wstring spec;
    InputHotkey key;
    std::wstring_view status;
    bool registered = false;
  };

  void UnregisterAll() {
    for (auto& entry : entries_) {
      if (entry.registered && entry.key.kind == InputHotkeyKind::Keyboard) {
        ::UnregisterHotKey(nullptr, static_cast<int>(entry.action));
      }
      entry.registered = false;
    }
    if (owns_mouse_ && mouse_owner_) {
      ::ReleaseMutex(mouse_owner_.get());
      owns_mouse_ = false;
    }
    mouse_owner_.reset();
  }

  void ParseEntries(HostSignalSecurity& security) {
    bool status_dirty = false;
    for (auto& entry : entries_) {
      if (entry.spec.empty()) {
        status_dirty |= UpdateStatus(entry, L"disabled");
        continue;
      }
      if (!ParseInputHotkey(entry.spec, &entry.key) ||
          (entry.key.kind == InputHotkeyKind::Keyboard &&
           IsReservedKeyboardHotkey(HotkeyModifiers(entry.key), entry.key.virtual_key)) ||
          (entry.action != HostAction::Boss &&
           (entry.key.kind != InputHotkeyKind::Keyboard || HotkeyModifiers(entry.key) == 0))) {
        status_dirty |= UpdateStatus(entry, L"invalid");
      } else if (entry.key.kind != InputHotkeyKind::Keyboard) {
        mouse_owner_ = security.Mutex(L"Local\\WlpBossMouseOwnerV2");
      }
    }
    if (status_dirty) WriteStatusFile();
  }

  bool UpdateStatus(Entry& entry, std::wstring_view status) {
    if (entry.status == status) return false;
    entry.status = status;
    wlp::LogInfo(L"hotkey '{}' (id {}): {}", entry.spec, static_cast<unsigned>(entry.action),
                 status);
    return true;
  }

  void WriteStatusFile() const {
    const auto path = wlp::app::HotkeyStatusFile(::GetCurrentProcessId());
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    const auto pending = path.wstring() + L".tmp";
    std::ofstream out(pending, std::ios::binary | std::ios::trunc);
    if (!out) return;
    static constexpr const char* kKeys[4] = {"boss", "focus", "interact", "layout"};
    for (size_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].status.empty()) continue;
      out << kKeys[i] << "=" << wlp::win32::WideToUtf8(entries_[i].status) << "\n"
          << kKeys[i] << "_spec=" << wlp::win32::WideToUtf8(entries_[i].spec) << "\n";
      if (i == 0) {
        out << "spec=" << wlp::win32::WideToUtf8(entries_[i].spec) << "\n";
      }
    }
    out.close();
    if (!out || !::MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
      RemoveHostFile(pending);
    }
  }

  std::array<Entry, 4> entries_;
  UniqueHandle mouse_owner_;
  bool owns_mouse_ = false;
  ULONGLONG next_retry_ = 0;
};

bool SameRectangles(const std::vector<RECT>& lhs, const std::vector<RECT>& rhs) {
  return lhs.size() == rhs.size() &&
         std::equal(lhs.begin(), lhs.end(), rhs.begin(), [](const RECT& a, const RECT& b) {
           return ::EqualRect(&a, &b) != FALSE;
         });
}

std::vector<RECT> FitTilesToCanvas(const std::vector<RECT>& requested, SIZE canvas, UINT dpi) {
  std::vector<RECT> result;
  for (const RECT& rect : requested) {
    result.push_back(wlp::interaction::detail::ReachablePicture(rect, canvas, dpi));
  }
  return result;
}

bool EveryTileCovered(wp::power::PowerStateDetector& detector, HWND layer,
                      const std::vector<RECT>& tiles, HWND source) {
  POINT origin{};
  RECT canvas{};
  if (!::ClientToScreen(layer, &origin) || !::GetClientRect(layer, &canvas)) return false;
  return !tiles.empty() && std::all_of(tiles.begin(), tiles.end(), [&](const RECT& tile) {
    RECT rect{};
    if (!::IntersectRect(&rect, &tile, &canvas)) return true;
    wp::power::OcclusionTarget target{};
    target.wallpaperRect = {origin.x + rect.left, origin.y + rect.top, rect.right - rect.left,
                            rect.bottom - rect.top};
    target.wallpaperWindow = layer;
    target.exclusions = {source};
    const auto result = detector.ComputeOcclusion(target);
    return result.known && result.visibleFraction <= 0.02F;
  });
}

AudioPowerMode CurrentAudioPowerMode(const wlp::desktop::SessionPowerState& power) {
  if (power.system_suspended) return AudioPowerMode::Suspended;
  if (power.session_locked) return AudioPowerMode::Locked;
  if (power.display_off) return AudioPowerMode::DisplayOff;
  return AudioPowerMode::ActiveVisible;
}

int RunCaptureHost(wlp::desktop::DesktopHost& host, const HostCliOptions& options,
                   const CaptureWindowIdentity& target, GameWindow& game,
                   HostSignalSecurity& security) {
  using wlp::app::CapturePlacement;
  using wlp::app::DrawOutcome;
  using wlp::app::FramePhase;
  using wlp::desktop::HasFlag;
  using wlp::desktop::ShellEventFlags;
  wlp::app::HostControls controls(security);
  wlp::app::PanelPayloadReader panel_payload;
  BossState boss(security);
  CaptureHotkeys hotkeys(security, options);
  wlp::app::HostHotkeyPeers hotkey_peers(security, target, hotkeys.RoutedBindings());
  wlp::app::GameSession session(game, wlp::app::AdapterForTarget(target, options.input_profile));
  auto& pointer = session.pointer();
  wlp::app::FloatingGame floating;
  wlp::app::CaptureSurface surface(host, target, session.overlay(), options.max_fps);
  wlp::app::GameAudioWorker audio([&target, &options, &security] {
    return GameAudio(target, options, security);
  });
  wp::power::PowerStateDetector eco_detector;
  EcoQos eco_qos;
  HWND layer = host.host_hwnd();
  ::ShowWindow(layer, SW_HIDE);
  bool keyboard_passthrough = options.keyboard_passthrough;
  if (session.Bind(layer)) {
    hotkeys.BindMouse(pointer);
    session.SetKeyboardPassthrough(keyboard_passthrough);
  }
  if (!wp::WgcCapture::InitializeApartment()) {
    ConsoleWriteLine(L"capture failed: C++/WinRT apartment initialization failed",
                     ConsoleStream::Err);
    return 1;
  }

  const auto canvas_for_host = [&] {
    return SIZE{static_cast<LONG>(host.compose_target()->width_px()),
                static_cast<LONG>(host.compose_target()->height_px())};
  };
  SIZE canvas = canvas_for_host();
  auto tiles = FitTilesToCanvas(options.capture_tiles, canvas, ::GetDpiForWindow(layer));
  if (tiles.empty() || wlp::app::LegacyFullCanvas(options.capture_tiles, canvas,
                                                  options.legacy_saved_tiles)) {
    tiles = {wlp::app::DefaultPicture(canvas, wlp::app::OtherPictures(layer), session.prefer_left())};
  }
  const auto initial_tiles = tiles;
  std::vector<RECT> drawn;
  std::vector<RECT> next_drawn;
  std::vector<RECT> current_region;
  SIZE last_published_source{};
  bool dirty = true;
  bool layout_dirty = false;
  bool layer_visible = false;
  bool layout = false;
  bool passthrough = !options.no_global_passthrough;
  bool user_paused = false;
  bool boss_active = false;
  bool boss_hid_target = false;
  wlp::app::CaptureIdle idle;
  bool eco_paused = false;
  bool power_paused = false;
  bool display_changing = false;
  bool running = true;
  bool failed = false;
  ULONGLONG next_ecocheck = 0;
  ULONGLONG next_zorder = 0;
  // Bounded GPU device-loss recovery budget (up to 6 attempts per 60 s window).
  unsigned device_recovery_attempts = 0;
  ULONGLONG device_recovery_window_start = 0;
  const ULONGLONG started = ::GetTickCount64();
  const auto publish_hotkey_state = [&] {
    hotkey_peers.Publish(layer, !session.wallpaper(), layout);
  };
  publish_hotkey_state();

  const auto save_layout = [&] {
    if (!layout_dirty) return;
    if (!wlp::app::SaveLayout(tiles, options.layout_key)) {
      ConsoleWriteLine(Format(L"layout save failed: {}", wlp::app::LayoutFilePath(options.layout_key)),
                       ConsoleStream::Err);
    }
    layout_dirty = false;
  };
  const auto collect_layout = [&] {
    size_t index = 0;
    RECT rect{};
    bool finished = false;
    while (pointer.TakeLayout(&index, &rect, &finished)) {
      if (index >= tiles.size() || ::IsRectEmpty(&rect)) continue;
      if (!::EqualRect(&tiles[index], &rect)) {
        tiles[index] = rect;
        layout_dirty = true;
        dirty = true;
      }
      if (finished) save_layout();
    }
  };
  const auto hide_layer = [&](bool discard_content) {
    collect_layout();
    session.Suspend();
    floating.Suspend();
    if (layer_visible && ::IsWindow(layer)) ::ShowWindow(layer, SW_HIDE);
    layer_visible = false;
    dirty = true;
    surface.Stop(discard_content);
  };
  const auto exit_layout = [&] {
    if (!layout) return;
    collect_layout();
    layout = false;
    dirty = true;
    save_layout();
    publish_hotkey_state();
  };
  const auto toggle_focus = [&] {
    if (boss_active || boss.Poll() || host.session_power_state().should_pause()) return;
    if (session.wallpaper() && session.PeerForeground()) return;
    exit_layout();
    save_layout();
    hide_layer(true);
    if (session.wallpaper()) {
      if (!session.OpenNative()) wlp::LogWarn(L"could not open the game as a regular window");
    } else {
      if (options.remember_position && game.RememberCurrentPosition()) {
        (void)wlp::app::SaveSavedWindowPosition(options.layout_key, game.user_rect());
      }
      session.ReturnToWallpaper();
      ConsoleWriteLine(L"wallpaper mode resumed");
    }
  };
  bool direct_control = false;
  const auto dispatch = [&](HostAction action) {
    if (!running) return;
    switch (action) {
      case HostAction::Stop:
        running = false;
        break;
      case HostAction::Focus:
        toggle_focus();
        break;
      case HostAction::Boss:
        boss.Toggle();
        break;
      case HostAction::TogglePassthrough:
        passthrough = !passthrough;
        break;
      case HostAction::EnablePassthrough:
        passthrough = true;
        break;
      case HostAction::DisablePassthrough:
        passthrough = false;
        break;
      case HostAction::EnableKeyboard:
        keyboard_passthrough = true;
        session.SetKeyboardPassthrough(true);
        break;
      case HostAction::DisableKeyboard:
        keyboard_passthrough = false;
        session.SetKeyboardPassthrough(false);
        break;
      case HostAction::PinLayer:
      case HostAction::UnpinLayer:
        if (action == HostAction::UnpinLayer ||
            (session.wallpaper() && !boss_active && !boss.Poll())) {
          floating.Request(layer, action == HostAction::PinLayer);
          dirty = true;
        }
        break;
      case HostAction::RaiseLayer:
        if (host.observation_valid() && !boss_active &&
            !(floating.requested()
                  ? floating.Raise()
                  : wlp::app::RaiseWallpaperLayer(layer, host.observation().defview))) {
          wlp::LogWarn(L"cannot reorder the selected wallpaper layer");
        }
        break;
      case HostAction::ZoomIn:
      case HostAction::ZoomOut:
      case HostAction::Center:
      case HostAction::RestoreLayout: {
        if (boss_active || host.session_power_state().should_pause()) break;
        collect_layout();
        if (action == HostAction::RestoreLayout) {
          tiles = FitTilesToCanvas(initial_tiles, canvas, ::GetDpiForWindow(layer));
        } else {
          if (drawn.empty() || drawn.size() != tiles.size()) break;
          const UINT dpi = ::GetDpiForWindow(layer);
          for (size_t i = 0; i < tiles.size(); ++i) {
            tiles[i] = wlp::app::AdjustPicture(action, drawn[i], canvas, dpi ? dpi : 96);
          }
        }
        dirty = layout_dirty = true;
        save_layout();
        break;
      }
      case HostAction::Layout:
        if (layout) {
          exit_layout();
        } else if (session.wallpaper() && !boss_active && !user_paused &&
                   !host.session_power_state().should_pause()) {
          layout = true;
          dirty = true;
        }
        break;
      case HostAction::PlacePicture: {
        const auto requested =
            panel_payload.TakePicture(wlp::app::FindPanelPayloadPublisher(), layer, canvas);
        if (!requested || !session.wallpaper() || !layer_visible || layout || user_paused ||
            power_paused || display_changing || boss_active || boss.Poll() || dirty ||
            !::IsWindowVisible(layer) || tiles.size() != 1 || drawn.size() != 1 ||
            !target.Matches() || session.PeerForeground() ||
            session.placement() != CapturePlacement::Ready ||
            !wlp::app::ValidPanelPicture(*requested, drawn.front(), canvas,
                                         ::GetDpiForWindow(layer))) {
          return;
        }
        if (!::EqualRect(&drawn.front(), &*requested)) {
          tiles.front() = *requested;
          dirty = layout_dirty = true;
          save_layout();
        }
        direct_control = true;
        return;
      }
      case HostAction::SetVolume: {
        const auto volume = panel_payload.TakeVolume(wlp::app::FindPanelPayloadPublisher(), layer);
        if (volume && !boss_active && !boss.Poll() && target.Matches()) audio.SetVolume(*volume);
        return;
      }
      case HostAction::ReloadHotkeys: {
        const std::wstring settings_path =
            (std::filesystem::path(wlp::win32::GetLocalAppDataPath()) / L"ui-settings.ini")
                .wstring();
        std::vector<wlp::IniSection> sections;
        if (wlp::LoadIniDocument(settings_path, &sections)) {
          const std::wstring next_boss =
              wlp::IniGetValue(sections, L"hotkeys", L"boss", hotkeys.boss_spec());
          const std::wstring next_focus = wlp::IniGetValue(sections, L"hotkeys", L"focus", L"");
          const std::wstring next_interact =
              wlp::IniGetValue(sections, L"hotkeys", L"interact", L"");
          const std::wstring next_layout = wlp::IniGetValue(sections, L"hotkeys", L"layout", L"");
          if (hotkeys.Reload(security, next_boss, next_focus, next_interact, next_layout)) {
            hotkey_peers.UpdateBindings(hotkeys.RoutedBindings());
            if (session.bound()) hotkeys.BindMouse(pointer);
            wlp::LogInfo(L"reloaded hotkeys live from ui-settings.ini");
          } else if (session.bound()) {
            hotkeys.BindReservedHotkeys(pointer);
          }
        }
        return;
      }
    }
    session.SetInteraction(passthrough, layout);
    publish_hotkey_state();
  };

  const auto dispatch_direct = [&](HostAction action) {
    if (action != HostAction::PlacePicture && action != HostAction::SetVolume &&
        action != HostAction::ReloadHotkeys) {
      direct_control = true;
    }
    dispatch(action);
  };
  HostTrayIcon tray;
  const auto tray_dispatch = [&](TrayCommand command) {
    switch (command) {
      case TrayCommand::TogglePause:
        user_paused = !user_paused;
        if (user_paused) {
          exit_layout();
          save_layout();
          hide_layer(false);
        }
        ConsoleWriteLine(user_paused ? L"tray: wallpaper paused" : L"tray: wallpaper resumed");
        break;
      case TrayCommand::ToggleBoss:
        dispatch_direct(HostAction::Boss);
        break;
      case TrayCommand::ToggleFocus:
        dispatch_direct(HostAction::Focus);
        break;
      case TrayCommand::ToggleInteract:
        dispatch_direct(HostAction::TogglePassthrough);
        break;
      case TrayCommand::ToggleLayout:
        dispatch_direct(HostAction::Layout);
        break;
      case TrayCommand::Exit:
        dispatch_direct(HostAction::Stop);
        break;
      default:
        break;
    }
  };
  if (options.tray) (void)tray.Create(tray_dispatch);
  ConsoleWriteLine(Format(L"capture target: hwnd=0x{:X} pid={} canvas={}x{} tiles={}",
                          reinterpret_cast<uintptr_t>(target.hwnd), target.pid, canvas.cx,
                          canvas.cy, tiles.size()));

  // Responsive wait helper used during GPU device-lost / Explorer-restart backoff
  // so Stop/WM_QUIT/target exit are still handled immediately.
  const auto wait_backoff = [&](DWORD ms) -> bool {
    const ULONGLONG until = ::GetTickCount64() + ms;
    while (running && target.Exists()) {
      MSG msg{};
      while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
          running = false;
          return false;
        }
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
      }
      if (controls.TakeStop()) running = false;
      if (!running || !target.Exists()) return false;
      const ULONGLONG now = ::GetTickCount64();
      if (now >= until) return true;
      ::MsgWaitForMultipleObjectsEx(0, nullptr, static_cast<DWORD>(std::min<ULONGLONG>(until - now, 50)),
                                    QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    return false;
  };

  const auto recover_after_device_loss = [&]() -> bool {
    const ULONGLONG now = ::GetTickCount64();
    if (device_recovery_window_start == 0 || now - device_recovery_window_start > 60'000) {
      device_recovery_window_start = now;
      device_recovery_attempts = 0;
    }
    hide_layer(true);
    floating.ClearDeviceLost();
    surface.ResetDevice();
    static constexpr DWORD kBackoffMs[] = {250, 500, 1000, 2000, 3000, 4000};
    while (device_recovery_attempts < std::size(kBackoffMs)) {
      const DWORD delay = kBackoffMs[device_recovery_attempts++];
      wlp::LogWarn(L"GPU device lost: attempting automatic recovery {}/{} after {} ms",
                   device_recovery_attempts, std::size(kBackoffMs), delay);
      if (!wait_backoff(delay)) return false;
      Status recovered = host.RecoverDevice();
      bool rebound_layer = false;
      if (!recovered.ok()) {
        wlp::LogWarn(L"in-place RecoverDevice failed ({}); falling back to Rebind",
                     recovered.error().ToString());
        session.Stop();
        recovered = host.Rebind();
        rebound_layer = recovered.ok();
      }
      layer = host.host_hwnd();
      if (recovered.ok() && layer != nullptr && host.compose_target() != nullptr &&
          !host.compose_target()->device_lost()) {
        ::ShowWindow(layer, SW_HIDE);
        canvas = canvas_for_host();
        publish_hotkey_state();
        tiles = FitTilesToCanvas(tiles, canvas, ::GetDpiForWindow(layer));
        drawn.clear();
        current_region.clear();
        last_published_source = {};
        if (rebound_layer && session.Bind(layer)) {
          hotkeys.BindMouse(pointer);
          session.SetKeyboardPassthrough(keyboard_passthrough);
        }
        session.DisplayChanged();
        dirty = true;
        ConsoleWriteLine(L"GPU device recovered; wallpaper resumed");
        return true;
      }
      if (!recovered.ok()) wlp::LogError(recovered.error());
    }
    wlp::LogCritical(L"GPU device recovery exhausted ({} attempts in 60s)",
                     device_recovery_attempts);
    return false;
  };

  std::vector<MSG> physical_hotkeys;
  try {
    while (running && target.Exists()) {
      surface.Phase(FramePhase::Controls);
      direct_control = false;
      physical_hotkeys.clear();
      MSG message{};
      while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        if (message.message == WM_QUIT) {
          running = false;
          break;
        }
        if (message.message == WM_HOTKEY && hotkeys.Accepts(message, layer)) {
          const auto action = static_cast<HostAction>(message.wParam);
          if (message.hwnd) {
            dispatch_direct(action);
          } else if (action == HostAction::Boss) {
            dispatch(action);
          } else {
            physical_hotkeys.push_back(message);
          }
        } else if (message.message == WM_APP + 20 && message.hwnd == layer &&
                   message.wParam <= 100) {
          audio.SetVolume(static_cast<int>(message.wParam));
        } else {
          ::TranslateMessage(&message);
          ::DispatchMessageW(&message);
        }
      }
      const ULONGLONG now = ::GetTickCount64();
      if (!running || (options.duration_ms != 0 && now - started >= options.duration_ms)) break;
      const auto events = host.PollShellEvents();
      const bool rebind = HasFlag(events, ShellEventFlags::ExplorerRestarted) ||
                          HasFlag(events, ShellEventFlags::TopologyChanged) ||
                          (HasFlag(events, ShellEventFlags::SessionUnlocked) && !::IsWindow(layer));
      display_changing = rebind || HasFlag(events, ShellEventFlags::DisplayChanged);
      const auto power = host.session_power_state();
      if (power_paused != power.should_pause()) {
        power_paused = power.should_pause();
        if (power_paused) hide_layer(false);
        ConsoleWriteLine(power_paused ? L"power-save: wallpaper rendering paused"
                                      : L"power-save: wallpaper rendering resumed");
      }
      controls.Poll(dispatch_direct);
      if (!running) break;
      hotkey_peers.Poll(!session.wallpaper(), [&](HostAction action) {
        if (!direct_control) dispatch(action);
      });
      if (!direct_control) {
        for (const MSG& press : physical_hotkeys) {
          const auto action = static_cast<HostAction>(press.wParam);
          const auto recipient = hotkey_peers.Route(action, press.lParam, layer);
          if (recipient == wlp::app::HotkeyDestination::Local) dispatch(action);
          if (recipient == wlp::app::HotkeyDestination::DeliveryFailed) {
            wlp::LogWarn(L"the selected wallpaper host could not receive hotkey {}", press.wParam);
          }
        }
      }
      if (hotkeys.Refresh(now) && session.bound()) hotkeys.BindMouse(pointer);
      if (pointer.TakeBossHotkey()) dispatch(HostAction::Boss);

      const bool global_boss = boss.Poll();
      if (global_boss != boss_active) {
        boss_active = global_boss;
        if (boss_active) {
          session.CancelFocus();
          exit_layout();
          save_layout();
          hide_layer(false);
          boss_hid_target = ::IsWindowVisible(target.hwnd) != FALSE;
          if (boss_hid_target) wlp::app::HideWithoutActivation(target.hwnd);
          if (options.tray && !hotkeys.boss_spec().empty()) tray.Destroy();
          ConsoleWriteLine(L"boss mode: managed game and wallpaper hidden");
        } else {
          if (boss_hid_target) {
            session.ResumeHiddenTarget(user_paused || power_paused || session.PeerForeground());
            boss_hid_target = false;
          }
          if (options.tray && !hotkeys.boss_spec().empty()) (void)tray.Create(tray_dispatch);
          ConsoleWriteLine(L"boss mode off: managed game restored");
        }
      }
      if (!running) break;

      const bool login_active = session.PeerForeground();
      session.PollNative(now, power_paused || login_active);

      if (display_changing) {
        hide_layer(rebind);
        if (rebind) session.Stop();
        surface.ResetDevice();
        Status rebound = rebind ? host.Rebind() : host.ReconfigureDisplay();
        if (rebind && !rebound.ok()) {
          // Explorer may still be recreating Progman / SHELLDLL_DefView; retry with backoff.
          static constexpr DWORD kRebindBackoffMs[] = {300, 500, 800, 1200, 1500, 2000, 2000};
          for (size_t attempt = 0; attempt < std::size(kRebindBackoffMs) && !rebound.ok();
               ++attempt) {
            wlp::LogWarn(L"Explorer rebind attempt {} failed ({}); retrying in {} ms", attempt + 1,
                         rebound.error().ToString(), kRebindBackoffMs[attempt]);
            if (!wait_backoff(kRebindBackoffMs[attempt])) break;
            rebound = host.Rebind();
          }
        }
        layer = host.host_hwnd();
        if (layer) ::ShowWindow(layer, SW_HIDE);
        if (!running || !target.Exists()) break;
        if (!rebound.ok() || !layer) {
          if (!rebound.ok()) wlp::LogError(rebound.error());
          failed = true;
          break;
        }
        canvas = canvas_for_host();
        publish_hotkey_state();
        tiles = FitTilesToCanvas(tiles, canvas, ::GetDpiForWindow(layer));
        drawn.clear();
        current_region.clear();
        last_published_source = {};
        if (rebind && session.Bind(layer)) {
          hotkeys.BindMouse(pointer);
          session.SetKeyboardPassthrough(keyboard_passthrough);
        }
        session.DisplayChanged();
      }

      collect_layout();
      const bool wallpaper_allowed =
          session.wallpaper() && !boss_active && !user_paused && !power_paused && !login_active;
      const auto placement = session.PollCapture(now, wallpaper_allowed, [&] { hide_layer(true); });
      if (!placement) {
        wlp::LogWarn(L"could not apply the capture window placement");
        failed = true;
        break;
      }

      if (!wallpaper_allowed || !options.eco || layout || floating.requested() || display_changing) {
        eco_paused = idle.Covered(now, false);
        next_ecocheck = 0;
      } else if (now >= next_ecocheck) {
        const bool covered = EveryTileCovered(eco_detector, layer,
                                              drawn.empty() ? tiles : drawn, target.hwnd);
        const bool pause = idle.Covered(now, covered);
        next_ecocheck = now + (covered && !pause ? 150 : 300);
        if (pause != eco_paused) {
          eco_paused = pause;
          ConsoleWriteLine(pause ? L"eco: wallpaper fully covered; rendering paused"
                                 : L"eco: wallpaper visible; rendering resumed");
        }
      }
      const bool do_eco = wallpaper_allowed && !layout && eco_paused;
      if (do_eco && options.eco_qos) {
        (void)eco_qos.EnableSelf();
      } else {
        eco_qos.Disable();
      }
      const bool can_draw = wallpaper_allowed && !do_eco && placement == CapturePlacement::Ready;
      if (!can_draw && (layer_visible || surface.running())) hide_layer(false);
      if (idle.RetireCaches(now, can_draw)) {
        surface.ReleaseCaches();
        wlp::LogInfo(L"power-save: released idle capture caches");
      }
      surface.Phase(FramePhase::Audio);
      audio.Tick(now, boss_active || user_paused, !session.wallpaper(),
                 CurrentAudioPowerMode(power));
      if (!can_draw) {
        ::MsgWaitForMultipleObjectsEx(0, nullptr, 35, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        continue;
      }
      surface.Phase(FramePhase::Maintain);
      if (!surface.Start()) {
        if (!recover_after_device_loss()) {
          if (running && target.Exists()) failed = true;
          break;
        }
        continue;
      }
      if (surface.closed()) break;
      bool reshape = false;
      const DrawOutcome outcome =
          surface.Draw(now, canvas, tiles, layout, dirty, pointer, &next_drawn);
      if (outcome == DrawOutcome::DeviceLost) {
        if (!recover_after_device_loss()) {
          if (running && target.Exists()) failed = true;
          break;
        }
        continue;
      }
      if (outcome == DrawOutcome::Presented) {
        const bool drawn_changed = !SameRectangles(drawn, next_drawn);
        drawn.swap(next_drawn);
        if (drawn_changed || current_region.empty()) {
          current_region.clear();
          for (const auto& picture : drawn)
            current_region.push_back(wlp::interaction::detail::VisiblePart(picture, canvas));
          const Status region = host.SetTiles(current_region);
          if (!region.ok()) {
            wlp::LogError(region.error());
            failed = true;
            break;
          }
          if (drawn.size() == 1)
            wlp::app::panel_payload_detail::PublishFullPicture(layer, drawn.front(),
                                                               current_region.front());
          else
            ::RemovePropW(layer, wlp::app::panel_payload_detail::kFullPicture);
          reshape = true;
        }
        const SIZE source = surface.source();
        if ((source.cx != last_published_source.cx || source.cy != last_published_source.cy) &&
            !drawn.empty()) {
          wlp::LogInfo(L"capture stream: source={}x{} canvas={}x{} first_draw={}x{} tiles={}",
                       source.cx, source.cy, canvas.cx, canvas.cy,
                       drawn.front().right - drawn.front().left,
                       drawn.front().bottom - drawn.front().top, drawn.size());
        }
        if (dirty || drawn_changed || source.cx != last_published_source.cx ||
            source.cy != last_published_source.cy) {
          pointer.Publish(tiles, drawn, canvas, source);
          last_published_source = source;
        }
        if (!layer_visible) {
          session.FirstFrame();
          ::ShowWindow(layer, SW_SHOWNOACTIVATE);
          layer_visible = true;
        }
        surface.PublishOverlay(pointer, drawn, drawn_changed || dirty);
        surface.CheckCursor(pointer, session.DrawsCursor(), drawn_changed || layout);
        surface.Phase(FramePhase::Idle);
        dirty = false;
        if (options.max_frames && surface.presented() >= options.max_frames) break;
      } else if (layer_visible) {
        // Maintain stationary verified software cursor on static retained frames.
        surface.CheckCursor(pointer, session.DrawsCursor(), layout);
      }
      if (layer_visible) {
        if (floating.requested() && !floating.Present(layer, *host.compose_target(), reshape)) {
          if (floating.device_lost()) {
            if (!recover_after_device_loss()) {
              if (running && target.Exists()) failed = true;
              break;
            }
            continue;
          }
          wlp::LogWarn(L"cannot present topmost game, restored desktop composition");
        }
        session.SetInteraction(passthrough, layout, now);
      }
      if (layer_visible && now >= next_zorder) {
        next_zorder = now + host.suggested_zorder_timer_ms();
        const auto order = host.EnsureZOrder();
        if (!order.ok()) wlp::LogWarn(L"wallpaper z-order: {}", order.error().ToString());
      }
      surface.WaitForWork();
    }
  } catch (const std::exception& error) {
    ConsoleWriteLine(Format(L"capture failed: {}", wlp::win32::Utf8ToWide(error.what())),
                     ConsoleStream::Err);
    failed = true;
  }
  hide_layer(false);
  session.Stop();
  save_layout();
  ConsoleWriteLine(Format(L"capture stopped: presented={} delivered={} dropped={} elapsed_ms={}",
                          surface.presented(), surface.delivered(), surface.dropped(),
                          ::GetTickCount64() - started));
  return failed || (running && surface.presented() == 0) ? 1 : 0;
}

int RunManagedCapture(wlp::desktop::DesktopHost& host, const HostCliOptions& options,
                      const AppConfig& config, const CaptureTarget& capture) {
  const CaptureWindowIdentity target{capture.hwnd, capture.pid,
                                     wlp::app::ProcessCreationTime(capture.pid)};
  if (!target.Matches() || (options.capture_created && *options.capture_created != target.created)) {
    ConsoleWriteLine(L"cannot verify the capture window's process", ConsoleStream::Err);
    return 1;
  }

  HostSignalSecurity security;
  UniqueHandle lease = security.Mutex(target.LockName().c_str());
  if (!lease || !wlp::app::TryAcquire(lease)) {
    ConsoleWriteLine(L"cannot acquire ownership of the capture window", ConsoleStream::Err);
    return 1;
  }
  const auto unlock = wlp::win32::MakeScopeExit([&] { ::ReleaseMutex(lease.get()); });
  const auto journal = target.StatePath(L"original");
  WindowSnapshot original;
  if (wlp::app::LoadWindowSnapshot(journal, &original)) {
    if (!original.RestoreAndVerify(target.hwnd)) {
      ConsoleWriteLine(L"could not recover the original window placement", ConsoleStream::Err);
      return 1;
    }
  } else if (!original.Read(target.hwnd)) {
    ConsoleWriteLine(L"cannot read the original window placement", ConsoleStream::Err);
    return 1;
  }
  if (!wlp::app::SaveWindowSnapshot(journal, original)) {
    ConsoleWriteLine(L"cannot record a restorable game window placement", ConsoleStream::Err);
    return 1;
  }
  ParkGuardian guardian;
  if (!guardian.Start(target)) {
    wlp::LogWarn(L"crash guardian unavailable; this target's recovery journal remains enabled");
  }
  const auto restore = wlp::win32::MakeScopeExit([&] {
    RemoveHostFile(wlp::app::ManagedGameFile(::GetCurrentProcessId()));
    if (!target.Matches() || original.RestoreAndVerify(target.hwnd)) {
      RemoveHostFile(journal);
      guardian.Complete();
    }
  });

  const wlp::app::GamePresentation presentation{
      options.park_window,
      options.hide_taskbar,
      options.borderless,
      options.window_fullscreen,
      options.monitor_index.value_or(config.host.monitor_index),
      !options.monitor_id.empty() ? options.monitor_id : config.host.monitor_id,
      options.park_margin_px};
  GameWindow game(target, presentation, original);
  if (options.remember_position) {
    RECT remembered{};
    if (wlp::app::LoadSavedWindowPosition(options.layout_key, &remembered)) {
      game.UsePosition(remembered);
    } else {
      (void)wlp::app::SaveSavedWindowPosition(options.layout_key, game.user_rect());
    }
  }
  (void)game.RefreshCapturePlacement();
  RegisterManagedGame(target, options.layout_key);
  try {
    return RunCaptureHost(host, options, target, game, security);
  } catch (const std::exception& error) {
    ConsoleWriteLine(Format(L"capture setup failed: {}", wlp::win32::Utf8ToWide(error.what())),
                     ConsoleStream::Err);
    return 1;
  }
}

int RunHost(const HostCliOptions& options, const AppConfig& config) {
  if (!options.apply || !options.confirm_desktop_mutation) {
    ConsoleWriteLine(L"refusing to attach: desktop mutation requires BOTH "
                     L"--apply and --confirm-desktop-mutation",
                     ConsoleStream::Err);
    ConsoleWriteLine(L"hint: 'GalateaHost plan' is a read-only preview.", ConsoleStream::Err);
    return 2;
  }
  if (options.park_window && !options.capture_requested()) {
    ConsoleWriteLine(L"--park-window requires a capture target "
                     L"(--capture-hwnd/--capture-pid/--capture-class/--capture-title)",
                     ConsoleStream::Err);
    return 2;
  }

  const bool capture_mode = options.capture_requested();
  if (!options.launch_exe.empty() && !capture_mode) {
    ConsoleWriteLine(L"--launch-exe requires a capture target "
                     L"(--capture-hwnd/pid/class/title or [capture] target)",
                     ConsoleStream::Err);
    return 2;
  }
  if (const size_t pruned = wlp::app::PruneStaleManagedFiles(wlp::win32::GetLocalAppDataPath());
      pruned > 0) {
    wlp::LogInfo(L"managed registry: pruned {} stale runtime file(s)", pruned);
  }
  const HRESULT com_init =
      ::CoInitializeEx(nullptr, capture_mode ? COINIT_MULTITHREADED : COINIT_APARTMENTTHREADED);
  wlp::desktop::DesktopHost host;
  wlp::desktop::DesktopHostConfig host_config;
  host_config.host = config.host;
  host_config.use_window_region = capture_mode;

  const Status attach_status = host.Attach(host_config, true);
  if (!attach_status.ok()) {
    ConsoleWriteLine(Format(L"attach failed: {}", attach_status.error().ToString()),
                     ConsoleStream::Err);
    if (SUCCEEDED(com_init)) ::CoUninitialize();
    return 1;
  }
  ConsoleWriteLine(L"desktop host attached; entering message loop (Ctrl+C / WM_QUIT to stop)");

  if (capture_mode) {
    DWORD launched_pid = 0;
    if (!options.launch_exe.empty()) {
      const Status launch_status =
          wlp::app::LaunchApplication(options.launch_exe, options.launch_args, &launched_pid);
      if (!launch_status.ok()) {
        ConsoleWriteLine(Format(L"launch failed: {}", launch_status.error().ToString()),
                         ConsoleStream::Err);
        host.Shutdown();
        (void)host.RestoreWallpaperOnExit();
        if (SUCCEEDED(com_init)) ::CoUninitialize();
        return 1;
      }
      ConsoleWriteLine(Format(L"launched '{}' (pid {})", options.launch_exe,
                              static_cast<unsigned long>(launched_pid)));
    }
    CaptureTarget target;
    const Status resolve_status =
        options.launch_exe.empty()
            ? ResolveCaptureTarget(options, &target)
            : ResolveCaptureTargetWithTimeout(options, options.launch_timeout_ms, &target);
    if (!resolve_status.ok()) {
      ConsoleWriteLine(Format(L"capture target resolution failed: {}",
                              resolve_status.error().ToString()),
                       ConsoleStream::Err);
      host.Shutdown();
      (void)host.RestoreWallpaperOnExit();
      if (SUCCEEDED(com_init)) ::CoUninitialize();
      return 1;
    }

    const int result = RunManagedCapture(host, options, config, target);
    host.Shutdown();
    const auto restore = host.RestoreWallpaperOnExit();
    if (!restore.ok()) wlp::LogError(restore.error());
    if (SUCCEEDED(com_init)) ::CoUninitialize();
    return result;
  }

  constexpr UINT_PTR kZOrderTimerId = 1;
  ::SetTimer(nullptr, kZOrderTimerId, host.suggested_zorder_timer_ms(), nullptr);

  uint32_t frames_remaining = options.max_frames;
  bool running = true;
  while (running) {
    MSG message{};
    while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != FALSE) {
      if (message.message == WM_QUIT) {
        running = false;
        break;
      }
      if (message.message == WM_TIMER && message.hwnd == nullptr &&
          message.wParam == kZOrderTimerId) {
        bool corrected = false;
        bool backed_off = false;
        const Status zorder_status = host.EnsureZOrder(&corrected, &backed_off);
        if (!zorder_status.ok()) {
          wlp::LogWarn(L"z-order tick failed: {}", zorder_status.error().ToString());
        } else if (corrected) {
          wlp::LogDebug(L"z-order tick corrected the layer order");
        } else if (backed_off) {
          wlp::LogDebug(L"z-order tick skipped (backoff active)");
        }
        continue;
      }
      ::TranslateMessage(&message);
      ::DispatchMessageW(&message);
    }
    if (!running) break;

    const wlp::desktop::ShellEventFlags events = host.PollShellEvents();
    using wlp::desktop::ShellEventFlags;
    if (wlp::desktop::HasFlag(events, ShellEventFlags::ExplorerRestarted) ||
        wlp::desktop::HasFlag(events, ShellEventFlags::TopologyChanged)) {
      const Status rebind_status = host.Rebind();
      if (!rebind_status.ok()) {
        wlp::LogError(rebind_status.error());
        if (host.state() == wlp::desktop::DesktopHostState::Broken) {
          ConsoleWriteLine(Format(L"host broken, stopping: {}", rebind_status.error().ToString()),
                           ConsoleStream::Err);
          break;
        }
      }
    } else if (wlp::desktop::HasFlag(events, ShellEventFlags::DisplayChanged)) {
      const Status reconfigure_status = host.ReconfigureDisplay();
      if (!reconfigure_status.ok()) {
        wlp::LogWarn(L"display reconfigure failed: {}", reconfigure_status.error().ToString());
      }
    }
    if (wlp::desktop::HasFlag(events, ShellEventFlags::SessionUnlocked)) {
      const HWND hwnd = host.host_hwnd();
      if (hwnd == nullptr || ::IsWindow(hwnd) == FALSE) {
        const Status rebind_status = host.Rebind();
        if (!rebind_status.ok()) wlp::LogError(rebind_status.error());
      }
    }

    if (frames_remaining > 0) {
      const Status clear_status = host.ClearCanvas(0.0F, 0.0F, 0.0F, 0.0F);
      const Status present_status = clear_status.ok() ? host.PresentCanvas() : clear_status;
      if (!present_status.ok()) {
        if (host.compose_target() && host.compose_target()->device_lost()) {
          const Status rec = host.RecoverDevice();
          if (rec.ok()) continue;
        }
        wlp::LogError(present_status.error());
        break;
      }
      if (--frames_remaining == 0) break;
      ::Sleep(16);
    } else {
      ::WaitMessage();
    }
  }

  ::KillTimer(nullptr, kZOrderTimerId);
  host.Shutdown();
  const Status restore_status = host.RestoreWallpaperOnExit();
  if (!restore_status.ok()) wlp::LogError(restore_status.error());
  if (SUCCEEDED(com_init)) ::CoUninitialize();
  return 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (auto result = wlp::interaction::detail::DispatchIconReader(argc, argv)) return *result;
  if (argc > 1 && wcscmp(argv[1], L"__park-guardian") == 0) {
    (void)wlp::win32::EnablePerMonitorV2DpiAwareness();
    if (HWND console = ::GetConsoleWindow()) ::ShowWindow(console, SW_HIDE);
    ::FreeConsole();
    return RunParkGuardian(argc, argv);
  }
  std::vector<std::wstring> broker_args;
  std::vector<wchar_t*> broker_argv;
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--admin-broker") == 0) {
      if (HWND console = ::GetConsoleWindow()) ::ShowWindow(console, SW_HIDE);
      ::FreeConsole();
      const std::wstring req_path = wlp::win32::GetLocalAppDataPath() + L"\\admin-request.ini";
      wlp::app::AdminRequest req;
      if (!wlp::app::LoadAdminRequest(req_path, &req)) {
        ConsoleWriteLine(L"admin broker: request file is missing, invalid, or oversized: " +
                             req_path,
                         ConsoleStream::Err);
        return 2;
      }
      if (req.action == L"launch") {
        if (req.launch_exe.empty()) {
          ConsoleWriteLine(L"admin broker: launch request has no launch_exe", ConsoleStream::Err);
          return 2;
        }
        const Status launch_status =
            wlp::app::LaunchApplication(req.launch_exe, req.launch_args, nullptr);
        if (!launch_status.ok()) {
          ConsoleWriteLine(Format(L"admin broker launch failed: {}",
                                  launch_status.error().ToString()),
                           ConsoleStream::Err);
          return 1;
        }
        ConsoleWriteLine(L"admin broker: launched elevated program (action=launch)");
        return 0;
      }
      if (!wlp::app::AdminRequestToHostArguments(req, &broker_args)) {
        ConsoleWriteLine(L"admin broker: request has no hwnd", ConsoleStream::Err);
        return 2;
      }
      broker_argv.reserve(broker_args.size() + 1);
      for (std::wstring& arg : broker_args) broker_argv.push_back(arg.data());
      broker_argv.push_back(nullptr);
      argc = static_cast<int>(broker_args.size());
      argv = broker_argv.data();
      break;
    }
  }

  const bool dpi_aware = wlp::win32::EnablePerMonitorV2DpiAwareness();
  if (!dpi_aware) {
    ConsoleWriteLine(L"warning: PerMonitorV2 DPI awareness could not be enabled; "
                     L"window/visual layout may be DPI-virtualized",
                     ConsoleStream::Err);
  }

  HostCliOptions options;
#if defined(WLP_COMPONENT_HOST)
  constexpr bool kAllowInputProfile = true;
#else
  constexpr bool kAllowInputProfile = false;
#endif
  if (!wlp::app::ParseHostArgs(argc, argv, &options, kAllowInputProfile)) {
    ConsoleWriteLine(options.error, ConsoleStream::Err);
    wlp::app::PrintHostUsage();
    return 2;
  }
  if (options.validate_hotkey.has_value()) {
    InputHotkey parsed_hotkey{};
    const bool valid = ParseInputHotkey(*options.validate_hotkey, &parsed_hotkey) &&
                       (parsed_hotkey.kind != InputHotkeyKind::Keyboard ||
                        !IsReservedKeyboardHotkey(HotkeyModifiers(parsed_hotkey),
                                                  parsed_hotkey.virtual_key));
    ConsoleWriteLine(Format(L"validate-hotkey: {} ({})", valid ? L"ok" : L"invalid",
                            *options.validate_hotkey),
                     valid ? ConsoleStream::Out : ConsoleStream::Err);
    return valid ? 0 : 2;
  }
  if (options.help_requested) {
    wlp::app::PrintHostUsage();
    return 0;
  }
  if (options.version_requested) {
    wlp::app::PrintHostVersion(WLP_VERSION_STRING, WLP_BUILD_CONFIG);
    return 0;
  }
  if (options.command == HostCommand::Selftest) {
    return wlp::RunSelfTests() == 0 ? 0 : 1;
  }
  if (options.command == HostCommand::None) {
    wlp::app::PrintHostUsage();
    return 0;
  }

  LoadedConfig loaded;
  if (!LoadAppConfig(options, &loaded)) {
    for (const std::wstring& warning : loaded.warnings) {
      ConsoleWriteLine(warning, ConsoleStream::Err);
    }
    return 2;
  }
  const bool cli_tiles = !options.capture_tiles.empty();
  wlp::app::ApplyCaptureConfigDefaults(loaded.config, &options);
  if (!cli_tiles && options.command == HostCommand::Host && options.capture_requested()) {
    std::vector<RECT> saved;
    (void)wlp::app::LoadSavedLayout(&saved, options.layout_key, options.legacy_saved_tiles);
    if (saved.empty() || options.layout_key.empty()) options.legacy_saved_tiles = false;
    if (!saved.empty()) options.capture_tiles = std::move(saved);
  }
  InitializeLogger(loaded);
  LogStartup(options, loaded);
  if (options.legacy_options) {
    wlp::LogWarn(L"deprecated command-line options were ignored");
  }

  int exit_code = 0;
  switch (options.command) {
    case HostCommand::Probe:
      exit_code = RunProbe(loaded.config);
      break;
    case HostCommand::Plan:
      exit_code = RunPlan(loaded.config);
      break;
    case HostCommand::Host:
      exit_code = RunHost(options, loaded.config);
      break;
    default:
      wlp::app::PrintHostUsage();
      break;
  }
  wlp::LogInfo(L"GalateaHost exiting with code {}", exit_code);
  wlp::Logger::Instance().Shutdown();
  return exit_code;
}
