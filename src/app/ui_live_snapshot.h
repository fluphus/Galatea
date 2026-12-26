#pragma once

#include <windows.h>

#include "app/game_window.h"
#include "app/panel_payload.h"
#include "common/win32_raii.h"
#include "interaction/game_mouse.h"
#include "interaction/presentation.h"

namespace wlp::app::ui {

enum class LiveMode { Unknown, Wallpaper, Disabled, Editing, Native, Popup, Unavailable };

struct LiveSnapshot {
  LiveMode mode = LiveMode::Unknown;
  // Physical game client pixels. The host's current WGC frame size is private.
  SIZE source{};
  SIZE canvas{};
  RECT tile{};
  bool has_tile = false;
  bool pinned = false;
  interaction::detail::KeyboardRoute keyboard = interaction::detail::KeyboardRoute::Unknown;

  bool operator==(const LiveSnapshot& other) const {
    return mode == other.mode && SameSize(source, other.source) && SameSize(canvas, other.canvas) &&
           ::EqualRect(&tile, &other.tile) != FALSE && has_tile == other.has_tile &&
           pinned == other.pinned && keyboard == other.keyboard;
  }
};

namespace live_snapshot_detail {

using wlp::interaction::detail::MouseRoute;

// The host publishes these through HostHotkeyPeers, independent of the router.
inline constexpr wchar_t kHostModeProperty[] = L"Galatea.Hotkey.Mode.1";
inline constexpr wchar_t kHostGameProperty[] = L"Galatea.Hotkey.Game.1";
inline constexpr ULONG_PTR kHostWallpaper = 1;
inline constexpr ULONG_PTR kHostEditing = 2;
inline constexpr ULONG_PTR kHostNative = 3;

inline LiveMode RouteMode(MouseRoute route) {
  switch (route) {
    case MouseRoute::Ready:
    case MouseRoute::ReadyUnity:
    case MouseRoute::ReadyAligned:
    case MouseRoute::AlignedPressQueued:
    case MouseRoute::AlignedReleaseQueued:
    case MouseRoute::PressQueued:
    case MouseRoute::ReleaseQueued:
    case MouseRoute::CursorHovering:
      return LiveMode::Wallpaper;
    case MouseRoute::Layout:
      return LiveMode::Editing;
    case MouseRoute::Disabled:
      return LiveMode::Disabled;
    case MouseRoute::PopupReady:
    case MouseRoute::PopupPressQueued:
    case MouseRoute::PopupReleaseQueued:
      return LiveMode::Popup;
    case MouseRoute::Off:
    case MouseRoute::Aligning:
    case MouseRoute::AlignmentRejected:
    case MouseRoute::TargetBusy:
    case MouseRoute::FrameMismatch:
    case MouseRoute::OutsideClient:
    case MouseRoute::QueueRejected:
    case MouseRoute::Cancelled:
    case MouseRoute::PopupUnavailable:
      return LiveMode::Unavailable;
  }
  return LiveMode::Unknown;
}

inline bool ReadTile(HWND layer, const WINDOWINFO& window, SIZE canvas, RECT& tile) {
  // HostWindow publishes the presented rectangle through SetWindowRgn. A
  // complex region can contain several tiles with empty space between them.
  const HRGN region = ::CreateRectRgn(0, 0, 0, 0);
  if (!region) return false;
  const auto release = win32::MakeScopeExit([region] { ::DeleteObject(region); });
  RECT bounds{};
  if (::GetWindowRgn(layer, region) != SIMPLEREGION ||
      ::GetRgnBox(region, &bounds) != SIMPLEREGION || ::IsRectEmpty(&bounds)) {
    return false;
  }
  ::OffsetRect(&bounds, window.rcWindow.left - window.rcClient.left,
               window.rcWindow.top - window.rcClient.top);
  if (bounds.left < 0 || bounds.top < 0 || bounds.right > canvas.cx || bounds.bottom > canvas.cy) {
    return false;
  }
  if (const auto encoded = ::GetPropW(layer, panel_payload_detail::kFullPicture)) {
    const RECT full = panel_payload_detail::UnpackPicture(reinterpret_cast<ULONG_PTR>(encoded));
    const RECT visible = interaction::detail::VisiblePart(full, canvas);
    if (!interaction::detail::FitsPicture(full, canvas) || !::EqualRect(&bounds, &visible)) return false;
    tile = full;
  } else {
    tile = bounds;
  }
  return true;
}

}  // namespace live_snapshot_detail

// The UI validates the HWND pair before reading, on its per-monitor-aware thread.
inline LiveSnapshot ReadLiveSnapshot(HWND layer, HWND game) {
  using namespace live_snapshot_detail;
  LiveSnapshot result{.mode = LiveMode::Unavailable};
  if (!layer || !game || layer == game) return result;

  WINDOWINFO layer_window{};
  layer_window.cbSize = sizeof(layer_window);
  WINDOWINFO game_window{};
  game_window.cbSize = sizeof(game_window);
  if (!::GetWindowInfo(layer, &layer_window) || !::GetWindowInfo(game, &game_window)) return result;

  const HWND published_game = reinterpret_cast<HWND>(::GetPropW(layer, kHostGameProperty));
  if (published_game && published_game != game) return result;
  result.keyboard = static_cast<interaction::detail::KeyboardRoute>(
      reinterpret_cast<ULONG_PTR>(::GetPropW(layer, interaction::detail::kKeyboardRouteProperty)));
  const bool layer_visible = ::IsWindowVisible(layer) != FALSE;
  const bool game_visible = ::IsWindowVisible(game) && !(game_window.dwStyle & WS_MINIMIZE);
  const SIZE canvas = RectSize(layer_window.rcClient);
  if (HasSize(canvas)) {
    result.canvas = canvas;
    if (layer_visible) result.has_tile = ReadTile(layer, layer_window, canvas, result.tile);
  }
  const SIZE source = RectSize(game_window.rcClient);
  if (!game_visible || !HasSize(source)) return result;
  result.source = source;
  result.pinned = interaction::detail::PinRequested(layer);

  const auto host_mode = reinterpret_cast<ULONG_PTR>(::GetPropW(layer, kHostModeProperty));
  const auto raw_route = reinterpret_cast<ULONG_PTR>(
      ::GetPropW(layer, interaction::detail::kMouseRouteProperty));
  const auto route = static_cast<MouseRoute>(raw_route);
  if (host_mode == kHostNative) {
    // The host also publishes native while it is restoring the game window.
    if (!layer_visible && (raw_route == 0 || route == MouseRoute::Off) &&
        !(game_window.dwExStyle & (WS_EX_NOACTIVATE | WS_EX_TOPMOST)) &&
        OnScreen(game_window.rcWindow)) {
      result.mode = LiveMode::Native;
    }
    return result;
  }
  if (!layer_visible || !HasSize(canvas) || (host_mode == kHostEditing && route != MouseRoute::Layout)) {
    return result;
  }
  result.mode = host_mode == 0 || host_mode == kHostWallpaper || host_mode == kHostEditing
                    ? RouteMode(route)
                    : LiveMode::Unknown;
  return result;
}

}  // namespace wlp::app::ui
