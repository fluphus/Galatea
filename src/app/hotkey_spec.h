// Single source of truth for Galatea hotkey grammar, canonical formatting,
// safety classification, and per-host hotkey status persistence.
// Shared by both Galatea and GalateaHost so syntax and semantics never drift.
#pragma once

#include <windows.h>

#include <cwctype>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "app/ui_control_state.h"
#include "common/ini_document.h"

namespace wlp::app {

inline constexpr wchar_t kDefaultPauseKeyboardHotkey[] = L"ctrl+alt+f5";

enum class InputHotkeyKind { Keyboard, MouseButton, MouseWheel };

struct InputHotkey {
  bool ctrl = false;
  bool alt = false;
  bool shift = false;
  bool win = false;
  InputHotkeyKind kind = InputHotkeyKind::Keyboard;
  UINT virtual_key = 0;
  int mouse_button = 1;  // 1 left, 2 right, 3 middle, 4/5 X buttons
  int wheel_delta = 0;   // +120 / -120
  bool valid = false;
};

inline bool ParseInputHotkey(std::wstring_view text, InputHotkey* out) {
  if (out == nullptr || text.empty()) return false;
  InputHotkey result;
  bool have_key = false;
  size_t position = 0;
  while (position <= text.size()) {
    const size_t plus = text.find(L'+', position);
    const size_t end = plus == std::wstring_view::npos ? text.size() : plus;
    std::wstring token(text.substr(position, end - position));
    while (!token.empty() && ::iswspace(token.front()) != 0) token.erase(token.begin());
    while (!token.empty() && ::iswspace(token.back()) != 0) token.pop_back();
    for (wchar_t& character : token) {
      character = static_cast<wchar_t>(::towlower(character));
    }
    if (token == L"ctrl" || token == L"control") {
      result.ctrl = true;
    } else if (token == L"alt" || token == L"menu") {
      result.alt = true;
    } else if (token == L"shift") {
      result.shift = true;
    } else if (token == L"win" || token == L"windows") {
      result.win = true;
    } else if (!have_key && !token.empty()) {
      have_key = true;
      if (token == L"mouse1" || token == L"lmb") {
        result.kind = InputHotkeyKind::MouseButton;
        result.mouse_button = 1;
      } else if (token == L"mouse2" || token == L"rmb") {
        result.kind = InputHotkeyKind::MouseButton;
        result.mouse_button = 2;
      } else if (token == L"mouse3" || token == L"mmb") {
        result.kind = InputHotkeyKind::MouseButton;
        result.mouse_button = 3;
      } else if (token == L"mouse4" || token == L"xbutton1") {
        result.kind = InputHotkeyKind::MouseButton;
        result.mouse_button = 4;
      } else if (token == L"mouse5" || token == L"xbutton2") {
        result.kind = InputHotkeyKind::MouseButton;
        result.mouse_button = 5;
      } else if (token == L"wheelup") {
        result.kind = InputHotkeyKind::MouseWheel;
        result.wheel_delta = 120;
      } else if (token == L"wheeldown") {
        result.kind = InputHotkeyKind::MouseWheel;
        result.wheel_delta = -120;
      } else if (token.size() == 1) {
        result.virtual_key = static_cast<UINT>(::towupper(token[0]));
        if (!((result.virtual_key >= 'A' && result.virtual_key <= 'Z') ||
              (result.virtual_key >= '0' && result.virtual_key <= '9'))) {
          return false;
        }
      } else if (token.size() >= 2 && token[0] == L'f') {
        if (token.find_first_not_of(L"0123456789", 1) != std::wstring::npos || token.size() > 3) {
          return false;
        }
        const int function = _wtoi(token.c_str() + 1);
        if (function < 1 || function > 24) return false;
        result.virtual_key = static_cast<UINT>(VK_F1 + function - 1);
      } else if (token == L"space") {
        result.virtual_key = VK_SPACE;
      } else if (token == L"tab") {
        result.virtual_key = VK_TAB;
      } else if (token == L"escape" || token == L"esc") {
        result.virtual_key = VK_ESCAPE;
      } else if (token == L"enter" || token == L"return") {
        result.virtual_key = VK_RETURN;
      } else if (token == L"backspace") {
        result.virtual_key = VK_BACK;
      } else if (token == L"delete") {
        result.virtual_key = VK_DELETE;
      } else if (token == L"insert") {
        result.virtual_key = VK_INSERT;
      } else if (token == L"home") {
        result.virtual_key = VK_HOME;
      } else if (token == L"end") {
        result.virtual_key = VK_END;
      } else if (token == L"pageup") {
        result.virtual_key = VK_PRIOR;
      } else if (token == L"pagedown") {
        result.virtual_key = VK_NEXT;
      } else if (token == L"up") {
        result.virtual_key = VK_UP;
      } else if (token == L"down") {
        result.virtual_key = VK_DOWN;
      } else if (token == L"left") {
        result.virtual_key = VK_LEFT;
      } else if (token == L"right") {
        result.virtual_key = VK_RIGHT;
      } else if (token == L"printscreen" || token == L"prtsc") {
        result.virtual_key = VK_SNAPSHOT;
      } else if (token == L"pause") {
        result.virtual_key = VK_PAUSE;
      } else if (token == L"capslock") {
        result.virtual_key = VK_CAPITAL;
      } else if (token == L"numlock") {
        result.virtual_key = VK_NUMLOCK;
      } else {
        return false;
      }
    } else {
      return false;
    }
    if (plus == std::wstring_view::npos) break;
    position = plus + 1;
  }
  if (!have_key) return false;
  result.valid = true;
  *out = result;
  return true;
}

inline UINT HotkeyModifiers(const InputHotkey& key) noexcept {
  return (key.ctrl ? MOD_CONTROL : 0u) | (key.alt ? MOD_ALT : 0u) |
         (key.shift ? MOD_SHIFT : 0u) | (key.win ? MOD_WIN : 0u);
}

inline std::wstring KeyboardKeyToken(UINT virtual_key) {
  if (virtual_key >= 'A' && virtual_key <= 'Z') {
    return std::wstring(1, static_cast<wchar_t>(virtual_key));
  }
  if (virtual_key >= '0' && virtual_key <= '9') {
    return std::wstring(1, static_cast<wchar_t>(virtual_key));
  }
  if (virtual_key >= VK_F1 && virtual_key <= VK_F24) {
    return L"f" + std::to_wstring(virtual_key - VK_F1 + 1);
  }
  struct NamedKey {
    UINT virtual_key;
    const wchar_t* name;
  };
  static constexpr NamedKey kNamedKeys[] = {
      {VK_SPACE, L"space"},     {VK_TAB, L"tab"},
      {VK_ESCAPE, L"esc"},      {VK_RETURN, L"enter"},
      {VK_BACK, L"backspace"},  {VK_DELETE, L"delete"},
      {VK_INSERT, L"insert"},   {VK_HOME, L"home"},
      {VK_END, L"end"},         {VK_PRIOR, L"pageup"},
      {VK_NEXT, L"pagedown"},   {VK_UP, L"up"},
      {VK_DOWN, L"down"},       {VK_LEFT, L"left"},
      {VK_RIGHT, L"right"},     {VK_SNAPSHOT, L"printscreen"},
      {VK_PAUSE, L"pause"},     {VK_CAPITAL, L"capslock"},
      {VK_NUMLOCK, L"numlock"},
  };
  for (const NamedKey& key : kNamedKeys) {
    if (key.virtual_key == virtual_key) return key.name;
  }
  return L"?";
}

inline std::wstring CanonicalHotkey(const InputHotkey& hotkey) {
  std::wstring result;
  const auto append = [&result](const std::wstring& token) {
    if (!result.empty()) result.push_back(L'+');
    result += token;
  };
  if (hotkey.ctrl) append(L"ctrl");
  if (hotkey.alt) append(L"alt");
  if (hotkey.shift) append(L"shift");
  if (hotkey.win) append(L"win");
  if (hotkey.kind == InputHotkeyKind::MouseButton) {
    append(L"mouse" + std::to_wstring(hotkey.mouse_button));
  } else if (hotkey.kind == InputHotkeyKind::MouseWheel) {
    append(hotkey.wheel_delta > 0 ? L"wheelup" : L"wheeldown");
  } else {
    append(KeyboardKeyToken(hotkey.virtual_key));
  }
  return result;
}

inline bool IsDangerousHotkey(const InputHotkey& hotkey, std::wstring* reason) {
  if (reason != nullptr) reason->clear();
  const bool no_modifiers = !hotkey.ctrl && !hotkey.alt && !hotkey.shift && !hotkey.win;
  if (hotkey.kind == InputHotkeyKind::Keyboard && no_modifiers &&
      ((hotkey.virtual_key >= 'A' && hotkey.virtual_key <= 'Z') ||
       (hotkey.virtual_key >= '0' && hotkey.virtual_key <= '9'))) {
    if (reason != nullptr) {
      *reason = L"单独的字母或数字键在打字时极易误触。";
    }
    return true;
  }
  if (hotkey.kind == InputHotkeyKind::MouseButton &&
      (hotkey.mouse_button == 1 || hotkey.mouse_button == 2)) {
    if (reason != nullptr) {
      *reason = hotkey.mouse_button == 1
                    ? L"设为鼠标左键会拦截正常点击。"
                    : L"设为鼠标右键会拦截右键菜单和操作。";
    }
    return true;
  }
  return false;
}

struct HostHotkeyEntryStatus {
  std::wstring result;  // "ok", "mouse-ok", "conflict", "invalid"
  std::wstring spec;

