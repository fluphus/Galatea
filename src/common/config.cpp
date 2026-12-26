#include "common/config.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

#include "common/win32_raii.h"
#include "common/win32_util.h"

namespace wlp {

namespace {

std::wstring ToLowerCopy(std::wstring_view text) {
  std::wstring lower(text);
  for (wchar_t& ch : lower) {
    if (ch >= L'A' && ch <= L'Z') {
      ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
  }
  return lower;
}

std::wstring_view Trim(std::wstring_view text) {
  while (!text.empty()) {
    const wchar_t ch = text.front();
    if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
      text.remove_prefix(1);
    } else {
      break;
    }
  }
  while (!text.empty()) {
    const wchar_t ch = text.back();
    if (ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n') {
      text.remove_suffix(1);
    } else {
      break;
    }
  }
  return text;
}

std::wstring Unquote(std::wstring_view text) {
  if (text.size() >= 2) {
    const wchar_t first = text.front();
    const wchar_t last = text.back();
    if ((first == L'"' && last == L'"') || (first == L'\'' && last == L'\'')) {
      return std::wstring(text.substr(1, text.size() - 2));
    }
  }
  return std::wstring(text);
}

bool ParseBool(std::wstring_view text, bool* out) {
  const std::wstring lower = ToLowerCopy(Trim(text));
  if (lower == L"true" || lower == L"1" || lower == L"yes" || lower == L"on") {
    *out = true;
    return true;
  }
  if (lower == L"false" || lower == L"0" || lower == L"no" || lower == L"off") {
    *out = false;
    return true;
  }
  return false;
}

bool ParseU32(std::wstring_view text, uint32_t* out) {
  const std::wstring_view trimmed = Trim(text);
  if (trimmed.empty() || trimmed.size() > 10) {
    return false;
  }
  uint64_t value = 0;
  for (const wchar_t ch : trimmed) {
    if (ch < L'0' || ch > L'9') {
      return false;
    }
    value = value * 10 + static_cast<uint64_t>(ch - L'0');
    if (value > 0xFFFFFFFFull) {
      return false;
    }
  }
  *out = static_cast<uint32_t>(value);
  return true;
}

bool ParseI32(std::wstring_view text, int32_t* out) {
  std::wstring_view trimmed = Trim(text);
  bool negative = false;
  if (!trimmed.empty() && trimmed.front() == L'-') {
    negative = true;
    trimmed.remove_prefix(1);
  }
  uint32_t magnitude = 0;
  if (!ParseU32(trimmed, &magnitude) || magnitude > 0x7FFFFFFFu) {
    return false;
  }
  *out = negative ? -static_cast<int32_t>(magnitude) : static_cast<int32_t>(magnitude);
  return true;
}

void AddWarning(std::vector<std::wstring>* warnings, std::wstring message) {
  warnings->push_back(std::move(message));
}

void ApplyKey(AppConfig* config, const std::wstring& full_key, const std::wstring& value,
              std::vector<std::wstring>* warnings) {
  if (full_key == L"log.level") {
    const std::optional<LogLevel> level = ParseLogLevel(value);
    if (level.has_value()) {
      config->log.level = *level;
    } else {
      AddWarning(warnings, Format(L"invalid log.level '{}' (kept default)", value));
    }
  } else if (full_key == L"log.to_debugger") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->log.to_debugger = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid log.to_debugger '{}' (kept default)", value));
    }
  } else if (full_key == L"log.to_file") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->log.to_file = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid log.to_file '{}' (kept default)", value));
    }
  } else if (full_key == L"log.file_path") {
    if (value.empty()) {
      AddWarning(warnings, L"log.file_path is empty (kept default)");
    } else {
      config->log.file_path = value;
    }
  } else if (full_key == L"host.force_transparent") {
    const std::optional<ForceTransparentPolicy> policy = ParseForceTransparentPolicy(value);
    if (policy.has_value()) {
      config->host.force_transparent = *policy;
    } else {
      AddWarning(warnings, Format(L"invalid host.force_transparent '{}' (kept default)", value));
    }
  } else if (full_key == L"host.send_052c_timeout_ms") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed < 100 || parsed > 60000) {
      AddWarning(warnings, Format(L"invalid host.send_052c_timeout_ms '{}' (kept default)", value));
    } else {
      config->host.send_052c_timeout_ms = parsed;
    }
  } else if (full_key == L"host.verify_workerw_after_052c") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->host.verify_workerw_after_052c = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid host.verify_workerw_after_052c '{}' (kept default)", value));
    }
  } else if (full_key == L"host.swapchain_buffer_count") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || (parsed != 2 && parsed != 3)) {
      AddWarning(warnings, Format(L"invalid host.swapchain_buffer_count '{}' (must be 2 or 3, kept default)", value));
    } else {
      config->host.swapchain_buffer_count = parsed;
    }
  } else if (full_key == L"host.try_frame_latency_waitable") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->host.try_frame_latency_waitable = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid host.try_frame_latency_waitable '{}' (kept default)", value));
    }
  } else if (full_key == L"host.allow_flip_sequential_fallback") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->host.allow_flip_sequential_fallback = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid host.allow_flip_sequential_fallback '{}' (kept default)", value));
    }
  } else if (full_key == L"host.zorder_check_interval_ms") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed < 100 || parsed > 60000) {
      AddWarning(warnings, Format(L"invalid host.zorder_check_interval_ms '{}' (kept default)", value));
    } else {
      config->host.zorder_check_interval_ms = parsed;
    }
  } else if (full_key == L"host.zorder_correction_backoff_max_ms") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed < 1000 || parsed > 60000) {
      AddWarning(warnings,
                 Format(L"invalid host.zorder_correction_backoff_max_ms '{}' (kept default)", value));
    } else {
      config->host.zorder_correction_backoff_max_ms = parsed;
    }
  } else if (full_key == L"host.monitor_index") {
    int32_t parsed = 0;
    if (!ParseI32(value, &parsed) || parsed < -1 || parsed > 15) {
      AddWarning(warnings, Format(L"invalid host.monitor_index '{}' (kept default)", value));
    } else {
      config->host.monitor_index = parsed;
    }
  } else if (full_key == L"host.monitor_id") {
    config->host.monitor_id = value;
  } else if (full_key == L"host.restore_wallpaper") {
    const std::optional<RestoreWallpaperPolicy> policy = ParseRestoreWallpaperPolicy(value);
    if (policy.has_value()) {
      config->host.restore_wallpaper = *policy;
    } else {
      AddWarning(warnings, Format(L"invalid host.restore_wallpaper '{}' (kept default)", value));
    }
  } else if (full_key == L"host.use_dcomp") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->host.use_dcomp = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid host.use_dcomp '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.pid") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed)) {
      AddWarning(warnings, Format(L"invalid capture.pid '{}' (kept default)", value));
    } else {
      config->capture.pid = parsed;
    }
  } else if (full_key == L"capture.class") {
    config->capture.window_class = value;
  } else if (full_key == L"capture.title") {
    config->capture.window_title = value;
  } else if (full_key == L"capture.park_window") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.park_window = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.park_window '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.park_margin_px") {
    int32_t parsed = 0;
    if (!ParseI32(value, &parsed) || parsed < 0 || parsed > 2000) {
      AddWarning(warnings, Format(L"invalid capture.park_margin_px '{}' (kept default)", value));
    } else {
      config->capture.park_margin_px = parsed;
    }
  } else if (full_key == L"capture.tile" || full_key == L"capture.tiles") {
    bool any = false;
    std::wstring_view remaining = value;
    while (!remaining.empty()) {
      const size_t semicolon = remaining.find(L';');
      const std::wstring token(remaining.substr(0, semicolon));
      int x = 0;
      int y = 0;
      int width = 0;
      int height = 0;
      if (swscanf_s(token.c_str(), L"%d,%d,%d,%d", &x, &y, &width, &height) != 4 ||
          !CaptureTileConfig{x, y, width, height}.valid()) {
        AddWarning(warnings, Format(L"invalid capture tile '{}' (expected x,y,w,h)", token));
      } else {
        config->capture.tiles.push_back(CaptureTileConfig{x, y, width, height});
        any = true;
      }
      if (semicolon == std::wstring_view::npos) break;
      remaining.remove_prefix(semicolon + 1);
    }
    if (!any) {
      AddWarning(warnings, Format(L"invalid capture tile '{}' (expected x,y,w,h)", value));
    }
  } else if (full_key == L"capture.focus_hotkey") {
    config->capture.focus_hotkey = value;
  } else if (full_key == L"capture.boss_hotkey") {
    config->capture.boss_hotkey = value;
  } else if (full_key == L"capture.boss_image") {
    config->capture.boss_image = value;
  } else if (full_key == L"capture.interact_hotkey") {
    config->capture.interact_hotkey = value;
  } else if (full_key == L"capture.layout_hotkey") {
    config->capture.layout_hotkey = value;
  } else if (full_key == L"capture.interactive_align") {
    if (value == L"restore" || value == L"tile") {
      config->capture.interactive_align = value;
    } else {
      AddWarning(warnings, Format(L"invalid capture.interactive_align '{}' (restore|tile)",
                                  value));
    }
  } else if (full_key == L"capture.max_fps") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed > 240) {
      AddWarning(warnings, Format(L"invalid capture.max_fps '{}' (0..240)", value));
    } else {
      config->capture.max_fps = parsed;
    }
  } else if (full_key == L"capture.tray") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.tray = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.tray '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.audio_duck") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.audio_duck = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.audio_duck '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.audio_duck_volume") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed > 100) {
      AddWarning(warnings, Format(L"invalid capture.audio_duck_volume '{}' (0..100)", value));
    } else {
      config->capture.audio_duck_volume = static_cast<int>(parsed);
    }
  } else if (full_key == L"capture.audio_duck_ignore") {
    std::wstring_view remaining = value;
    while (!remaining.empty()) {
      const size_t sep = remaining.find_first_of(L",;");
      const std::wstring item(Trim(remaining.substr(0, sep)));
      if (!item.empty()) config->capture.audio_duck_ignore.push_back(item);
      if (sep == std::wstring_view::npos) break;
      remaining.remove_prefix(sep + 1);
    }
  } else if (full_key == L"capture.mute_when_locked") {
    bool parsed = true;
    if (ParseBool(value, &parsed)) config->capture.mute_when_locked = parsed;
    else AddWarning(warnings, Format(L"invalid capture.mute_when_locked '{}' (kept default)", value));
  } else if (full_key == L"capture.mute_when_display_off") {
    bool parsed = true;
    if (ParseBool(value, &parsed)) config->capture.mute_when_display_off = parsed;
    else AddWarning(warnings, Format(L"invalid capture.mute_when_display_off '{}' (kept default)", value));
  } else if (full_key == L"capture.mute_when_suspended") {
    bool parsed = true;
    if (ParseBool(value, &parsed)) config->capture.mute_when_suspended = parsed;
    else AddWarning(warnings, Format(L"invalid capture.mute_when_suspended '{}' (kept default)", value));
  } else if (full_key == L"capture.eco") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.eco = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.eco '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.eco_qos") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.eco_qos = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.eco_qos '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.keepalive") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.keepalive = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.keepalive '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.interact_on_start") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.interact_on_start = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid capture.interact_on_start '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.keyboard_passthrough") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.keyboard_passthrough = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid capture.keyboard_passthrough '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.spoof_active") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.spoof_active = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.spoof_active '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.hide_taskbar") {
    bool parsed = false;
    if (ParseBool(value, &parsed)) {
      config->capture.hide_taskbar = parsed;
    } else {
      AddWarning(warnings, Format(L"invalid capture.hide_taskbar '{}' (kept default)", value));
    }
  } else if (full_key == L"capture.game_volume") {
    int32_t parsed = 0;
    if (ParseI32(value, &parsed) && parsed >= -1 && parsed <= 100) {
      config->capture.game_volume = parsed;
    } else {
      AddWarning(warnings,
                 Format(L"invalid capture.game_volume '{}' (-1 or 0..100)", value));
    }
  } else if (full_key == L"capture.launch_exe") {
    config->capture.launch_exe = value;
  } else if (full_key == L"capture.launch_args") {
    config->capture.launch_args = value;
  } else if (full_key == L"capture.launch_timeout_ms") {
    uint32_t parsed = 0;
    if (!ParseU32(value, &parsed) || parsed < 1000 || parsed > 300000) {
      AddWarning(warnings,
                 Format(L"invalid capture.launch_timeout_ms '{}' (1000..300000)", value));
    } else {
      config->capture.launch_timeout_ms = parsed;
    }
  } else {
    AddWarning(warnings, Format(L"unknown config key '{}' (ignored)", full_key));
  }
}

}  // namespace

