#pragma once

#include <windows.h>
#include <dwmapi.h>
#include <shellscalingapi.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "common/error.h"
#include "common/win32_raii.h"
#include "common/win32_util.h"
#include "interaction/cursor_alignment.h"

namespace wlp::app {

inline std::filesystem::path ProcessImage(HANDLE process) {
  std::wstring path(32768, L'\0');
  DWORD size = static_cast<DWORD>(path.size());
  if (!process || !::QueryFullProcessImageNameW(process, 0, path.data(), &size)) return {};
  path.resize(size);
  return std::filesystem::path(path);
}

inline uint64_t ProcessCreationTime(DWORD pid) {
  win32::UniqueHandle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  FILETIME created{}, exited{}, kernel{}, user{};
  if (!process || !::GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) {
    return 0;
  }
  return (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
}

struct CaptureWindowIdentity {
  HWND hwnd = nullptr;
  DWORD pid = 0;
  uint64_t created = 0;

  bool Exists() const {
    DWORD current = 0;
    return hwnd && ::GetWindowThreadProcessId(hwnd, &current) != 0 && current == pid;
  }

  bool Matches() const {
    return Exists() && created != 0 && ProcessCreationTime(pid) == created;
  }

  std::wstring LockName() const {
    return L"Local\\WlpCaptureTargetV2_" + std::to_wstring(reinterpret_cast<uintptr_t>(hwnd)) +
           L"_" + std::to_wstring(pid);
  }

  std::filesystem::path StatePath(std::wstring_view stem) const {
    return std::filesystem::path(win32::GetLocalAppDataPath()) / L"managed" /
           (std::wstring(stem) + L"-" + std::to_wstring(pid) + L"-" +
            std::to_wstring(created) + L"-" +
            std::to_wstring(reinterpret_cast<uintptr_t>(hwnd)) + L".txt");
  }
};

inline bool SetWindowBits(HWND hwnd, int index, LONG_PTR value) {
  if (::GetWindowLongPtrW(hwnd, index) == value) return true;
  ::SetLastError(ERROR_SUCCESS);
  return ::SetWindowLongPtrW(hwnd, index, value) != 0 || ::GetLastError() == ERROR_SUCCESS;
}

inline bool SetPresentationStyle(HWND hwnd, LONG_PTR style) {
  // Only the show/hide operation changes visibility. Writing WS_VISIBLE as
  // part of a frame change can suppress the shell's taskbar notification.
  const LONG_PTR visible = ::GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE;
  return SetWindowBits(hwnd, GWL_STYLE, (style & ~static_cast<LONG_PTR>(WS_VISIBLE)) | visible);
}

inline bool MoveWithoutActivation(HWND hwnd, const RECT& rect, HWND order, UINT flags) {
  return ::SetWindowPos(hwnd, order, rect.left, rect.top,
                        rect.right - rect.left, rect.bottom - rect.top,
                        SWP_ASYNCWINDOWPOS | SWP_NOACTIVATE | SWP_NOOWNERZORDER |
                            SWP_NOSENDCHANGING | flags) != FALSE;
}

inline bool TaskbarStyleChanged(LONG_PTR old_style, LONG_PTR new_style) {
  return ((old_style ^ new_style) & (WS_EX_TOOLWINDOW | WS_EX_APPWINDOW)) != 0;
}

inline void HideWithoutActivation(HWND hwnd) {
  // Use the same input-queue ordering as the subsequent SetWindowPos(SHOW).
  // ShowWindowAsync would queue a hide after a same-queue synchronous move.
  (void)::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                       SWP_ASYNCWINDOWPOS | SWP_NOACTIVATE | SWP_HIDEWINDOW |
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER);
}

inline void ShowWithoutWaiting(HWND hwnd, int command) {
  if (::GetWindowThreadProcessId(hwnd, nullptr) == ::GetCurrentThreadId()) {
    ::ShowWindow(hwnd, command);
  } else {
    ::ShowWindowAsync(hwnd, command);
  }
}

inline SIZE RectSize(const RECT& rect) {
  return {rect.right - rect.left, rect.bottom - rect.top};
}

inline bool SameSize(SIZE lhs, SIZE rhs) {
  return lhs.cx == rhs.cx && lhs.cy == rhs.cy;
}

inline bool HasSize(SIZE size) {
  return size.cx > 0 && size.cy > 0;
}

struct WindowSnapshot {
  LONG_PTR style = 0;
  LONG_PTR exstyle = 0;
  RECT rect{};
  SIZE client{};
  WINDOWPLACEMENT placement{sizeof(WINDOWPLACEMENT), 0, 0, {}, {}, {}};

