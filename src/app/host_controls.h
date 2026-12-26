#pragma once

#include <windows.h>

#include <string>

namespace wlp::app {

enum class HostAction : unsigned {
  Stop = 0,
  Focus = 3,
  Boss = 4,
  TogglePassthrough = 5,
  Layout = 6,
  EnablePassthrough = 7,
  DisablePassthrough = 8,
  ZoomIn = 9,
  ZoomOut = 10,
  Center = 11,
  RaiseLayer = 12,
  RestoreLayout = 13,
  PlacePicture = 14,
  SetVolume = 15,
  PinLayer = 16,
  UnpinLayer = 17,
  ReloadHotkeys = 18,
  EnableKeyboard = 19,
  DisableKeyboard = 20,
};

inline constexpr wchar_t kBossActiveEvent[] = L"Local\\WlpBossActiveV2";

inline std::wstring HostControlEventName(DWORD host_pid, HostAction action) {
  if (action == HostAction::Stop) {
    return L"Local\\WlpHostStop_" + std::to_wstring(host_pid);
  }
  return L"Local\\WlpHostControl_" + std::to_wstring(host_pid) + L"_" +
         std::to_wstring(static_cast<unsigned>(action));
}

// Clear a queued opposite request before signalling the new one, so the
// host's fixed polling order cannot override the panel's last click.
inline HostAction OppositeAction(HostAction action) {
  switch (action) {
    case HostAction::EnableKeyboard: return HostAction::DisableKeyboard;
    case HostAction::DisableKeyboard: return HostAction::EnableKeyboard;
    case HostAction::EnablePassthrough: return HostAction::DisablePassthrough;
    case HostAction::DisablePassthrough: return HostAction::EnablePassthrough;
    case HostAction::PinLayer: return HostAction::UnpinLayer;
    case HostAction::UnpinLayer: return HostAction::PinLayer;
    default: return action;
  }
}

inline DWORD SignalHostAction(DWORD pid, HostAction action) {
  const auto open = [pid](HostAction id) {
    return ::OpenEventW(EVENT_MODIFY_STATE, FALSE, HostControlEventName(pid, id).c_str());
  };
  const HANDLE event = open(action);
  if (!event) return ::GetLastError();
  DWORD error = ERROR_SUCCESS;
  if (const auto other = OppositeAction(action); other != action) {
    const HANDLE previous = open(other);
    if (previous) {
      if (!::ResetEvent(previous)) error = ::GetLastError();
      ::CloseHandle(previous);
    } else if (::GetLastError() != ERROR_FILE_NOT_FOUND) {
      error = ::GetLastError();
    }
  }
  if (error == ERROR_SUCCESS) {
    if (action == HostAction::Focus) ::AllowSetForegroundWindow(pid);
    if (!::SetEvent(event)) error = ::GetLastError();
  }
  ::CloseHandle(event);
  return error;
}

}  // namespace wlp::app