const wchar_t* ToString(ForceTransparentPolicy policy) noexcept {
  switch (policy) {
    case ForceTransparentPolicy::Auto:
      return L"auto";
    case ForceTransparentPolicy::Always:
      return L"always";
    case ForceTransparentPolicy::Never:
      return L"never";
    default:
      return L"unknown";
  }
}

std::optional<ForceTransparentPolicy> ParseForceTransparentPolicy(std::wstring_view text) {
  const std::wstring lower = ToLowerCopy(Trim(text));
  if (lower == L"auto") return ForceTransparentPolicy::Auto;
  if (lower == L"always" || lower == L"force") return ForceTransparentPolicy::Always;
  if (lower == L"never" || lower == L"off") return ForceTransparentPolicy::Never;
  return std::nullopt;
}

const wchar_t* ToString(RestoreWallpaperPolicy policy) noexcept {
  switch (policy) {
    case RestoreWallpaperPolicy::ExitOnly:
      return L"exit_only";
    case RestoreWallpaperPolicy::Never:
      return L"never";
    default:
      return L"unknown";
  }
}

std::optional<RestoreWallpaperPolicy> ParseRestoreWallpaperPolicy(std::wstring_view text) {
  const std::wstring lower = ToLowerCopy(Trim(text));
  if (lower == L"exit_only" || lower == L"exit") {
    return RestoreWallpaperPolicy::ExitOnly;
  }
  if (lower == L"never" || lower == L"off") return RestoreWallpaperPolicy::Never;
  return std::nullopt;
}