  bool Read(HWND hwnd) {
    style = ::GetWindowLongPtrW(hwnd, GWL_STYLE);
    exstyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    // The host's DPI-aware thread obtains physical screen rectangles here.
    WINDOWINFO window{sizeof(window)};
    if (::GetWindowInfo(hwnd, &window)) client = RectSize(window.rcClient);
    return ::GetWindowRect(hwnd, &rect) && ::GetWindowPlacement(hwnd, &placement) &&
           !::IsRectEmpty(&rect) && (style & WS_CHILD) == 0;
  }

  bool visible() const { return (style & WS_VISIBLE) != 0; }
  bool iconic() const { return (style & WS_MINIMIZE) != 0; }

  bool Restore(HWND hwnd) const {
    // A minimized window's normal placement is still in workspace coordinates.
    // Restore that placement so a later taskbar restore uses the right monitor.
    if (iconic() || (style & WS_MAXIMIZE) != 0) {
      WINDOWPLACEMENT placement_without_activation = placement;
      placement_without_activation.showCmd = visible() ? SW_SHOWNOACTIVATE : SW_HIDE;
      (void)::SetWindowPlacement(hwnd, &placement_without_activation);
    }
    const LONG_PTR style_bits = style & ~static_cast<LONG_PTR>(WS_MINIMIZE);
    const LONG_PTR current_exstyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const HWND order = (exstyle & WS_EX_TOPMOST) ? HWND_TOPMOST : HWND_NOTOPMOST;
    const UINT ordering = ((current_exstyle ^ exstyle) & WS_EX_TOPMOST) ? 0 : SWP_NOZORDER;
    if (TaskbarStyleChanged(current_exstyle, exstyle)) HideWithoutActivation(hwnd);
    if (!SetPresentationStyle(hwnd, style_bits) ||
        !SetWindowBits(hwnd, GWL_EXSTYLE, exstyle)) {
      return false;
    }
    const UINT visibility = visible() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW;
    bool moved = true;
    if (!iconic()) {
      moved = MoveWithoutActivation(hwnd, rect, order,
                                    ordering | visibility | SWP_FRAMECHANGED);
    } else {
      moved = MoveWithoutActivation(hwnd, rect, order,
                                    ordering | SWP_NOMOVE | SWP_NOSIZE | SWP_FRAMECHANGED);
      ShowWithoutWaiting(hwnd, SW_SHOWMINNOACTIVE);
      if (!visible()) HideWithoutActivation(hwnd);
    }
    return moved;
  }

  bool RestoreAndVerify(HWND hwnd) const {
    const auto restored = [&] {
      if (!::IsWindow(hwnd)) return true;
      RECT actual{};
      return ::GetWindowLongPtrW(hwnd, GWL_STYLE) == style &&
             ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) == exstyle &&
             (iconic() || (::GetWindowRect(hwnd, &actual) && ::EqualRect(&actual, &rect)));
    };
    if (restored()) return true;
    if (::IsHungAppWindow(hwnd) || !Restore(hwnd)) return false;
    const auto deadline = ::GetTickCount64() + 350;
    do {
      if (restored()) return true;
      ::Sleep(10);
    } while (::GetTickCount64() < deadline);
    return restored();
  }
};

inline bool SaveWindowSnapshot(const std::filesystem::path& path, const WindowSnapshot& state) {
  std::error_code error;
  std::filesystem::create_directories(path.parent_path(), error);
  const auto pending = path.wstring() + L".tmp";
  std::ofstream out(pending, std::ios::trunc);
  const auto& position = state.placement;
  out << state.style << ' ' << state.exstyle << '\n'
      << state.rect.left << ' ' << state.rect.top << ' ' << state.rect.right << ' '
      << state.rect.bottom << '\n'
      << position.flags << ' ' << position.showCmd << '\n'
      << position.ptMinPosition.x << ' ' << position.ptMinPosition.y << ' '
      << position.ptMaxPosition.x << ' ' << position.ptMaxPosition.y << '\n'
      << position.rcNormalPosition.left << ' ' << position.rcNormalPosition.top << ' '
      << position.rcNormalPosition.right << ' ' << position.rcNormalPosition.bottom << '\n'
      << state.client.cx << ' ' << state.client.cy << '\n';
  out.close();
  if (out && ::MoveFileExW(pending.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
    return true;
  }
  std::filesystem::remove(pending, error);
  return false;
}

inline bool LoadWindowSnapshot(const std::filesystem::path& path, WindowSnapshot* state) {
  std::ifstream in(path);
  auto& position = state->placement;
  const bool valid = static_cast<bool>(in >> state->style >> state->exstyle >>
                           state->rect.left >> state->rect.top >>
                           state->rect.right >> state->rect.bottom >>
                           position.flags >> position.showCmd >>
                           position.ptMinPosition.x >> position.ptMinPosition.y >>
                           position.ptMaxPosition.x >> position.ptMaxPosition.y >>
                           position.rcNormalPosition.left >> position.rcNormalPosition.top >>
                           position.rcNormalPosition.right >> position.rcNormalPosition.bottom) &&
                     !::IsRectEmpty(&state->rect) && (state->style & WS_CHILD) == 0;
  if (valid) in >> state->client.cx >> state->client.cy;
  return valid;
}

inline RECT NormalScreenRect(HWND hwnd, const WindowSnapshot& state) {
  if (!state.iconic()) return state.rect;
  RECT rect = state.placement.rcNormalPosition;
  if ((state.exstyle & WS_EX_TOOLWINDOW) == 0) {
    MONITORINFO info{sizeof(info), {}, {}, 0};
    if (::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &info)) {
      ::OffsetRect(&rect, info.rcWork.left - info.rcMonitor.left,
                   info.rcWork.top - info.rcMonitor.top);
    }
  }
  return rect;
}

