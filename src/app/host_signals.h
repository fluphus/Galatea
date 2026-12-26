#pragma once

#include <windows.h>
#include <aclapi.h>
#include <sddl.h>

#include <array>
#include <string>
#include <vector>

#include "app/host_controls.h"
#include "common/win32_raii.h"

#pragma comment(lib, "advapi32.lib")

namespace wlp::app {

// Only the interactive account may signal these fixed controls, including
// from a medium-integrity UI controlling its existing elevated host.
class HostSignalSecurity {
 public:
  HostSignalSecurity() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return;
    win32::UniqueHandle token_handle(token);
    DWORD bytes = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    if (bytes == 0) return;
    user_.resize(bytes);
    if (!::GetTokenInformation(token, TokenUser, user_.data(), bytes, &bytes)) {
      user_.clear();
      return;
    }
    PWSTR sid = nullptr;
    if (!::ConvertSidToStringSidW(UserSid(), &sid)) return;
    const std::wstring sddl =
        std::wstring(L"O:") + sid + L"D:P(A;;GA;;;SY)(A;;GA;;;" + sid +
        L")S:(ML;;NW;;;ME)";
    ::LocalFree(sid);
    if (::ConvertStringSecurityDescriptorToSecurityDescriptorW(
            sddl.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) {
      attributes_ = SECURITY_ATTRIBUTES{sizeof(attributes_), descriptor_, FALSE};
    }
  }

  ~HostSignalSecurity() {
    if (descriptor_) ::LocalFree(descriptor_);
  }

  HostSignalSecurity(const HostSignalSecurity&) = delete;
  HostSignalSecurity& operator=(const HostSignalSecurity&) = delete;

  win32::UniqueHandle Event(const wchar_t* name, bool shared, bool manual) {
    if (!descriptor_) return {};
    ::SetLastError(ERROR_SUCCESS);
    win32::UniqueHandle handle(::CreateEventExW(
        &attributes_, name, manual ? CREATE_EVENT_MANUAL_RESET : 0,
        SYNCHRONIZE | EVENT_MODIFY_STATE | READ_CONTROL));
    if (handle && ::GetLastError() == ERROR_ALREADY_EXISTS &&
        (!shared || !IsAccountSignal(handle.get()))) {
      return {};
    }
    return handle;
  }

  win32::UniqueHandle Mutex(const wchar_t* name) {
    if (!descriptor_) return {};
    ::SetLastError(ERROR_SUCCESS);
    win32::UniqueHandle handle(::CreateMutexExW(
        &attributes_, name, 0, SYNCHRONIZE | MUTEX_MODIFY_STATE | READ_CONTROL));
    if (handle && ::GetLastError() == ERROR_ALREADY_EXISTS &&
        !IsAccountSignal(handle.get())) {
      return {};
    }
    return handle;
  }

  win32::UniqueHandle OpenEventForSignal(const wchar_t* name) const {
    if (!descriptor_) return {};
    win32::UniqueHandle handle(::OpenEventW(EVENT_MODIFY_STATE | READ_CONTROL, FALSE, name));
    if (!handle || !IsAccountSignal(handle.get())) return {};
    return handle;
  }

 private:
  PSID UserSid() const {
    return reinterpret_cast<const TOKEN_USER*>(user_.data())->User.Sid;
  }

  bool IsAccountSignal(HANDLE handle) const {
    PSID owner = nullptr;
    PACL label = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    if (::GetSecurityInfo(handle, SE_KERNEL_OBJECT,
                          OWNER_SECURITY_INFORMATION | LABEL_SECURITY_INFORMATION,
                          &owner, nullptr, nullptr, &label, &descriptor) != ERROR_SUCCESS) {
      return false;
    }
    const auto cleanup = win32::MakeScopeExit([descriptor] { ::LocalFree(descriptor); });
    if (!owner || !::EqualSid(owner, UserSid()) || !label || label->AceCount != 1) {
      return false;
    }
    void* ace = nullptr;
    if (!::GetAce(label, 0, &ace)) return false;
    const auto* entry = static_cast<const SYSTEM_MANDATORY_LABEL_ACE*>(ace);
    PSID sid = const_cast<DWORD*>(&entry->SidStart);
    return entry->Header.AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE &&
           (entry->Mask & SYSTEM_MANDATORY_LABEL_NO_WRITE_UP) != 0 &&
           ::IsWellKnownSid(sid, WinMediumLabelSid) != FALSE;
  }

