// Wallpaper project — services/layout/LayoutMath.h
//
// Tile/scene geometry for the single-canvas compositor.
//
// Coordinate conventions (must hold across the whole project):
//  * The composition canvas is sized in **physical pixels** of one monitor
//    (DComp target is 1:1 physical; root visual identity).  Never author tile
//    rects in logical/DIP units.
//  * Game capture sizes (`TileSpec::source`) are the game window's client size
//    in **physical pixels at its native DPI** (WGC content size mapped back to
//    original DPI; for the VDD at 100% this equals the VDD resolution).
//  * Dest rects are integer physical pixels, origin top-left, half-open.
//  * `fit` letterboxes inside the dest rect (aspect preserved, centered);
//    `fill` covers the whole dest rect and trims the source (aspect preserved,
//    centered); `stretch` maps source to dest on both axes (anamorphic).
//  * "Integer scale first": when enabled, a scale that is within
//    `integerScaleTolerance` (relative) of an integer factor is snapped to it.
//    Upscale snapping is rejected if the snapped content would no longer fit
//    the dest rect.  Downscale snapping snaps to 1/k when k is within tolerance
//    (approximate when the source dimension is not divisible by k).
//
// Perf contract: `samplingRatio` = source-pixels per
// display-pixel (f).  Downscale uses an area-sampling pass with
// taps = clamp(ceil(f), 2, 4) per axis; f > 4 requests a 2x box prefilter.
// f <= 1 (upscale fallback, or exact 1:1) uses the bicubic/linear path; the
// exact 1:1 case is reported with 1 tap so identity tiles are not blurred.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/Geometry.h"

namespace wp::layout {

struct PointF {
    double x = 0.0;
    double y = 0.0;
};

struct RectF {
    double x = 0.0;
    double y = 0.0;
    double width = 0.0;
    double height = 0.0;

    bool empty() const noexcept { return width <= 0.0 || height <= 0.0; }
    double right() const noexcept { return x + width; }
    double bottom() const noexcept { return y + height; }
};

enum class ScaleMode { Fit, Fill, Stretch };

const char* ToString(ScaleMode mode) noexcept;
std::optional<ScaleMode> ScaleModeFromString(std::string_view text) noexcept;

// Author-authored tile description (comes from JSON).
struct TileSpec {
    std::string id;
    SizeI source;                 // native capture size in source pixels
    RectI dest;                   // placement rect on the canvas (physical px)
    ScaleMode mode = ScaleMode::Fit;
    RectF crop{0.0, 0.0, 1.0, 1.0};  // normalized source crop, 0..1
    bool preferIntegerScale = true;
    double integerScaleTolerance = 0.04;  // relative, e.g. 0.04 == 4%
    int zOrder = 0;
    double opacity = 1.0;         // 0..1, clamps
};

// Resolved, integer-pixel placement consumed by the compositor / shader.
struct TilePlacement {
    bool valid = false;
    std::string id;
    ScaleMode mode = ScaleMode::Fit;

    RectI specDest;      // user rect after normalisation + canvas clamp
    RectI contentRect;   // where the source content is drawn (physical px)
    RectF sourceRect;    // sampled sub-rect of the source (source pixels)

    double scaleX = 0.0;  // display px per source px (<1 => downscale)
    double scaleY = 0.0;
    double samplingRatioX = 0.0;  // f = source px per display px (>1 => downscale)
    double samplingRatioY = 0.0;
    int tapsX = 0;                // 0 = upscale path; 1 = identity; 2..4 area taps
    int tapsY = 0;
    bool integerScale = false;
    bool needsPrefilter = false;  // max(samplingRatio) > 4 => 2x box prefilter

    double opacity = 1.0;
    int zOrder = 0;

    double visibleSourcePixels() const noexcept;  // sourceRect area
    bool downscale() const noexcept { return samplingRatioX > 1.0001 || samplingRatioY > 1.0001; }
};

// Physical canvas dimensions + monitor DPI (used only for logical<->physical
// conversion of user-authored values, never for tile layout itself).
struct CanvasGeometry {
    SizeI physical;
    int dpi = 96;

    SizeI logical() const noexcept;
};

TilePlacement ComputeTilePlacement(const TileSpec& spec, SizeI canvasPhysical);

// Same as ComputeTilePlacement for every tile, preserving input order.
std::vector<TilePlacement> ComputeScenePlacements(const std::vector<TileSpec>& tiles,
                                                  SizeI canvasPhysical);

// Continuous coordinate mapping (source pixel coordinates; fractional positions
// refer to pixel edges, except in the *PixelCenter helpers which add the 0.5
// pixel-center convention used by the shader/interaction code).
PointF MapCanvasToSource(const TilePlacement& placement, PointF canvasPoint);
PointF MapSourceToCanvas(const TilePlacement& placement, PointF sourcePoint);

// Canvas physical pixel index <-> nearest source pixel index.
PointI MapCanvasPixelToSourcePixel(const TilePlacement& placement, PointI canvasPixel);
PointI MapSourcePixelToCanvasPixel(const TilePlacement& placement, PointI sourcePixel);

// Area-sampling contract.  f == source/display ratio.
//  * f <= 1 - eps : 0  (upscale / bicubic path)
//  * |f - 1| <= eps : 1 (identity, do not blur)
//  * otherwise     : clamp(ceil(f), 2, 4)
int ComputeTapCount(double samplingRatio) noexcept;
bool NeedsPrefilter(double samplingRatio) noexcept;

// DPI helpers: physical pixels are the composition truth; logical pixels are
// only what the UI / user-facing config speaks (e.g. 200% DPI: 1440 logical =
// 2880 physical).  Rounds half away from zero like MulDiv.
double DpiScale(int dpi) noexcept;
int LogicalToPhysical(int logicalPixels, int dpi) noexcept;
int PhysicalToLogical(int physicalPixels, int dpi) noexcept;
PointI LogicalToPhysical(PointI logical, int dpi) noexcept;
PointI PhysicalToLogical(PointI physical, int dpi) noexcept;
SizeI LogicalToPhysical(SizeI logical, int dpi) noexcept;
SizeI PhysicalToLogical(SizeI physical, int dpi) noexcept;

// Exposed for tests / layout editor: nearest integer scale within tolerance.
struct ScaleSnap {
    double scale = 1.0;
    bool snapped = false;
};
ScaleSnap SnapScaleToInteger(double idealScale, double relativeTolerance) noexcept;

// Canvas helpers used by the region / occlusion code: clamp a tile rect to the
// canvas and compute the union bounding box of a layout.
RectI ClampToCanvas(const RectI& rect, SizeI canvasPhysical) noexcept;
RectI TileUnionBounds(const std::vector<TilePlacement>& placements) noexcept;

}  // namespace wp::layout
