#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <vector>
#include "app/host_controls.h"
#include "interaction/picture_bounds.h"
#include "interaction/pointer_geometry.h"

namespace wlp::app {

// Prefer a compact corner and avoid the pictures already on this monitor.
// The fallback order also separates simultaneous starts of the two defaults.
inline RECT DefaultPicture(SIZE canvas, std::span<const RECT> occupied, bool prefer_left) {
  const LONG width = std::max<LONG>(1, canvas.cx * 7 / 16);
  const LONG height = std::max<LONG>(1, canvas.cy * 7 / 16);
  const LONG left = canvas.cx / 24, right = canvas.cx - left - width;
  const LONG top = canvas.cy / 16, bottom = canvas.cy - top - height;
  const LONG first = prefer_left ? left : right, second = prefer_left ? right : left;
  const POINT choices[] = {{first, bottom}, {second, top}, {second, bottom}, {first, top}};
  RECT best{};
  int64_t best_score = INT64_MAX;
  for (const auto& corner : choices) {
    const RECT candidate{corner.x, corner.y, corner.x + width, corner.y + height};
    int64_t score = 0;
    for (const RECT& other : occupied) {
      RECT common{};
      if (::IntersectRect(&common, &candidate, &other)) {
        score += static_cast<int64_t>(common.right - common.left) * (common.bottom - common.top);
      }
    }
    if (score < best_score) {
      best_score = score;
      best = candidate;
    }
    if (!score) break;
  }
  return best;
}

inline std::vector<RECT> OtherPictures(HWND layer) {
  std::vector<RECT> result;
  const HWND root = ::GetParent(layer);
  POINT origin{};
  if (!root || !::ClientToScreen(layer, &origin)) return result;
  const HRGN region = ::CreateRectRgn(0, 0, 0, 0);
  if (!region) return result;
  HWND peer = nullptr;
  while ((peer = ::FindWindowExW(root, peer, L"WlpDesktopHostWindow", nullptr)) != nullptr) {
    if (peer == layer || !::IsWindowVisible(peer)) continue;
    RECT window{}, box{};
    if (!::GetWindowRect(peer, &window) || ::GetWindowRgn(peer, region) <= NULLREGION ||
        ::GetRgnBox(region, &box) <= NULLREGION) continue;
    ::OffsetRect(&box, window.left - origin.x, window.top - origin.y);
    result.push_back(box);
  }
  ::DeleteObject(region);
  return result;
}

inline bool LegacyFullCanvas(std::span<const RECT> boxes, SIZE canvas, bool legacy) {
  return legacy && boxes.size() == 1 && boxes.front().left == 0 && boxes.front().top == 0 &&
         boxes.front().right == canvas.cx && boxes.front().bottom == canvas.cy;
}

// Use the center of the full image even if the screen clips part of it.
// The game HWND is deliberately absent here.
inline RECT AdjustPicture(HostAction command, RECT picture, SIZE canvas, UINT dpi) {
  namespace geometry = wlp::interaction::detail;
  if (!geometry::Positive(picture) || !geometry::Positive(canvas)) return picture;
  const POINT center{picture.left + (picture.right - picture.left) / 2,
                     picture.top + (picture.bottom - picture.top) / 2};
  if (command == HostAction::Center) {
    ::OffsetRect(&picture, canvas.cx / 2 - center.x, canvas.cy / 2 - center.y);
    return picture;
  }
  if (command != HostAction::ZoomIn && command != HostAction::ZoomOut) return picture;
  const SHORT wheel = command == HostAction::ZoomIn ? WHEEL_DELTA : -WHEEL_DELTA;
  auto next = geometry::RoundTile(
      geometry::ZoomTile(geometry::PreciseTile(picture), picture, center, wheel, canvas, dpi), canvas);
  // Repeated button presses must not accumulate half-pixel cursor anchoring.
  ::OffsetRect(&next, center.x - next.left - (next.right - next.left) / 2,
               center.y - next.top - (next.bottom - next.top) / 2);
  return geometry::ReachablePicture(next, canvas, dpi);
}

// Change only our own child in the wallpaper stack. Never order the source,
// never activate anything and never raise the layer above the desktop icons.
inline bool RaiseWallpaperLayer(HWND layer, HWND icons) {
  DWORD owner = 0;
  if (!layer || !icons || layer == icons ||
      !::GetWindowThreadProcessId(layer, &owner) || owner != ::GetCurrentProcessId() ||
      (::GetWindowLongPtrW(layer, GWL_STYLE) & WS_CHILD) == 0) return false;
  const HWND parent = ::GetParent(layer);
  if (!parent || ::GetParent(icons) != parent) return false;
  if (::GetWindow(layer, GW_HWNDPREV) == icons) return true;
  return ::SetWindowPos(layer, icons, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE |
                        SWP_NOSIZE | SWP_NOOWNERZORDER) != FALSE;
}

}  // namespace wlp::app
