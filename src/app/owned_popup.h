#pragma once

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cwchar>
#include <filesystem>
#include <string>
#include <string_view>

#include "app/adapter_contract.h"
#include "app/game_catalog.h"
#include "common/win32_raii.h"

namespace wlp::app {

// A platform overlay can live in a separate process and use one extra pixel
// on the right/bottom at high DPI. It still covers the full client. Never
// stretch a small native dialog, unrelated window or desktop menu over a tile.
inline bool FullClientOverlay(RECT owner, RECT overlay) {
  constexpr long long tolerance = 3;
  const auto matches = [](LONG a, LONG b) {
    return std::abs(static_cast<long long>(a) - b) <= tolerance;
  };
  return owner.right > owner.left && owner.bottom > owner.top &&
         overlay.right > overlay.left && overlay.bottom > overlay.top &&
         matches(owner.left, overlay.left) && matches(owner.top, overlay.top) &&
         matches(owner.right, overlay.right) && matches(owner.bottom, overlay.bottom);
}

inline bool PlatformSiblings(const OverlayRule& rule, const std::filesystem::path& game,
                             const std::filesystem::path& overlay) {
  return game.is_absolute() && overlay.is_absolute() && rule.enabled() &&
         ExecutableMatches(game.native(), rule.owner_exe) &&
         ExecutableMatches(overlay.native(), rule.child_exe) &&
         ::_wcsicmp(game.parent_path().c_str(), overlay.parent_path().c_str()) == 0;
}

inline bool DirectChildProcess(DWORD child, DWORD parent) {
  win32::UniqueHandle snapshot(::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
  if (!snapshot || !child || !parent) return false;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  if (!::Process32FirstW(snapshot.get(), &entry)) return false;
  do {
    if (entry.th32ProcessID == child) return entry.th32ParentProcessID == parent;
  } while (::Process32NextW(snapshot.get(), &entry));
  return false;
}

class OwnedPopup {
 public:
  explicit OwnedPopup(OverlayRule rule) : rule_(std::move(rule)) {}
  HWND hwnd() const { return window_; }
  DWORD pid() const { return pid_; }

  void Reset() {
    window_ = nullptr;
    thread_ = pid_ = 0;
    process_.reset();
    retry_at_ = 0;
    rejected_ = nullptr;
  }

  // Discovery never sends a message to the target or changes its window.
  // Expensive process checks run once per popup lifetime, outside the hook.
  bool Refresh(const CaptureWindowIdentity& owner, ULONGLONG now) {
    if (!rule_.enabled()) return false;
    const HWND candidate = Candidate(owner.hwnd);
    if (candidate && candidate == window_ && Live(owner)) return false;
    if (!window_ && !candidate) return false;
    if (!window_ && candidate == rejected_ && now < retry_at_) return false;
    const bool changed = window_ != nullptr;
    Reset();
    if (!candidate) return changed;
    rejected_ = candidate;
    retry_at_ = now + 300;
    DWORD pid = 0;
    const DWORD thread = ::GetWindowThreadProcessId(candidate, &pid);
    if (!thread || !pid || pid == owner.pid || !Shape(owner.hwnd, candidate) ||
        !owner.Matches()) return changed;
    win32::UniqueHandle game(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, owner.pid));
    win32::UniqueHandle child(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                                           FALSE, pid));
    if (!game || !child || !PlatformSiblings(rule_, ProcessImage(game.get()), ProcessImage(child.get())) ||
        ProcessCreationTime(pid) < owner.created || !DirectChildProcess(pid, owner.pid)) {
      retry_at_ = now + 2000;
      return changed;
    }
    window_ = candidate;
    thread_ = thread;
    pid_ = pid;
    process_ = std::move(child);
    if (Candidate(owner.hwnd) != candidate || !Live(owner)) {
      Reset();
      return changed;
    }
    return true;
  }

  bool FitsFrame(const CaptureWindowIdentity& owner, SIZE size) const {
    if (!window_ || Candidate(owner.hwnd) != window_ || !Live(owner)) return false;
    RECT bounds{};
    return ::GetWindowRect(window_, &bounds) && size.cx > 0 && size.cy > 0 &&
           size.cx == bounds.right - bounds.left && size.cy == bounds.bottom - bounds.top;
  }

 private:
  static HWND Candidate(HWND owner) {
    if (!owner) return nullptr;
    HWND popup = ::GetLastActivePopup(owner);
    if (!popup || popup == owner || !::IsWindowVisible(popup)) {
      // SW_SHOWNOACTIVATE does not necessarily change GetLastActivePopup.
      popup = ::GetWindow(owner, GW_ENABLEDPOPUP);
    }
    if (!popup || popup == owner || ::GetWindow(popup, GW_OWNER) != owner ||
        !::IsWindowVisible(popup)) return nullptr;
    return popup;
  }

  bool Shape(HWND owner, HWND window) const {
    wchar_t name[96]{};
    if (!::GetClassNameW(window, name, static_cast<int>(std::size(name))) || !rule_.accepts(name) ||
        ::IsIconic(window) || ::GetWindow(window, GW_OWNER) != owner ||
        ::GetAncestor(window, GA_ROOTOWNER) != owner || ::GetAncestor(window, GA_ROOT) != window)
      return false;
    WINDOWINFO parent{sizeof(parent)}, overlay{sizeof(overlay)};
    if (!::GetWindowInfo(owner, &parent) || !::GetWindowInfo(window, &overlay)) return false;
    constexpr DWORD flags = WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    return (overlay.dwStyle & (WS_VISIBLE | WS_POPUP | WS_CHILD)) == (WS_VISIBLE | WS_POPUP) &&
           (overlay.dwExStyle & flags) == flags &&
           ::EqualRect(&overlay.rcClient, &overlay.rcWindow) &&
           FullClientOverlay(parent.rcClient, overlay.rcClient);
  }

  bool Live(const CaptureWindowIdentity& owner) const {
    DWORD current = 0;
    return process_ && ::WaitForSingleObject(process_.get(), 0) == WAIT_TIMEOUT &&
           ::GetWindowThreadProcessId(window_, &current) == thread_ && current == pid_ &&
           owner.Exists() && Shape(owner.hwnd, window_);
  }

  const OverlayRule rule_;
  HWND window_ = nullptr;
  HWND rejected_ = nullptr;
  DWORD thread_ = 0;
  DWORD pid_ = 0;
  win32::UniqueHandle process_;
  ULONGLONG retry_at_ = 0;
};

}  // namespace wlp::app