inline bool OnScreen(const RECT& rect) {
  RECT visible{};
  MONITORINFO monitor{sizeof(monitor), {}, {}, 0};
  return ::GetMonitorInfoW(::MonitorFromRect(&rect, MONITOR_DEFAULTTONULL), &monitor) &&
         ::IntersectRect(&visible, &monitor.rcMonitor, &rect) &&
         (visible.right - visible.left) >= std::min<LONG>(48, rect.right - rect.left) &&
         (visible.bottom - visible.top) >= std::min<LONG>(48, rect.bottom - rect.top);
}

struct GamePresentation {
  bool park_window = false;
  bool hide_taskbar = false;
  bool borderless = false;
  bool fullscreen = false;
  int32_t monitor_index = -1;
  std::wstring monitor_id;
  int32_t park_margin = 0;
};

// Geometric helper matching MonitorFromRect(MONITOR_DEFAULTTONEAREST):
// picks the monitor with the largest intersection area, or nearest edge distance.
inline size_t NearestMonitorIndex(const std::vector<win32::MonitorInfo>& monitors,
                                  const RECT& rect) {
  size_t best = 0;
  int64_t best_area = -1;
  uint64_t best_dist2 = UINT64_MAX;
  for (size_t i = 0; i < monitors.size(); ++i) {
    const RECT& m = monitors[i].rect;
    const int64_t ix = std::max<int64_t>(0, std::min<int64_t>(rect.right, m.right) -
                                                std::max<int64_t>(rect.left, m.left));
    const int64_t iy = std::max<int64_t>(0, std::min<int64_t>(rect.bottom, m.bottom) -
                                                std::max<int64_t>(rect.top, m.top));
    const int64_t area = ix * iy;
    if (area > 0) {
      if (area > best_area) {
        best_area = area;
        best = i;
      }
      continue;
    }
    if (best_area > 0) continue;
    const int64_t dx = rect.right <= m.left  ? static_cast<int64_t>(m.left) - rect.right
                       : rect.left >= m.right ? static_cast<int64_t>(rect.left) - m.right
                                              : 0;
    const int64_t dy = rect.bottom <= m.top   ? static_cast<int64_t>(m.top) - rect.bottom
                       : rect.top >= m.bottom ? static_cast<int64_t>(rect.top) - m.bottom
                                              : 0;
    const uint64_t d2 = static_cast<uint64_t>(dx * dx) + static_cast<uint64_t>(dy * dy);
    if (d2 < best_dist2) {
      best_dist2 = d2;
      best = i;
    }
  }
  return best;
}

// Selects an offscreen parking origin anchored to the canvas monitor so cursor
// alignment stays on the same HMONITOR/DPI without spilling onto sibling displays.
inline POINT ChooseParkOriginForMonitor(const std::vector<win32::MonitorInfo>& monitors,
                                        size_t target_index, SIZE outer, LONG margin) {
  const auto bottom_right = [margin](const RECT& m) -> POINT {
    return {m.right - margin + (margin == 0 ? 32 : 0), m.bottom - margin};
  };
  if (monitors.empty() || target_index >= monitors.size()) {
    return {0, 0};
  }
  const RECT target = monitors[target_index].rect;
  const LONG gap = margin == 0 ? 32 : 0;
  const LONG w = std::max<LONG>(1, outer.cx);
  const LONG h = std::max<LONG>(1, outer.cy);
  const POINT candidates[] = {
      bottom_right(target),                                     // bottom-right corner (single-monitor default)
      {target.left, target.bottom - margin + gap},              // below target, left-aligned
      {target.right - w, target.bottom - margin + gap},         // below target, right-aligned
      {target.left, target.top - h + margin - gap},             // above target, left-aligned
      {target.left - w + margin - gap, target.top},             // left of target, top-aligned
      {target.right - margin + gap, target.top},                // right of target, top-aligned
  };
  auto intrudes_other = [&](const RECT& rect) {
    for (size_t i = 0; i < monitors.size(); ++i) {
      if (i == target_index) continue;
      RECT overlap{};
      if (::IntersectRect(&overlap, &rect, &monitors[i].rect) != FALSE) return true;
    }
    return false;
  };
  for (const POINT candidate : candidates) {
    const RECT rect{candidate.x, candidate.y, candidate.x + w, candidate.y + h};
    if (!intrudes_other(rect) && NearestMonitorIndex(monitors, rect) == target_index) {
      return candidate;
    }
  }
  // If target monitor is boxed in on all 4 sides, fall back to rightmost monitor.
  const auto rightmost = std::max_element(monitors.begin(), monitors.end(),
                                          [](const auto& lhs, const auto& rhs) {
    return lhs.rect.right < rhs.rect.right ||
           (lhs.rect.right == rhs.rect.right && lhs.rect.bottom < rhs.rect.bottom);
  });
  return bottom_right(rightmost->rect);
}

