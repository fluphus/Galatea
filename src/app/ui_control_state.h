#pragma once

#include <windows.h>

#include "app/game_catalog.h"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>

namespace wlp::app {

enum class StartupMode { Manual, WindowsLogin, LegacyWindowsLogin };

inline StartupMode GetStartupMode(bool hidden_argument, bool startup_argument,
                                  bool matches_new_run, bool matches_legacy_run) {
  if (!hidden_argument) return StartupMode::Manual;
  if (startup_argument && matches_new_run) return StartupMode::WindowsLogin;
  if (!startup_argument && matches_legacy_run) return StartupMode::LegacyWindowsLogin;
  return StartupMode::Manual;
}

inline bool AllowsStartupLaunch(StartupMode mode, bool auto_takeover) {
  return mode == StartupMode::WindowsLogin ||
         (mode == StartupMode::LegacyWindowsLogin && auto_takeover);
}

class StartupLaunches {
 public:
  void Consume(std::wstring_view profile) { consumed_.emplace(profile); }

  bool TakeOpportunity(std::wstring_view profile, bool enabled, bool has_launcher,
                       bool running) {
    return consumed_.emplace(profile).second && enabled && has_launcher && !running;
  }

 private:
  std::set<std::wstring, std::less<>> consumed_;
};

struct ProcessIdentity {
  DWORD pid = 0;
  std::uint64_t created = 0;
  auto operator<=>(const ProcessIdentity&) const = default;
};

struct WindowIdentity {
  std::uintptr_t hwnd = 0;
  DWORD thread_id = 0;
  ProcessIdentity process;
  auto operator<=>(const WindowIdentity&) const = default;
};

class AutomaticTakeovers {
 public:
  bool TakeOpportunity(const WindowIdentity& window) {
    return !WasStopped(window) && attempted_.insert(window).second;
  }

  void Observe(const WindowIdentity& window) { attempted_.insert(window); }

  bool WasStopped(const WindowIdentity& window) const { return stopped_.contains(window.process); }

  void AllowManualTakeover(const WindowIdentity& window) {
    stopped_.erase(window.process);
    recoveries_.erase(window);
  }

  // Allows bounded automatic re-takeover after an unexpected host crash
  // (at most 2 retries with a 10 s cooldown) without overriding manual Stop().
  bool ScheduleCrashRecovery(const WindowIdentity& window, std::uint64_t now) {
    if (WasStopped(window)) return false;
    auto& state = recoveries_[window];
    if (state.attempts >= 2) return false;
    ++state.attempts;
    state.earliest_retry = now + 10000;
    return true;
  }

  bool TakeCrashRecovery(const WindowIdentity& window, std::uint64_t now) {
    if (WasStopped(window)) {
      recoveries_.erase(window);
      return false;
    }
    const auto it = recoveries_.find(window);
    if (it == recoveries_.end() || it->second.earliest_retry == 0 || now < it->second.earliest_retry) {
      return false;
    }
    it->second.earliest_retry = 0;
    attempted_.insert(window);
    return true;
  }

  // A newly created control event does not establish a stable session.
  // Keep the retry budget until the user explicitly takes over again.
  void CancelPendingRecovery(const WindowIdentity& window) {
    const auto it = recoveries_.find(window);
    if (it != recoveries_.end()) it->second.earliest_retry = 0;
  }

  void Stop(const WindowIdentity& window) {
    if (window.process.pid != 0 && window.process.created != 0) {
      stopped_.insert(window.process);
    }
    recoveries_.erase(window);
  }

 private:
  struct RecoveryState {
    unsigned attempts = 0;
    std::uint64_t earliest_retry = 0;
  };
  std::set<WindowIdentity> attempted_;
  std::set<ProcessIdentity> stopped_;
  std::map<WindowIdentity, RecoveryState> recoveries_;
};

class GameDiscoverySchedule {
 public:
  bool IsDue(std::uint64_t now, bool visible, bool auto_takeover, bool boss_active) const {
    if (boss_active || (!visible && !auto_takeover)) return false;
    const std::uint64_t interval = visible ? 3000 : 6000;
    return !last_scan_ || now - *last_scan_ >= interval;
  }

  void Scanned(std::uint64_t now) { last_scan_ = now; }

 private:
  std::optional<std::uint64_t> last_scan_;
};

struct GameActions {
  bool takeover = false;
  bool stop = false;
  bool cancel = false;
  bool control_host = false;
  bool reset_layout = false;
  bool operator==(const GameActions&) const = default;
};

inline GameActions ActionsForGame(bool has_window, bool configured, bool pending,
                                  bool host_exists, bool host_ready) {
  if (!has_window) return {.reset_layout = configured};
  return {.takeover = !pending && !host_exists,
          .stop = pending || host_exists,
          .cancel = pending || (host_exists && !host_ready),
          .control_host = host_exists && host_ready,
          .reset_layout = configured};
}

class LayoutSaveStatus {
 public:
  bool Observe(const WindowIdentity& game, DWORD host_pid, std::uint64_t written) {
    if (!game_ || *game_ != game || host_pid_ != host_pid) {
      game_ = game;
      host_pid_ = host_pid;
      latest_ = written;
      return false;
    }
    if (written <= latest_) return false;
    latest_ = written;
    return true;
  }

  void Clear() { game_.reset(); }

 private:
  std::optional<WindowIdentity> game_;
  DWORD host_pid_ = 0;
  std::uint64_t latest_ = 0;
};

inline bool IsReservedKeyboardHotkey(UINT modifiers, UINT key) {
  const bool alt = (modifiers & MOD_ALT) != 0;
  const bool ctrl = (modifiers & MOD_CONTROL) != 0;
  const bool shift = (modifiers & MOD_SHIFT) != 0;
  if ((modifiers & MOD_WIN) != 0 || key == VK_SNAPSHOT || key == VK_LWIN || key == VK_RWIN) {
    return true;
  }
  if (alt && (key == VK_TAB || key == VK_ESCAPE || key == VK_F4 || key == VK_F6 ||
              key == VK_SPACE || key == VK_RETURN)) {
    return true;
  }
  return (ctrl && key == VK_ESCAPE) || (ctrl && alt && key == VK_DELETE) ||
         (shift && !alt && !ctrl && key == VK_F10) ||
         (!alt && !ctrl && !shift && (key == VK_F12 || key == VK_CAPITAL || key == VK_NUMLOCK));
}

}  // namespace wlp::app
