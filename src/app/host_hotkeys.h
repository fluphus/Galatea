#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "app/game_window.h"
#include "app/host_signals.h"
#include "app/panel_payload.h"
#include "common/win32_util.h"

namespace wlp::app {

inline constexpr std::array kRoutedHotkeyActions{
    HostAction::Focus, HostAction::TogglePassthrough, HostAction::Layout};
using RoutedHotkeyBindings = std::array<LPARAM, kRoutedHotkeyActions.size()>;

enum class HotkeyDestination { Local, Forwarded, NoTarget, DeliveryFailed };

struct HotkeyPeerCandidate {
  HWND layer = nullptr;
  HWND game = nullptr;
  uint64_t game_created = 0;
  bool foreground = false;
  bool native = false;
  bool editing = false;
  bool visible = false;
  bool selected = false;
};

// Candidates already match the action and exact combination and are in the
// real desktop stacking order, highest first.
inline const HotkeyPeerCandidate* SelectHotkeyPeer(
    std::span<const HotkeyPeerCandidate> candidates, HostAction action) {
  const auto first = [&](auto predicate) -> const HotkeyPeerCandidate* {
    const auto found = std::find_if(candidates.begin(), candidates.end(), predicate);
    return found == candidates.end() ? nullptr : &*found;
  };
  if (action == HostAction::Focus) {
    if (const auto* foreground = first([](const auto& peer) { return peer.foreground; })) {
      return foreground;
    }
    if (const auto* native = first([](const auto& peer) { return peer.native; })) return native;
  }
  if (const auto* editor = first([](const auto& peer) {
        return peer.visible && peer.editing && !peer.native;
      })) {
    return editor;
  }
  if (const auto* selected = first([](const auto& peer) {
        return peer.selected && peer.visible && !peer.native;
      })) {
    return selected;
  }
  if (const auto* top = first([](const auto& peer) { return peer.visible && !peer.native; })) {
    return top;
  }
  // With a unique binding the key remains usable before the first frame or
  // while paused. A shared binding has no implicit target when all are hidden.
  return candidates.size() == 1 ? &candidates.front() : nullptr;
}

class HostHotkeyPeers {
 public:
  HostHotkeyPeers(HostSignalSecurity& security, CaptureWindowIdentity game,
                 RoutedHotkeyBindings bindings)
      : security_(security), game_(game), bindings_(bindings),
        host_created_(ProcessCreationTime(::GetCurrentProcessId())) {
    if (host_created_ == 0) return;
    for (size_t i = 0; i < bindings_.size(); ++i) {
      if (bindings_[i] != 0) {
        signals_[i] = security_.Event(
            SignalName(::GetCurrentProcessId(), host_created_, i).c_str(), false, false);
        if (kRoutedHotkeyActions[i] == HostAction::Focus) {
          return_signal_ = security_.Event(
              SignalName(::GetCurrentProcessId(), host_created_, i, true).c_str(), false, false);
        }
      }
    }
  }

  ~HostHotkeyPeers() { Detach(); }

  void UpdateBindings(RoutedHotkeyBindings bindings) {
    if (bindings_ == bindings) return;
    bindings_ = bindings;
    if (host_created_ != 0) {
      for (size_t i = 0; i < bindings_.size(); ++i) {
        if (bindings_[i] != 0 && !signals_[i]) {
          signals_[i] = security_.Event(
              SignalName(::GetCurrentProcessId(), host_created_, i).c_str(), false, false);
          if (kRoutedHotkeyActions[i] == HostAction::Focus && !return_signal_) {
            return_signal_ = security_.Event(
                SignalName(::GetCurrentProcessId(), host_created_, i, true).c_str(), false, false);
          }
        }
      }
    }
    if (layer_ && IsLocalWindow(layer_)) {
      for (size_t i = 0; i < bindings_.size(); ++i) {
        if (bindings_[i] != 0) {
          (void)Set(layer_, kBindings[i], static_cast<uintptr_t>(bindings_[i]));
        } else {
          ::RemovePropW(layer_, kBindings[i]);
        }
      }
    }
  }

  void Publish(HWND layer, bool native, bool editing) {
    const auto mode = static_cast<uintptr_t>(native ? kNative : editing ? kEditing : kWallpaper);
    if (layer_ == layer) {
      if (layer_ && mode_ != mode) {
        if (Set(layer_, kMode, mode)) mode_ = mode;
      }
      return;
    }
    Detach();
    if (!IsLocalWindow(layer)) return;
    layer_ = layer;
    bool valid = Set(layer_, kGame, reinterpret_cast<uintptr_t>(game_.hwnd)) &&
                 Set(layer_, kMode, mode);
    for (size_t i = 0; i < bindings_.size(); ++i) {
      if (bindings_[i] != 0) {
        valid = Set(layer_, kBindings[i], static_cast<uintptr_t>(bindings_[i])) && valid;
      }
    }
    // Publish the marker last so readers never see a partly initialized peer.
    if (!valid || !Set(layer_, kGameCreated, game_.created)) {
      Detach();
      return;
    }
    mode_ = mode;
  }