// A DPI-virtualized target rounds an asynchronous SetWindowPos through
// its logical grid. At 200% the last pixel (2879) can become 1440 logical
// pixels and come back as 2880, fully off screen. Select a representable
// origin toward the monitor interior without changing the capture size.
inline LONG ParkAxis(LONG start, LONG end, LONG margin, UINT physical_dpi, UINT target_dpi) {
  const LONG requested = end - margin;
  if (margin <= 0 || physical_dpi <= target_dpi || !target_dpi) return requested;
  const LONG distance = requested - start;
  if (distance < 0) return requested;
  const int src = static_cast<int>(physical_dpi);
  const int dst = static_cast<int>(target_dpi);
  const int units = ::MulDiv(distance, dst, src);
  const int rounded = ::MulDiv(units, src, dst);
  const int aligned = rounded > distance ? ::MulDiv(units - 1, src, dst) : rounded;
  return aligned < 0 ? requested : start + aligned;
}

inline POINT ParkOrigin(HWND window, RECT monitor, LONG margin) {
  const POINT corner{monitor.right - 1, monitor.bottom - 1};
  POINT origin{monitor.right - margin + (margin == 0 ? 32 : 0), monitor.bottom - margin};
  if (margin <= 0 || ::GetAwarenessFromDpiAwarenessContext(
          ::GetWindowDpiAwarenessContext(window)) == DPI_AWARENESS_PER_MONITOR_AWARE) return origin;
  UINT x_dpi{}, y_dpi{};
  const auto display = ::MonitorFromPoint(corner, MONITOR_DEFAULTTONULL);
  if (!display || FAILED(::GetDpiForMonitor(display, MDT_EFFECTIVE_DPI, &x_dpi, &y_dpi))) return origin;
  const UINT target_dpi = ::GetDpiForWindow(window);
  return {ParkAxis(monitor.left, monitor.right, margin, x_dpi, target_dpi),
          ParkAxis(monitor.top, monitor.bottom, margin, y_dpi, target_dpi)};
}

enum class CapturePlacement { Unavailable, Ready, Displaced, Minimized };
enum class PlacementAction { None, Repair, ReportMismatch };

class StartupPlacement {
 public:
  void Begin(ULONGLONG now) {
    if (begun_) return;
    begun_ = true;
    deadline_ = now + 15000;
  }
  void Cancel() {
    begun_ = true;
    deadline_ = 0;
  }
  bool Allows(ULONGLONG now) const { return now < deadline_; }

 private:
  bool begun_ = false;
  ULONGLONG deadline_ = 0;
};

// Allow the async move and any DPI/engine resize to settle before another
// write. A short visit to the right size cannot replenish the repair budget.
class PlacementGuard {
 public:
  PlacementAction Observe(CapturePlacement state, ULONGLONG now) {
    if (state == CapturePlacement::Ready || state == CapturePlacement::Unavailable) {
      last_problem_ = CapturePlacement::Unavailable;
      mismatch_since_ = 0;
      if (state == CapturePlacement::Unavailable) {
        ready_since_ = 0;
      } else if (ready_since_ == 0) {
        ready_since_ = now;
      } else {
        if (now - ready_since_ >= 500) tried_restore_ = false;
        if (now - ready_since_ >= 3500) {
          Reset();
          ready_since_ = now;
        }
      }
      return PlacementAction::None;
    }
    ready_since_ = 0;
    if (last_problem_ != state) {
      last_problem_ = state;
      mismatch_since_ = now;
    }
    if (now - mismatch_since_ < 250 || now < next_attempt_) return PlacementAction::None;
    // Win+D has a restore attempt of its own, even after the resize budget
    // has been spent. Keep it spent until the window is stably visible.
    const bool minimized = state == CapturePlacement::Minimized;
    if (minimized ? !tried_restore_ : attempts_ < 2) {
      if (minimized) tried_restore_ = true;
      else ++attempts_;
      next_attempt_ = now + 500;
      mismatch_since_ = now;
      return PlacementAction::Repair;
    }
    if (!reported_) {
      reported_ = true;
      next_recovery_ = now + 5000;
      return PlacementAction::ReportMismatch;
    }
    // After reporting a mismatch, allow bounded slow self-heal retries (e.g.
    // after a transient mixed-DPI resize settles) without blocking Win+D restores.
    if (!minimized && recovery_retries_ < 2 && now >= next_recovery_) {
      ++recovery_retries_;
      next_recovery_ = now + 5000;
      next_attempt_ = now + 500;
      mismatch_since_ = now;
      return PlacementAction::Repair;
    }
    return PlacementAction::None;
  }