Result<ConfigLoadResult> ParseConfigText(std::wstring_view text) {
  ConfigLoadResult result;
  std::wstring section;
  size_t line_start = 0;
  bool first_line = true;
  while (line_start <= text.size()) {
    size_t line_end = text.find(L'\n', line_start);
    const bool last = (line_end == std::wstring_view::npos);
    if (last) {
      line_end = text.size();
    }
    std::wstring_view line = text.substr(line_start, line_end - line_start);
    line_start = last ? text.size() + 1 : line_end + 1;

    if (first_line) {
      first_line = false;
      if (!line.empty() && line.front() == 0xFEFF) {
        line.remove_prefix(1);
      }
    }
    line = Trim(line);
    if (line.empty() || line.front() == L'#' || line.front() == L';') {
      continue;
    }
    if (line.front() == L'[') {
      if (line.back() != L']') {
        AddWarning(&result.warnings, Format(L"malformed section header '{}' (ignored)", line));
        section.clear();
        continue;
      }
      std::wstring name = ToLowerCopy(Trim(line.substr(1, line.size() - 2)));
      if (name == L"log" || name == L"host" || name == L"capture") {
        section = std::move(name);
      } else {
        AddWarning(&result.warnings, Format(L"unknown section '[{}]' (keys ignored)", name));
        section.clear();
      }
      continue;
    }
    const size_t equals = line.find(L'=');
    if (equals == std::wstring_view::npos) {
      AddWarning(&result.warnings, Format(L"malformed line '{}' (ignored)", line));
      continue;
    }
    const std::wstring key = ToLowerCopy(Trim(line.substr(0, equals)));
    const std::wstring value = Unquote(Trim(line.substr(equals + 1)));
    if (key.empty()) {
      AddWarning(&result.warnings, L"empty config key (ignored)");
      continue;
    }
    std::wstring full_key;
    if (key.find(L'.') != std::wstring::npos) {
      full_key = key;
    } else if (!section.empty()) {
      full_key = section + L"." + key;
    } else {
      AddWarning(&result.warnings, Format(L"key '{}' outside a known section (ignored)", key));
      continue;
    }
    ApplyKey(&result.config, full_key, value, &result.warnings);
  }
  return result;
}

