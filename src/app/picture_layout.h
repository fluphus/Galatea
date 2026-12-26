#pragma once

#include "interaction/picture_bounds.h"
#include "pipeline/area_downscale.h"

namespace wlp::app {

// Keep source fitting in local space. A signed translation is applied only
// after the full image and its overlay have the same fitted rectangle.
struct PictureLayout {
  wp::TileDesc tile{};
  wp::RectU local{};
  RECT full{};

  PictureLayout(RECT destination, wp::SizeU source) {
    tile.dst_rect = {0, 0, static_cast<uint32_t>(destination.right - destination.left),
                     static_cast<uint32_t>(destination.bottom - destination.top)};
    tile.src_content = source;
    tile.fit = wp::FitMode::Fit;
    local = wp::ComputeTileGeometry(tile).dst_rect;
    full = {destination.left + static_cast<LONG>(local.left), destination.top + static_cast<LONG>(local.top),
            destination.left + static_cast<LONG>(local.right),
            destination.top + static_cast<LONG>(local.bottom)};
  }
};

}  // namespace wlp::app