  HotkeyDestination Route(HostAction action, LPARAM binding, HWND own_layer) const {
    const auto slot = Slot(action);
    if (!slot || bindings_[*slot] != binding) return HotkeyDestination::NoTarget;
    const HWND foreground = ::GetForegroundWindow();
    HWND parent = ::GetAncestor(own_layer, GA_PARENT);
    if (!parent) parent = ::FindWindowW(L"Progman", nullptr);
    if (!parent) {
      return mode_ == kNative && game_.hwnd == foreground ? HotkeyDestination::Local
                                                         : HotkeyDestination::NoTarget;
    }
    const HWND owner = ::GetAncestor(foreground, GA_ROOTOWNER);
    const DWORD selected_host_pid = ReadSelectedHostPid(FindPanelPayloadPublisher());
    const DWORD own_pid = ::GetCurrentProcessId();
    std::vector<HotkeyPeerCandidate> candidates;
    for (const HWND layer : win32::GetDirectChildrenTopToBottom(parent)) {
      if (layer == own_layer) {
        candidates.push_back({layer, game_.hwnd, game_.created,
                              game_.hwnd == foreground || game_.hwnd == owner,
                              mode_ == kNative && ::IsWindowVisible(game_.hwnd) != FALSE,
                              mode_ == kEditing, ::IsWindowVisible(layer) != FALSE,
                              selected_host_pid != 0 && selected_host_pid == own_pid});
        continue;
      }
      if (Get(layer, kBindings[*slot]) != static_cast<uintptr_t>(binding)) continue;
      wchar_t class_name[64]{};
      ::GetClassNameW(layer, class_name, static_cast<int>(std::size(class_name)));
      if (::lstrcmpW(class_name, L"WlpDesktopHostWindow") != 0) continue;
      const auto created = Get(layer, kGameCreated);
      const HWND game = reinterpret_cast<HWND>(Get(layer, kGame));
      if (created == 0 || !::IsWindow(game)) continue;
      const uintptr_t mode = Get(layer, kMode);
      if (mode < kWallpaper || mode > kNative) continue;
      DWORD layer_pid = 0;
      (void)::GetWindowThreadProcessId(layer, &layer_pid);
      candidates.push_back({layer, game, created, game == foreground || game == owner,
                            mode == kNative && ::IsWindowVisible(game) != FALSE,
                            mode == kEditing, ::IsWindowVisible(layer) != FALSE,
                            selected_host_pid != 0 && selected_host_pid == layer_pid});
    }
    const auto* peer = SelectHotkeyPeer(candidates, action);
    if (!peer) return HotkeyDestination::NoTarget;
    if (peer->layer == own_layer) return HotkeyDestination::Local;
    return Forward(*peer, *slot) ? HotkeyDestination::Forwarded
                                 : HotkeyDestination::DeliveryFailed;
  }

  template <typename Dispatch>
  void Poll(bool native, Dispatch dispatch) {
    const bool return_requested = IsSignaled(return_signal_);
    for (size_t i = 0; i < signals_.size(); ++i) {
      const bool requested = IsSignaled(signals_[i]);
      const auto action = kRoutedHotkeyActions[i];
      // A queued keyboard handoff is for the state in which it was selected.
      // If a direct request already changed that state, it cannot reopen it.
      if (action == HostAction::Focus ? (native ? return_requested : requested) : requested) {
        dispatch(action);
      }
    }
  }

 private:
  static constexpr uintptr_t kWallpaper = 1;
  static constexpr uintptr_t kEditing = 2;
  static constexpr uintptr_t kNative = 3;
  static constexpr wchar_t kGame[] = L"Galatea.Hotkey.Game.1";
  static constexpr wchar_t kGameCreated[] = L"Galatea.Hotkey.GameCreated.1";
  static constexpr wchar_t kMode[] = L"Galatea.Hotkey.Mode.1";
  static constexpr std::array kBindings{
      L"Galatea.Hotkey.Focus.1", L"Galatea.Hotkey.Passthrough.1",
      L"Galatea.Hotkey.Layout.1"};

  static uintptr_t Get(HWND window, const wchar_t* property) {
    return reinterpret_cast<uintptr_t>(::GetPropW(window, property));
  }

