// UI hotkey preflight, friendly display formatting, and host status formatting.
// Builds on app/hotkey_spec.h so Galatea and GalateaHost share one parser/grammar.
#pragma once

#include <windows.h>

#include <cwctype>
#include <string>
#include <string_view>

#include "app/hotkey_spec.h"
#include "app/ui_control_state.h"

namespace wlp::app {

inline constexpr wchar_t kDefaultBossHotkey[] = L"ctrl+alt+f11";
inline constexpr UINT kHotkeyProbeId = 0x7FFF;

enum class HotkeyResult { Ok, SyntaxError, Conflict, Dangerous, Reserved };

struct HotkeyCheck {
  HotkeyResult result = HotkeyResult::SyntaxError;
  InputHotkey parsed{};
  std::wstring canonical;
  DWORD error = 0;
  std::wstring message;
};

inline std::wstring TrimWideCopy(std::wstring_view text) {
  std::wstring out(text);
  while (!out.empty() && ::iswspace(out.front()) != 0) out.erase(out.begin());
  while (!out.empty() && ::iswspace(out.back()) != 0) out.pop_back();
  return out;
}

inline std::wstring FriendlyKey(std::wstring_view value, bool spaced = true) {
  std::wstring out;
  bool first = true;
  for (wchar_t ch : value) {
    if (ch == L'+') {
      first = true;
      out += spaced ? L" + " : L"+";
    } else {
      out += first ? static_cast<wchar_t>(::towupper(ch)) : ch;
      first = false;
    }
  }
  return out;
}

inline bool ProbeKeyboardHotkey(const InputHotkey& hotkey, DWORD* error) {
  if (error != nullptr) *error = 0;
  if (hotkey.kind != InputHotkeyKind::Keyboard) return true;
  if (::RegisterHotKey(nullptr, kHotkeyProbeId, HotkeyModifiers(hotkey) | MOD_NOREPEAT,
                       hotkey.virtual_key) == FALSE) {
    if (error != nullptr) *error = ::GetLastError();
    return false;
  }
  ::UnregisterHotKey(nullptr, kHotkeyProbeId);
  return true;
}

inline HotkeyCheck CheckHotkey(const std::wstring& text, bool boss) {
  HotkeyCheck check;
  const std::wstring trimmed = TrimWideCopy(text);
  if (trimmed.empty()) {
    check.result = HotkeyResult::SyntaxError;
    check.message = L"快捷键不能为空";
    return check;
  }
  InputHotkey parsed;
  if (!ParseInputHotkey(trimmed, &parsed)) {
    check.result = HotkeyResult::SyntaxError;
    check.message = boss ? L"格式无效，示例：Ctrl+Alt+F11、Mouse4、WheelUp"
                         : L"格式无效，请使用 Ctrl / Alt / Shift 加按键（如 Ctrl+Alt+F9）";
    return check;
  }
  check.parsed = parsed;
  check.canonical = CanonicalHotkey(parsed);
  if (parsed.win || (parsed.kind == InputHotkeyKind::Keyboard &&
                     IsReservedKeyboardHotkey(HotkeyModifiers(parsed), parsed.virtual_key))) {
    check.result = HotkeyResult::Reserved;
    check.message = L"系统保留组合，请换用其他按键";
    return check;
  }
  if (!boss && (parsed.kind != InputHotkeyKind::Keyboard || HotkeyModifiers(parsed) == 0)) {
    check.message = L"需包含 Ctrl、Alt 或 Shift 修饰键";
    return check;
  }
  std::wstring danger_reason;
  if (IsDangerousHotkey(parsed, &danger_reason)) {
    check.result = HotkeyResult::Dangerous;
    check.message = danger_reason;
    return check;
  }
  check.result = HotkeyResult::Ok;
  check.message = L"可用";
  return check;
}

inline bool IsUsableHotkey(const HotkeyCheck& check) {
  return check.result == HotkeyResult::Ok || check.result == HotkeyResult::Dangerous;
}

inline void ProbeHotkey(HotkeyCheck& check) {
  if (!IsUsableHotkey(check) || ProbeKeyboardHotkey(check.parsed, &check.error)) return;
  check.result = HotkeyResult::Conflict;
  check.message = L"此快捷键已被其他程序占用";
}

inline const wchar_t* HotkeyResultName(HotkeyResult result) {
  switch (result) {
    case HotkeyResult::Ok:
      return L"ok";
    case HotkeyResult::SyntaxError:
      return L"syntax-error";
    case HotkeyResult::Conflict:
      return L"conflict";
    case HotkeyResult::Dangerous:
      return L"dangerous";
    case HotkeyResult::Reserved:
      return L"reserved";
  }
  return L"unknown";
}

inline std::wstring HostHotkeyEntryStatusText(std::wstring_view label,
                                              const HostHotkeyEntryStatus& status) {
  const std::wstring display = status.spec.empty() ? L"" : FriendlyKey(status.spec, false);
  if (status.registered()) return std::wstring(label) + L"已生效：" + display;
  if (status.result == L"invalid") {
    return std::wstring(label) + L"格式无效（" + display + L"），请修改并保存";
  }
  if (status.result == L"conflict") {
    return std::wstring(label) + L"已被占用（" + display + L"），请更换并保存";
  }
  return std::wstring(label) + L"状态异常";
}

}  // namespace wlp::app