  void Reset() { *this = {}; }

 private:
  ULONGLONG ready_since_ = 0;
  ULONGLONG mismatch_since_ = 0;
  ULONGLONG next_attempt_ = 0;
  ULONGLONG next_recovery_ = 0;
  CapturePlacement last_problem_ = CapturePlacement::Unavailable;
  unsigned attempts_ = 0;
  unsigned recovery_retries_ = 0;
  bool tried_restore_ = false;
  bool reported_ = false;
};

enum class CursorSetup { Ready, Waiting, Unsupported, Failed };

class GameWindow {
 public:
  GameWindow(CaptureWindowIdentity target, GamePresentation presentation, WindowSnapshot original)
      : target_(target), presentation_(presentation), original_(original),
        use_rect_(NormalScreenRect(target.hwnd, original)), windowed_client_(original.client) {
    if (!HasSize(windowed_client_)) {
      const SIZE frame = OuterSizeForClient(target.hwnd, {}, original.style, original.exstyle);
      const SIZE outer = RectSize(use_rect_);
      windowed_client_ = {outer.cx - frame.cx, outer.cy - frame.cy};
    }
  }

  void UsePosition(const RECT& saved) {
    if (OnScreen(saved)) {
      const LONG width = use_rect_.right - use_rect_.left;
      const LONG height = use_rect_.bottom - use_rect_.top;
      use_rect_ = RECT{saved.left, saved.top, saved.left + width, saved.top + height};
    }
  }

  RECT user_rect() const { return use_rect_; }
  bool parked() const { return presentation_.park_window; }
  POINT parking_origin() const { return capture_origin_; }
  SIZE capture_client() const { return capture_client_; }

  const CaptureWindowIdentity& identity() const { return target_; }
  const WindowSnapshot& original() const { return original_; }
  bool fullscreen() const { return presentation_.fullscreen; }

  // Never change a user's existing layered window or a window that has not
  // yet reached its safe parking rectangle. Treat the live capability probe
  // as mandatory, including on Windows builds that ignore layered styles.
  CursorSetup EnableCursorAlignment() {
    namespace input = wlp::interaction::detail;
    if (!parked() || !target_.Matches() || (original_.exstyle & WS_EX_LAYERED) ||
        ::GetAwarenessFromDpiAwarenessContext(::GetWindowDpiAwarenessContext(target_.hwnd)) !=
            DPI_AWARENESS_PER_MONITOR_AWARE)
      return CursorSetup::Unsupported;
    const HWND hwnd = target_.hwnd;
    if (cursor_alignment_ && input::InvisibleCapture(hwnd)) return CursorSetup::Ready;
    cursor_alignment_ = false;
    // A valid first frame can arrive before the game's activation and
    // asynchronous placement messages settle. Never move a foreground source.
    if (ReadCapturePlacement(false) != CapturePlacement::Ready || ::GetForegroundWindow() == hwnd)
      return CursorSetup::Waiting;
    const LONG_PTR previous = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if (previous & (WS_EX_LAYERED | WS_EX_LAYOUTRTL)) return CursorSetup::Unsupported;
    if (!(previous & WS_EX_NOACTIVATE) || (previous & WS_EX_TOPMOST)) return CursorSetup::Waiting;
    if (!SetWindowBits(hwnd, GWL_EXSTYLE, previous | input::kInvisibleCaptureBits))
      return CursorSetup::Failed;
    if (!::SetLayeredWindowAttributes(hwnd, 0, 0, LWA_ALPHA) || !input::InvisibleCapture(hwnd) ||
        FAILED(::DwmFlush()) || !input::InvisibleCapture(hwnd)) {
      (void)SetWindowBits(hwnd, GWL_EXSTYLE, previous);
      return CursorSetup::Failed;
    }
    cursor_alignment_ = true;
    return CursorSetup::Ready;
  }

