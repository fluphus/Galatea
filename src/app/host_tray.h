// Extracted host utility components: TrayIcon, EcoQos, and LaunchApplication.
#pragma once

#include <windows.h>
#include <shellapi.h>

#include <functional>
#include <string>
#include <vector>

#include "app/art/app_icon.h"
#include "common/error.h"

namespace wlp::app {

enum class TrayCommand {
  None = 0,
  TogglePause,
  ToggleBoss,
  ToggleFocus,
  ToggleInteract,
  ToggleLayout,
  Exit
};

class HostTrayIcon {
 public:
  HostTrayIcon() = default;
  HostTrayIcon(const HostTrayIcon&) = delete;
  HostTrayIcon& operator=(const HostTrayIcon&) = delete;
  ~HostTrayIcon() { Destroy(); }

  bool Create(std::function<void(TrayCommand)> handler) {
    handler_ = std::move(handler);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &HostTrayIcon::WndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WlpTrayHost";
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      return false;
    }
    hwnd_ = ::CreateWindowExW(0, L"WlpTrayHost", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                              ::GetModuleHandleW(nullptr), this);
    if (hwnd_ == nullptr) return false;
    nid_ = NOTIFYICONDATAW{};
    nid_.cbSize = sizeof(nid_);
    nid_.hWnd = hwnd_;
    nid_.uID = 1;
    nid_.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid_.uCallbackMessage = kCallbackMessage;
    icon_ = LoadApplicationIcon(wc.hInstance,
                                ::GetSystemMetricsForDpi(SM_CXSMICON, ::GetDpiForSystem()));
    nid_.hIcon = icon_ ? icon_.get() : ::LoadIconW(wc.hInstance, MAKEINTRESOURCEW(IDI_GALATEA));
    ::wcsncpy_s(nid_.szTip, L"Galatea", _TRUNCATE);
    if (::Shell_NotifyIconW(NIM_ADD, &nid_) == FALSE) {
      Destroy();
      return false;
    }
    return true;
  }

  void Destroy() {
    if (hwnd_ != nullptr) {
      ::Shell_NotifyIconW(NIM_DELETE, &nid_);
      ::DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
  }

 private:
  static constexpr UINT kCallbackMessage = WM_APP + 0x52;
  static constexpr UINT kMenuPause = 1;
  static constexpr UINT kMenuBoss = 2;
  static constexpr UINT kMenuExit = 3;
  static constexpr UINT kMenuFocus = 4;
  static constexpr UINT kMenuInteract = 5;
  static constexpr UINT kMenuLayout = 6;

  static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    HostTrayIcon* self = reinterpret_cast<HostTrayIcon*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
      auto* create = reinterpret_cast<CREATESTRUCTW*>(lparam);
      self = reinterpret_cast<HostTrayIcon*>(create->lpCreateParams);
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self == nullptr) return ::DefWindowProcW(hwnd, msg, wparam, lparam);
    if (msg == kCallbackMessage) {
      if (lparam == WM_RBUTTONUP || lparam == WM_CONTEXTMENU) {
        self->ShowMenu();
      }
      return 0;
    }
    if (msg == WM_DESTROY) return 0;
    return ::DefWindowProcW(hwnd, msg, wparam, lparam);
  }

  void ShowMenu() {
    if (hwnd_ == nullptr || !handler_) return;
    HMENU menu = ::CreatePopupMenu();
    if (menu == nullptr) return;
    ::AppendMenuW(menu, MF_STRING, kMenuPause, L"Pause / Resume wallpaper");
    ::AppendMenuW(menu, MF_STRING, kMenuFocus, L"Focus game / Return to wallpaper");
    ::AppendMenuW(menu, MF_STRING, kMenuInteract, L"Interact with wallpaper game");
    ::AppendMenuW(menu, MF_STRING, kMenuLayout, L"Edit wallpaper layout");
    ::AppendMenuW(menu, MF_STRING, kMenuBoss, L"Boss mode (hide all games)");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, kMenuExit, L"Exit");
    POINT point{};
    ::GetCursorPos(&point);
    const UINT command = ::TrackPopupMenu(
        menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY, point.x, point.y, 0, hwnd_, nullptr);
    ::DestroyMenu(menu);
    ::PostMessageW(hwnd_, WM_NULL, 0, 0);
    switch (command) {
      case kMenuPause:
        handler_(TrayCommand::TogglePause);
        break;
      case kMenuBoss:
        handler_(TrayCommand::ToggleBoss);
        break;
      case kMenuFocus:
        handler_(TrayCommand::ToggleFocus);
        break;
      case kMenuInteract:
        handler_(TrayCommand::ToggleInteract);
        break;
      case kMenuLayout:
        handler_(TrayCommand::ToggleLayout);
        break;
      case kMenuExit:
        handler_(TrayCommand::Exit);
        break;
      default:
        break;
    }
  }

  HWND hwnd_ = nullptr;
  ApplicationIcon icon_;
  NOTIFYICONDATAW nid_{};
  std::function<void(TrayCommand)> handler_;
};