Result<ConfigLoadResult> LoadConfigFile(const std::wstring& path) {
  const std::wstring expanded_path = win32::ExpandEnvironment(path);
  if (expanded_path.empty()) {
    return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                 L"LoadConfigFile", L"empty config path");
  }
  win32::UniqueHandle file(::CreateFileW(expanded_path.c_str(), GENERIC_READ,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_EXISTING,
                                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
                                        nullptr));
  if (!file.valid()) {
    return Error::FromLastError(Format(L"CreateFileW(config '{}')", expanded_path));
  }
  std::string bytes;
  char buffer[8192];
  for (;;) {
    DWORD read = 0;
    if (::ReadFile(file.get(), buffer, sizeof(buffer), &read, nullptr) == FALSE) {
      return Error::FromLastError(L"ReadFile(config)");
    }
    if (read == 0) {
      break;
    }
    bytes.append(buffer, read);
    if (bytes.size() > (4u * 1024u * 1024u)) {
      return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE)),
                   L"LoadConfigFile", L"config file exceeds 4 MiB");
    }
  }
  if (bytes.size() >= 2) {
    const auto b0 = static_cast<unsigned char>(bytes[0]);
    const auto b1 = static_cast<unsigned char>(bytes[1]);
    if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF)) {
      return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_UNSUPPORTED_TYPE)),
                   L"LoadConfigFile", L"UTF-16 config is not supported; save it as UTF-8");
    }
  }
  std::string_view utf8(bytes);
  if (utf8.size() >= 3 && static_cast<unsigned char>(utf8[0]) == 0xEF &&
      static_cast<unsigned char>(utf8[1]) == 0xBB &&
      static_cast<unsigned char>(utf8[2]) == 0xBF) {
    utf8.remove_prefix(3);
  }
  const std::wstring text = win32::Utf8ToWide(utf8);
  Result<ConfigLoadResult> parsed = ParseConfigText(text);
  if (!parsed.ok()) {
    return parsed.error();
  }
  ConfigLoadResult result = std::move(parsed).value();
  if (!result.config.log.file_path.empty()) {
    result.config.log.file_path = win32::ExpandEnvironment(result.config.log.file_path);
  }
  return result;
}

std::wstring DefaultLogFilePath() {
  return win32::GetLocalAppDataPath() + L"\\logs\\host.log";
}

}  // namespace wlp