  bool RememberCurrentPosition() {
    RECT actual{};
    if (!presentation_.fullscreen && !::IsIconic(target_.hwnd) &&
        ::GetWindowRect(target_.hwnd, &actual) && OnScreen(actual)) {
      UsePosition(actual);
      return true;
    }
    return false;
  }

  // Refresh independently of a write. Explorer may rebind without a display
  // change, or change display geometry while a game is in native mode.
  bool RefreshCapturePlacement() {
    if (!parked()) return false;
    SIZE client = windowed_client_;
    const auto monitors = win32::EnumerateMonitors();
    int32_t target_idx =
        win32::FindMonitorIndex(monitors, presentation_.monitor_index, presentation_.monitor_id);
    if (target_idx < 0 && !monitors.empty()) {
      target_idx = win32::FindMonitorIndex(monitors, -1, {});
    }
    if (presentation_.fullscreen && target_idx >= 0 &&
        static_cast<size_t>(target_idx) < monitors.size()) {
      client = RectSize(monitors[static_cast<size_t>(target_idx)].rect);
    }
    const LONG overlap = std::clamp<LONG>(presentation_.park_margin, 0,
                                          std::max<LONG>(0, std::min(client.cx, client.cy) - 1));
    POINT origin{};
    if (target_idx >= 0 && static_cast<size_t>(target_idx) < monitors.size()) {
      LONG_PTR style = original_.style & ~static_cast<LONG_PTR>(WS_MINIMIZE | WS_MAXIMIZE);
      LONG_PTR exstyle =
          (original_.exstyle | WS_EX_NOACTIVATE) & ~static_cast<LONG_PTR>(WS_EX_TOPMOST);
      if (presentation_.borderless || presentation_.fullscreen) MakeBorderless(style, exstyle);
      if (presentation_.hide_taskbar) exstyle = (exstyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
      const SIZE outer = OuterSizeForClient(target_.hwnd, client, style, exstyle);
      const RECT& target_rect = monitors[static_cast<size_t>(target_idx)].rect;
      origin = ChooseParkOriginForMonitor(monitors, static_cast<size_t>(target_idx),
                                          HasSize(outer) ? outer : client, overlap);
      // Apply non-PM-aware DPI logical-grid alignment when anchored to bottom/right edges.
      if (overlap > 0 && ::GetAwarenessFromDpiAwarenessContext(
                             ::GetWindowDpiAwarenessContext(target_.hwnd)) !=
                             DPI_AWARENESS_PER_MONITOR_AWARE) {
        UINT x_dpi{}, y_dpi{};
        const POINT corner{target_rect.right - 1, target_rect.bottom - 1};
        const auto display = ::MonitorFromPoint(corner, MONITOR_DEFAULTTONULL);
        if (display && SUCCEEDED(::GetDpiForMonitor(display, MDT_EFFECTIVE_DPI, &x_dpi, &y_dpi))) {
          const UINT target_dpi = ::GetDpiForWindow(target_.hwnd);
          if (origin.x == target_rect.right - overlap) {
            origin.x = ParkAxis(target_rect.left, target_rect.right, overlap, x_dpi, target_dpi);
          }
          if (origin.y == target_rect.bottom - overlap) {
            origin.y = ParkAxis(target_rect.top, target_rect.bottom, overlap, y_dpi, target_dpi);
          }
        }
      }
    } else {
      RECT fallback{};
      fallback.left = ::GetSystemMetrics(SM_XVIRTUALSCREEN);
      fallback.top = ::GetSystemMetrics(SM_YVIRTUALSCREEN);
      fallback.right = fallback.left + ::GetSystemMetrics(SM_CXVIRTUALSCREEN);
      fallback.bottom = fallback.top + ::GetSystemMetrics(SM_CYVIRTUALSCREEN);
      origin = ParkOrigin(target_.hwnd, fallback, overlap);
    }
    const bool changed = !SameSize(capture_client_, client) ||
                         capture_origin_.x != origin.x || capture_origin_.y != origin.y;
    capture_client_ = client;
    capture_origin_ = origin;
    return changed;
  }

  bool ApplyCapture() {
    if (!target_.Exists()) return false;
    if (!parked()) return true;
    if (!HasSize(capture_client_)) (void)RefreshCapturePlacement();
    if (!HasSize(capture_client_)) return false;
    HWND hwnd = target_.hwnd;
    // Display changes and Explorer recovery can occur during a drag.
    // Keep a previously verified zero alpha until parking has completed.
    cursor_alignment_ = cursor_alignment_ && wlp::interaction::detail::InvisibleCapture(hwnd);
    LONG_PTR style = original_.style & ~static_cast<LONG_PTR>(WS_MINIMIZE | WS_MAXIMIZE);
    LONG_PTR exstyle = (original_.exstyle | WS_EX_NOACTIVATE) & ~static_cast<LONG_PTR>(WS_EX_TOPMOST);
    if (cursor_alignment_) exstyle |= wlp::interaction::detail::kInvisibleCaptureBits;
    if (presentation_.borderless || presentation_.fullscreen) MakeBorderless(style, exstyle);
    if (presentation_.hide_taskbar) exstyle = (exstyle | WS_EX_TOOLWINDOW) & ~WS_EX_APPWINDOW;
    const SIZE outer = OuterSizeForClient(hwnd, capture_client_, style, exstyle);
    if (!HasSize(outer)) return false;
    const RECT rect{capture_origin_.x, capture_origin_.y,
                    capture_origin_.x + outer.cx, capture_origin_.y + outer.cy};
    // Returning an active game hides its old onscreen rectangle before the
    // same target queue moves and re-shows it without activation.
    if (::GetAncestor(::GetForegroundWindow(), GA_ROOT) == hwnd ||
        TaskbarStyleChanged(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE), exstyle)) {
      HideWithoutActivation(hwnd);
    }
    if (::IsIconic(hwnd)) ShowWithoutWaiting(hwnd, SW_SHOWNOACTIVATE);
    return SetPresentationStyle(hwnd, style) &&
           SetWindowBits(hwnd, GWL_EXSTYLE, exstyle) &&
           MoveWithoutActivation(hwnd, rect, HWND_BOTTOM,
                                 SWP_SHOWWINDOW | SWP_FRAMECHANGED);
  }

