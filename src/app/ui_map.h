#pragma once

#include <windows.h>
#include <algorithm>
#include <cmath>
#include "interaction/pointer_geometry.h"

namespace wlp::app::ui {

// Layout, hit testing and projection all use physical panel pixels. The
// miniature only works in wallpaper-canvas coordinates, never in game space.
struct MapProjection {
  SIZE canvas{};
  RECT screen{};
  RECT area{};

  MapProjection(RECT zone, SIZE size, UINT dpi) {
    const long width = zone.right - zone.left, height = zone.bottom - zone.top;
    canvas = size.cx > 0 && size.cy > 0 ? size : SIZE{16, 10};
    const double k =
        std::min(static_cast<double>(width) / canvas.cx, static_cast<double>(height) / canvas.cy);
    const auto w = std::max(1L, std::lround(canvas.cx * k)), h = std::max(1L, std::lround(canvas.cy * k));
    const auto x = zone.left + (width - w) / 2, y = zone.top + (height - h) / 2;
    screen = {x, y, x + w, y + h};
    const auto border = std::min<long>(::MulDiv(7, dpi, 192), (std::min(w, h) - 1) / 2);
    area = screen;
    ::InflateRect(&area, -border, -border);
  }

  RECT Display(RECT tile) const {
    const auto x = [&](long v) { return area.left + ::MulDiv(v, area.right - area.left, canvas.cx); };
    const auto y = [&](long v) { return area.top + ::MulDiv(v, area.bottom - area.top, canvas.cy); };
    return {x(tile.left), y(tile.top), x(tile.right), y(tile.bottom)};
  }

  POINT Canvas(POINT p) const {
    return {::MulDiv(p.x - area.left, canvas.cx, area.right - area.left),
            ::MulDiv(p.y - area.top, canvas.cy, area.bottom - area.top)};
  }
  interaction::detail::ResizeEdges Corners(RECT tile, POINT p, UINT dpi) const {
    const auto drawn = Display(tile);
    const auto reach = std::max(4, ::MulDiv(7, dpi, 96));
    const auto edge = [&](long value, long a, long b) {
      if (std::abs(value - a) < std::abs(value - b)) return std::abs(value - a) <= reach ? -1 : 0;
      return std::abs(value - b) <= reach ? 1 : 0;
    };
    const int x = edge(p.x, drawn.left, drawn.right), y = edge(p.y, drawn.top, drawn.bottom);
    if (!x || !y) return {};
    // Keep the centre available for moving very small pictures.
    if (std::abs(p.x - (drawn.left + drawn.right) / 2) <= std::max(1L, (drawn.right - drawn.left) / 6) &&
        std::abs(p.y - (drawn.top + drawn.bottom) / 2) <= std::max(1L, (drawn.bottom - drawn.top) / 6))
      return {};
    return {x, y};
  }
};

struct MapDrag {
  RECT start{};
  POINT anchor{};
  interaction::detail::ResizeEdges resize{};
  SIZE canvas{};
  UINT target_dpi = 96;

  RECT At(POINT point) const {
    return interaction::detail::DragTile(start, start, anchor, point, resize, canvas, target_dpi);
  }
};

inline MapDrag BeginMove(const MapProjection& map, RECT tile, POINT point, UINT dpi, UINT target_dpi) {
  const auto edge = map.Corners(tile, point, dpi);
  POINT anchor = map.Canvas(point);
  const auto thumb = map.Display(tile);
  if (!edge.horizontal && !edge.vertical && !::PtInRect(&thumb, point)) {
    anchor = {(tile.left + tile.right) / 2, (tile.top + tile.bottom) / 2};
  }
  return {tile, anchor, edge, map.canvas, target_dpi};
}

}  // namespace wlp::app::ui
