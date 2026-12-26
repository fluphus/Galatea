// Typed, size-bounded serialization protocol for admin-request.ini between
// Galatea (writer) and GalateaHostAdmin --admin-broker (elevated reader).
//
// Security invariants:
//   * bounded file read (64 KiB max) via common/ini_document
//   * strict key allowlist; unknown keys ignored
//   * explicit action validation ("host" | "launch")
#pragma once

#include <string>
#include <vector>

#include "common/ini_document.h"

namespace wlp::app {

inline constexpr size_t kMaxAdminRequestBytes = 64u * 1024u;

struct AdminRequest {
  std::wstring action;  // "host" or "launch"
  // action == "host"
  std::wstring hwnd;
  std::wstring pid;
  std::wstring created;
  std::wstring layout_key;
  std::wstring volume;
  std::wstring park_margin = L"1";
  std::wstring monitor = L"-1";
  std::wstring monitor_id;
  bool borderless = false;
  bool window_fullscreen = false;
  bool start_muted = false;
  bool remember_position = false;
  bool interact_on_start = false;
  bool no_global_passthrough = false;
  bool keyboard_passthrough = false;
  bool hide_taskbar = false;
  bool audio_duck = false;
  bool eco = false;
  std::wstring boss_hotkey;
  std::wstring focus_hotkey;
  std::wstring interact_hotkey;
  std::wstring layout_hotkey;
  // action == "launch"
  std::wstring launch_exe;
  std::wstring launch_args;
};

inline bool SaveAdminRequest(const std::wstring& path, const AdminRequest& req) {
  IniSection section;
  section.name = L"request";
  auto add = [&](const wchar_t* key, const std::wstring& value) {
    section.values.push_back({key, value});
  };
  auto add_flag = [&](const wchar_t* key, bool value) {
    section.values.push_back({key, value ? L"1" : L"0"});
  };
  add(L"action", req.action);
  if (req.action == L"launch") {
    add(L"launch_exe", req.launch_exe);
    add(L"launch_args", req.launch_args);
  } else {
    add(L"hwnd", req.hwnd);
    add(L"pid", req.pid);
    add(L"created", req.created);
    add(L"layout_key", req.layout_key);
    add(L"volume", req.volume);
    add(L"park_margin", req.park_margin.empty() ? L"1" : req.park_margin);
    add(L"monitor", req.monitor.empty() ? L"-1" : req.monitor);
    if (!req.monitor_id.empty()) add(L"monitor_id", req.monitor_id);
    add_flag(L"borderless", req.borderless);
    add_flag(L"window_fullscreen", req.window_fullscreen);
    add_flag(L"start_muted", req.start_muted);
    add_flag(L"remember_position", req.remember_position);
    add_flag(L"interact_on_start", req.interact_on_start);
    add_flag(L"no_global_passthrough", req.no_global_passthrough);
    add_flag(L"keyboard_passthrough", req.keyboard_passthrough);
    add_flag(L"hide_taskbar", req.hide_taskbar);
    add_flag(L"audio_duck", req.audio_duck);
    add_flag(L"eco", req.eco);
    if (!req.boss_hotkey.empty()) add(L"boss_hotkey", req.boss_hotkey);
    if (!req.focus_hotkey.empty()) add(L"focus_hotkey", req.focus_hotkey);
    if (!req.interact_hotkey.empty()) add(L"interact_hotkey", req.interact_hotkey);
    if (!req.layout_hotkey.empty()) add(L"layout_hotkey", req.layout_hotkey);
  }
  return SaveIniDocument(path, {std::move(section)});
}

inline bool LoadAdminRequest(const std::wstring& path, AdminRequest* out) {
  if (out == nullptr) return false;
  std::vector<IniSection> sections;
  if (!LoadIniDocument(path, &sections, kMaxAdminRequestBytes)) return false;
  const IniSection* section = FindIniSection(sections, L"request");
  if (section == nullptr || section->values.empty()) return false;
  const auto get = [&](std::wstring_view key) { return IniGetValue(sections, L"request", key); };
  const auto flag = [&](std::wstring_view key) {
    const std::wstring v = LowerAscii(get(key));
    return v == L"1" || v == L"true";
  };
  AdminRequest req;
  req.action = LowerAscii(get(L"action"));
  req.hwnd = get(L"hwnd");
  req.pid = get(L"pid");
  req.created = get(L"created");
  req.layout_key = get(L"layout_key");
  req.volume = get(L"volume");
  const std::wstring margin = get(L"park_margin");
  req.park_margin = margin.empty() ? L"1" : margin;
  const std::wstring monitor = get(L"monitor");
  req.monitor = monitor.empty() ? L"-1" : monitor;
  req.monitor_id = get(L"monitor_id");
  req.borderless = flag(L"borderless");
  req.window_fullscreen = flag(L"window_fullscreen");
  req.start_muted = flag(L"start_muted");
  req.remember_position = flag(L"remember_position");
  req.interact_on_start = flag(L"interact_on_start");
  req.no_global_passthrough = flag(L"no_global_passthrough");
  req.keyboard_passthrough = flag(L"keyboard_passthrough");
  req.hide_taskbar = flag(L"hide_taskbar");
  req.audio_duck = flag(L"audio_duck");
  req.eco = flag(L"eco");
  req.boss_hotkey = get(L"boss_hotkey");
  req.focus_hotkey = get(L"focus_hotkey");
  req.interact_hotkey = get(L"interact_hotkey");
  req.layout_hotkey = get(L"layout_hotkey");
  req.launch_exe = get(L"launch_exe");
  req.launch_args = get(L"launch_args");
  *out = std::move(req);
  return true;
}

inline bool AdminRequestToHostArguments(const AdminRequest& req, std::vector<std::wstring>* args) {
  if (args == nullptr || req.hwnd.empty()) return false;
  args->clear();
  args->push_back(L"GalateaHostAdmin.exe");
  args->push_back(L"host");
  args->push_back(L"--apply");
  args->push_back(L"--confirm-desktop-mutation");
  args->push_back(L"--capture-hwnd");
  args->push_back(req.hwnd);
  if (!req.pid.empty()) {
    args->push_back(L"--capture-pid");
    args->push_back(req.pid);
  }
  if (!req.created.empty()) {
    args->push_back(L"--capture-created");
    args->push_back(req.created);
  }
  args->push_back(L"--park-window");
  args->push_back(L"--park-margin");
  args->push_back(req.park_margin.empty() ? L"1" : req.park_margin);
  if (!req.layout_key.empty()) {
    args->push_back(L"--layout-key");
    args->push_back(req.layout_key);
  }
  if (!req.monitor.empty() && req.monitor != L"-1") {
    args->push_back(L"--monitor");
    args->push_back(req.monitor);
  }
  if (!req.monitor_id.empty()) {
    args->push_back(L"--monitor-id");
    args->push_back(req.monitor_id);
  }
  if (!req.volume.empty()) {
    args->push_back(L"--game-volume");
    args->push_back(req.volume);
  }
  if (req.hide_taskbar) args->push_back(L"--hide-taskbar");
  if (req.audio_duck) args->push_back(L"--audio-duck");
  if (req.eco) args->push_back(L"--eco");
  if (req.borderless) args->push_back(L"--borderless");
  if (req.window_fullscreen) args->push_back(L"--window-fullscreen");
  if (req.remember_position) args->push_back(L"--remember-position");
  if (req.start_muted) args->push_back(L"--start-muted");
  if (req.no_global_passthrough) args->push_back(L"--no-global-passthrough");
  if (req.keyboard_passthrough) args->push_back(L"--keyboard-passthrough");
  if (!req.layout_hotkey.empty()) {
    args->push_back(L"--layout-hotkey");
    args->push_back(req.layout_hotkey);
  }
  if (!req.boss_hotkey.empty()) {
    args->push_back(L"--boss-hotkey");
    args->push_back(req.boss_hotkey);
  }
  if (!req.focus_hotkey.empty()) {
    args->push_back(L"--focus-hotkey");
    args->push_back(req.focus_hotkey);
  }
  if (!req.interact_hotkey.empty()) {
    args->push_back(L"--interact-hotkey");
    args->push_back(req.interact_hotkey);
  }
  args->push_back(L"--log-level");
  args->push_back(L"info");
  return true;
}

}  // namespace wlp::app