  bool registered() const { return result == L"ok" || result == L"mouse-ok"; }
  bool operator==(const HostHotkeyEntryStatus&) const = default;
};

struct HostHotkeyStatusSnapshot {
  std::uint64_t updated = 0;
  HostHotkeyEntryStatus boss;
  HostHotkeyEntryStatus focus;
  HostHotkeyEntryStatus interact;
  HostHotkeyEntryStatus layout;

  bool operator==(const HostHotkeyStatusSnapshot& other) const {
    return boss == other.boss && focus == other.focus && interact == other.interact &&
           layout == other.layout;
  }
};

inline bool ReadHostHotkeyStatusFile(const std::wstring& path, HostHotkeyStatusSnapshot* out) {
  if (out == nullptr || path.empty()) return false;
  std::wstring text;
  if (!ReadTextFileLimited(path, &text, 64 * 1024)) return false;
  std::vector<IniSection> sections;
  if (!ParseIniText(text, &sections)) return false;
  const auto get = [&](std::wstring_view key) { return IniGetValue(sections, L"", key); };
  HostHotkeyStatusSnapshot snap;
  snap.boss.result = get(L"boss");
  snap.boss.spec = get(L"boss_spec");
  if (snap.boss.spec.empty()) snap.boss.spec = get(L"spec");
  snap.focus.result = get(L"focus");
  snap.focus.spec = get(L"focus_spec");
  snap.interact.result = get(L"interact");
  snap.interact.spec = get(L"interact_spec");
  snap.layout.result = get(L"layout");
  snap.layout.spec = get(L"layout_spec");
  if (snap.boss.result.empty() && snap.focus.result.empty() && snap.interact.result.empty() &&
      snap.layout.result.empty()) {
    return false;
  }
  *out = std::move(snap);
  return true;
}

}  // namespace wlp::app