  static bool Set(HWND window, const wchar_t* property, uintptr_t value) {
    return ::SetPropW(window, property, reinterpret_cast<HANDLE>(value)) != FALSE;
  }

  static bool IsLocalWindow(HWND window) {
    DWORD pid = 0;
    return ::GetWindowThreadProcessId(window, &pid) != 0 && pid == ::GetCurrentProcessId();
  }

  void Detach() {
    if (layer_ && IsLocalWindow(layer_)) {
      ::RemovePropW(layer_, kGameCreated);
      ::RemovePropW(layer_, kGame);
      ::RemovePropW(layer_, kMode);
      for (const auto* property : kBindings) ::RemovePropW(layer_, property);
    }
    layer_ = nullptr;
    mode_ = 0;
  }

  static std::optional<size_t> Slot(HostAction action) {
    const auto it = std::find(kRoutedHotkeyActions.begin(), kRoutedHotkeyActions.end(), action);
    if (it == kRoutedHotkeyActions.end()) return std::nullopt;
    return static_cast<size_t>(it - kRoutedHotkeyActions.begin());
  }

  static std::wstring SignalName(DWORD pid, uint64_t created, size_t slot,
                                 bool return_to_wallpaper = false) {
    return L"Local\\WlpPeerHotkey_" + std::to_wstring(pid) + L"_" + std::to_wstring(created) +
           L"_" + std::to_wstring(static_cast<unsigned>(kRoutedHotkeyActions[slot])) +
           (return_to_wallpaper ? L"_return" : L"");
  }

  static std::wstring ImagePath(HANDLE process) {
    std::wstring image(32768, L'\0');
    DWORD length = static_cast<DWORD>(image.size());
    if (!::QueryFullProcessImageNameW(process, 0, image.data(), &length)) return {};
    image.resize(length);
    return image;
  }

  static bool SameName(std::wstring_view lhs, std::wstring_view rhs) {
    return !lhs.empty() && !rhs.empty() &&
           ::CompareStringOrdinal(lhs.data(), static_cast<int>(lhs.size()), rhs.data(),
                                  static_cast<int>(rhs.size()), TRUE) == CSTR_EQUAL;
  }

  static bool SameInstallation(HANDLE peer) {
    const auto local = ImagePath(::GetCurrentProcess());
    const auto remote = ImagePath(peer);
    if (SameName(local, remote)) return true;
    const auto local_separator = local.find_last_of(L"\\/");
    const auto remote_separator = remote.find_last_of(L"\\/");
    if (local_separator == std::wstring::npos || remote_separator == std::wstring::npos ||
        !SameName(std::wstring_view(local).substr(0, local_separator),
                  std::wstring_view(remote).substr(0, remote_separator))) {
      return false;
    }
    const auto name = std::wstring_view(remote).substr(remote_separator + 1);
    return SameName(name, L"GalateaHost.exe") || SameName(name, L"GalateaHostAdmin.exe");
  }

  bool Forward(const HotkeyPeerCandidate& peer, size_t slot) const {
    DWORD pid = 0;
    DWORD game_pid = 0;
    if (!::GetWindowThreadProcessId(peer.layer, &pid) || pid == ::GetCurrentProcessId() ||
        !::GetWindowThreadProcessId(peer.game, &game_pid) ||
        ProcessCreationTime(game_pid) != peer.game_created) {
      return false;
    }
    win32::UniqueHandle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                             FALSE, pid));
    FILETIME created{}, exited{}, kernel{}, user{};
    if (!process || !SameInstallation(process.get()) || !::GetProcessTimes(
            process.get(), &created, &exited, &kernel, &user)) {
      return false;
    }
    const uint64_t birth = (static_cast<uint64_t>(created.dwHighDateTime) << 32) |
                           created.dwLowDateTime;
    const bool focus = kRoutedHotkeyActions[slot] == HostAction::Focus;
    const auto name = SignalName(pid, birth, slot, focus && peer.native);
    auto signal = security_.OpenEventForSignal(name.c_str());
    if (!signal || ::WaitForSingleObject(process.get(), 0) != WAIT_TIMEOUT) return false;
    if (focus && !peer.native) {
      // The registered key was an explicit foreground request. Windows still
      // decides if the selected host may act on it.
      (void)::AllowSetForegroundWindow(pid);
    }
    return ::SetEvent(signal.get()) != FALSE;
  }

  HostSignalSecurity& security_;
  CaptureWindowIdentity game_;
  RoutedHotkeyBindings bindings_;
  uint64_t host_created_;
  std::array<win32::UniqueHandle, kRoutedHotkeyActions.size()> signals_;
  win32::UniqueHandle return_signal_;
  HWND layer_ = nullptr;
  uintptr_t mode_ = 0;
};

}  // namespace wlp::app