  CapturePlacement ReadCapturePlacement(bool allow_translation = true) const {
    if (!target_.Exists()) return CapturePlacement::Unavailable;
    if (::IsIconic(target_.hwnd)) {
      return parked() ? CapturePlacement::Minimized : CapturePlacement::Unavailable;
    }
    if (!::IsWindowVisible(target_.hwnd)) return CapturePlacement::Unavailable;
    if (!parked()) return CapturePlacement::Ready;
    WINDOWINFO window{sizeof(window)};
    if (!::GetWindowInfo(target_.hwnd, &window)) return CapturePlacement::Unavailable;
    if (allow_translation && cursor_alignment_ &&
        wlp::interaction::detail::InvisibleCapture(target_.hwnd) &&
        SameSize(RectSize(window.rcClient), capture_client_)) return CapturePlacement::Ready;
    return window.rcWindow.left == capture_origin_.x && window.rcWindow.top == capture_origin_.y &&
                   SameSize(RectSize(window.rcClient), capture_client_)
               ? CapturePlacement::Ready
               : CapturePlacement::Displaced;
  }

  bool NeedsParking() const {
    const auto state = ReadCapturePlacement();
    return state == CapturePlacement::Displaced || state == CapturePlacement::Minimized;
  }
  bool CaptureReady() const { return ReadCapturePlacement() == CapturePlacement::Ready; }

  bool SafeToFinishTakeover() const {
    const HWND hwnd = target_.hwnd;
    if (!parked() || !::IsWindowEnabled(hwnd) || ::IsHungAppWindow(hwnd) ||
        (::GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) == 0 ||
        ::GetLastActivePopup(hwnd) != hwnd) return false;
    GUITHREADINFO state{sizeof(state)};
    if (!::GetGUIThreadInfo(0, &state) || state.hwndActive != hwnd || state.hwndCapture ||
        (state.flags & (GUI_INMOVESIZE | GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE))) {
      return false;
    }
    for (int button : {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2}) {
      if ((::GetAsyncKeyState(button) & 0x8000) != 0) return false;
    }
    return true;
  }