  std::vector<BYTE> user_;
  PSECURITY_DESCRIPTOR descriptor_ = nullptr;
  SECURITY_ATTRIBUTES attributes_{};
};

inline bool IsSignaled(const win32::UniqueHandle& handle) {
  return handle && ::WaitForSingleObject(handle.get(), 0) == WAIT_OBJECT_0;
}

inline bool TryAcquire(const win32::UniqueHandle& mutex) {
  if (!mutex) return false;
  const DWORD result = ::WaitForSingleObject(mutex.get(), 0);
  return result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
}

class HostControls {
 public:
  explicit HostControls(HostSignalSecurity& security) {
    for (size_t i = 0; i < kActions.size(); ++i) {
      handles_[i] = security.Event(
          HostControlEventName(::GetCurrentProcessId(), kActions[i]).c_str(),
          false, false);
    }
  }

  // Recovery waits may service Stop, but must leave other auto-reset events
  // signalled until their normal dispatch path is available again.
  bool TakeStop() {
    static_assert(kActions[0] == HostAction::Stop);
    return IsSignaled(handles_[0]);
  }

  template <typename Dispatch>
  void Poll(Dispatch dispatch) {
    for (size_t i = 0; i < kActions.size(); ++i) {
      if (IsSignaled(handles_[i])) dispatch(kActions[i]);
    }
  }

 private:
  static constexpr std::array kActions{HostAction::Stop,
                                       HostAction::Focus,
                                       HostAction::Boss,
                                       HostAction::TogglePassthrough,
                                       HostAction::Layout,
                                       HostAction::EnablePassthrough,
                                       HostAction::DisablePassthrough,
                                       HostAction::ZoomIn,
                                       HostAction::ZoomOut,
                                       HostAction::Center,
                                       HostAction::RaiseLayer,
                                       HostAction::RestoreLayout,
                                       HostAction::PlacePicture,
                                       HostAction::SetVolume,
                                       HostAction::PinLayer,
                                       HostAction::UnpinLayer,
                                       HostAction::ReloadHotkeys,
                                       HostAction::EnableKeyboard,
                                       HostAction::DisableKeyboard};
  std::array<win32::UniqueHandle, kActions.size()> handles_;
};

inline void NotifyControlPanel(bool active) {
  ::EnumWindows([](HWND hwnd, LPARAM mode) -> BOOL {
    wchar_t name[64]{};
    ::GetClassNameW(hwnd, name, static_cast<int>(std::size(name)));
    if (::lstrcmpW(name, L"WlpNativeControlPanel") == 0) {
      ::PostMessageW(hwnd, WM_APP + 10, static_cast<WPARAM>(mode), 0);
    }
    return TRUE;
  }, active ? 1 : 0);
}

// The mutex is held by the activation owner until it or any peer releases
// boss mode. No caller waits for that owner or another host's message pump.
class BossState {
 public:
  explicit BossState(HostSignalSecurity& security)
      : owner_(security.Mutex(L"Local\\WlpBossOwnerV2")),
        active_(security.Event(kBossActiveEvent, true, true)),
        release_(security.Event(L"Local\\WlpBossReleaseV2", true, true)) {}

  ~BossState() { Release(); }

  void Toggle() {
    if (owns_) {
      Release();
      return;
    }
    if (!active_ || !release_ || !owner_) return;
    if (TryAcquire(owner_)) {
      // A queued release from an abandoned or already-ended activation
      // never carries into the next activation.
      ::ResetEvent(release_.get());
      owns_ = true;
      ::SetEvent(active_.get());
      NotifyControlPanel(true);
    } else {
      ::SetEvent(release_.get());
    }
  }

  bool Poll() {
    if (owns_) {
      if (IsSignaled(release_)) Release();
    } else if (IsSignaled(active_) && TryAcquire(owner_)) {
      // A killed owner leaves an abandoned mutex and a signaled event.
      owns_ = true;
      Release();
    }
    return IsSignaled(active_);
  }

 private:
  void Release() {
    if (!owns_) return;
    ::ResetEvent(active_.get());
    ::ResetEvent(release_.get());
    NotifyControlPanel(false);
    owns_ = false;
    ::ReleaseMutex(owner_.get());
  }

  win32::UniqueHandle owner_;
  win32::UniqueHandle active_;
  win32::UniqueHandle release_;
  bool owns_ = false;
};

}  // namespace wlp::app