class EcoQos {
 public:
  EcoQos() = default;
  EcoQos(const EcoQos&) = delete;
  EcoQos& operator=(const EcoQos&) = delete;
  ~EcoQos() { Disable(); }

  // EcoQoS is only ever applied to our own host process: lowering the game
  // process priority risks ACE/watchdogs and is explicitly forbidden.
  bool EnableSelf() {
    if (active_) return false;
    process_ = ::OpenProcess(PROCESS_SET_INFORMATION | PROCESS_SET_QUOTA, FALSE,
                             ::GetCurrentProcessId());
    if (process_ == nullptr) return false;
    original_priority_ = ::GetPriorityClass(process_);
    if (original_priority_ == 0) {
      ::CloseHandle(process_);
      process_ = nullptr;
      return false;
    }
    if (::SetPriorityClass(process_, IDLE_PRIORITY_CLASS) == FALSE) {
      ::CloseHandle(process_);
      process_ = nullptr;
      return false;
    }
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    if (::SetProcessInformation(process_, ProcessPowerThrottling, &throttling,
                                sizeof(throttling)) == FALSE) {
      ::SetPriorityClass(process_, original_priority_);
      ::CloseHandle(process_);
      process_ = nullptr;
      return false;
    }
    active_ = true;
    return true;
  }

  void Disable() noexcept {
    if (!active_ || process_ == nullptr) return;
    PROCESS_POWER_THROTTLING_STATE throttling{};
    throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    throttling.StateMask = 0;
    (void)::SetProcessInformation(process_, ProcessPowerThrottling, &throttling, sizeof(throttling));
    (void)::SetPriorityClass(process_, original_priority_);
    ::CloseHandle(process_);
    process_ = nullptr;
    active_ = false;
  }

  [[nodiscard]] bool active() const noexcept { return active_; }

 private:
  HANDLE process_ = nullptr;
  DWORD original_priority_ = 0;
  bool active_ = false;
};

inline Status LaunchApplication(const std::wstring& executable, const std::wstring& arguments,
                                DWORD* process_id) {
  if (process_id != nullptr) *process_id = 0;
  if (executable.empty()) {
    return Status(Error(E_INVALIDARG, L"LaunchApplication", L"empty executable"));
  }
  std::wstring command = L"\"" + executable + L"\"";
  if (!arguments.empty()) {
    command += L" ";
    command += arguments;
  }
  std::vector<wchar_t> mutable_command(command.begin(), command.end());
  mutable_command.push_back(L'\0');
  std::wstring working_directory;
  const size_t slash = executable.find_last_of(L"\\/");
  if (slash != std::wstring::npos) {
    working_directory = executable.substr(0, slash);
  }
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  if (::CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE,
                       CREATE_UNICODE_ENVIRONMENT, nullptr,
                       working_directory.empty() ? nullptr : working_directory.c_str(), &startup,
                       &process) == FALSE) {
    return Status(Error::FromLastError(L"LaunchApplication(CreateProcess)"));
  }
  ::CloseHandle(process.hThread);
  ::CloseHandle(process.hProcess);
  if (process_id != nullptr) *process_id = process.dwProcessId;
  return Status::Ok();
}

}  // namespace wlp::app