  bool ApplyNative(bool correct_size = false) {
    if (!target_.Exists()) return false;
    if (!correct_size) verify_native_origin_ = cursor_alignment_;
    cursor_alignment_ = false;
    HWND hwnd = target_.hwnd;
    RECT rect = use_rect_;
    if (!OnScreen(rect)) {
      const auto monitor = win32::PickMonitor(presentation_.monitor_index, presentation_.monitor_id,
                                              /*fallback_to_primary=*/true);
      if (monitor.ok()) {
        ::OffsetRect(&rect, monitor.value().work.left + 32 - rect.left,
                     monitor.value().work.top + 32 - rect.top);
      }
    }
    if (::IsIconic(hwnd)) ShowWithoutWaiting(hwnd, SW_SHOWNOACTIVATE);
    LONG_PTR style = original_.style & ~static_cast<LONG_PTR>(WS_MINIMIZE);
    LONG_PTR exstyle = original_.exstyle &
                       ~static_cast<LONG_PTR>(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TOPMOST);
    if ((original_.exstyle & WS_EX_TOOLWINDOW) || ::GetWindow(hwnd, GW_OWNER)) {
      exstyle |= WS_EX_APPWINDOW;
    }
    native_client_ = windowed_client_;
    if (presentation_.fullscreen) {
      const auto monitor = win32::PickMonitor(presentation_.monitor_index, presentation_.monitor_id,
                                              /*fallback_to_primary=*/true);
      if (monitor.ok()) {
        style &= ~static_cast<LONG_PTR>(WS_MAXIMIZE);
        MakeBorderless(style, exstyle);
        exstyle |= WS_EX_APPWINDOW;
        const RECT& bounds = monitor.value().rect;
        native_client_ = RectSize(bounds);
        rect = bounds;
      }
    }
    if ((presentation_.fullscreen || correct_size) && HasSize(native_client_)) {
      const SIZE outer = OuterSizeForClient(hwnd, native_client_, style, exstyle);
      rect.right = rect.left + outer.cx;
      rect.bottom = rect.top + outer.cy;
    }
    const LONG_PTR current_exstyle = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    const bool ordered = (current_exstyle & WS_EX_TOPMOST) != 0;
    if (TaskbarStyleChanged(current_exstyle, exstyle)) HideWithoutActivation(hwnd);
    native_rect_ = rect;
    return SetPresentationStyle(hwnd, style) &&
           SetWindowBits(hwnd, GWL_EXSTYLE, exstyle) &&
           MoveWithoutActivation(hwnd, rect, HWND_NOTOPMOST,
                                 SWP_SHOWWINDOW | SWP_FRAMECHANGED | (ordered ? 0 : SWP_NOZORDER));
  }

  bool NativeReady() const {
    WINDOWINFO window{sizeof(window)};
    return ReadVisibleNative(window) && MatchesNative(window);
  }

  bool NativeNeedsSizeCorrection() const {
    WINDOWINFO window{sizeof(window)};
    return ReadVisibleNative(window) && !MatchesNative(window);
  }

 private:
  bool ReadVisibleNative(WINDOWINFO& window) const {
    return target_.Exists() && ::IsWindowVisible(target_.hwnd) && !::IsIconic(target_.hwnd) &&
           ::GetWindowInfo(target_.hwnd, &window) && OnScreen(window.rcWindow) &&
           (window.dwExStyle & (WS_EX_NOACTIVATE | WS_EX_TOPMOST)) == 0;
  }

  bool MatchesNative(const WINDOWINFO& window) const {
    return SameSize(RectSize(window.rcClient), native_client_) &&
           (!(presentation_.fullscreen || verify_native_origin_) ||
            (window.rcWindow.left == native_rect_.left && window.rcWindow.top == native_rect_.top));
  }

  static void MakeBorderless(LONG_PTR& style, LONG_PTR& exstyle) {
    style &= ~static_cast<LONG_PTR>(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU |
                                   WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
    style |= WS_POPUP;
    exstyle &= ~static_cast<LONG_PTR>(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE |
                                     WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
  }

  static SIZE OuterSizeForClient(HWND hwnd, SIZE client, LONG_PTR style, LONG_PTR exstyle) {
    WINDOWINFO current{sizeof(current)};
    if (!::IsIconic(hwnd) && ::GetWindowInfo(hwnd, &current) &&
        ((current.dwStyle ^ static_cast<DWORD>(style)) & ~WS_VISIBLE) == 0 &&
        current.dwExStyle == static_cast<DWORD>(exstyle) && HasSize(RectSize(current.rcClient))) {
      const SIZE frame = RectSize(current.rcWindow);
      const SIZE existing_client = RectSize(current.rcClient);
      return {client.cx + frame.cx - existing_client.cx,
              client.cy + frame.cy - existing_client.cy};
    }
    RECT adjusted{0, 0, client.cx, client.cy};
    const UINT dpi = ::GetDpiForWindow(hwnd);
    if (::AdjustWindowRectExForDpi(&adjusted, static_cast<DWORD>(style),
                                  ::GetMenu(hwnd) != nullptr, static_cast<DWORD>(exstyle),
                                  dpi ? dpi : 96)) {
      return {adjusted.right - adjusted.left, adjusted.bottom - adjusted.top};
    }
    return client;
  }

  CaptureWindowIdentity target_;
  GamePresentation presentation_;
  WindowSnapshot original_;
  RECT use_rect_{};
  SIZE windowed_client_{};
  SIZE capture_client_{};
  bool cursor_alignment_ = false;
  bool verify_native_origin_ = false;
  POINT capture_origin_{};
  RECT native_rect_{};
  SIZE native_client_{};
};

}  // namespace wlp::app
