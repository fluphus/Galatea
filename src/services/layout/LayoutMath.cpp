// Wallpaper project — services/layout/LayoutMath.cpp
#include "layout/LayoutMath.h"

#include <algorithm>
#include <cmath>

namespace wp::layout {
namespace {

constexpr double kEps = 1e-9;

double Clamp01(double value) { return std::clamp(value, 0.0, 1.0); }

RectF NormalizeCrop(const RectF& crop) {
    RectF out;
    out.x = Clamp01(crop.x);
    out.y = Clamp01(crop.y);
    out.width = Clamp01(crop.width);
    out.height = Clamp01(crop.height);
    if (out.x + out.width > 1.0) out.width = 1.0 - out.x;
    if (out.y + out.height > 1.0) out.height = 1.0 - out.y;
    if (out.width <= kEps || out.height <= kEps) {  // degenerate crop => whole source
        out = RectF{0.0, 0.0, 1.0, 1.0};
    }
    return out;
}

void FillSamplingFields(TilePlacement& placement) {
    if (placement.contentRect.empty() || placement.sourceRect.empty()) {
        placement.valid = false;
        return;
    }
    placement.scaleX = static_cast<double>(placement.contentRect.width) / placement.sourceRect.width;
    placement.scaleY = static_cast<double>(placement.contentRect.height) / placement.sourceRect.height;
    placement.samplingRatioX = 1.0 / placement.scaleX;
    placement.samplingRatioY = 1.0 / placement.scaleY;
    placement.tapsX = ComputeTapCount(placement.samplingRatioX);
    placement.tapsY = ComputeTapCount(placement.samplingRatioY);
    placement.needsPrefilter =
        NeedsPrefilter(placement.samplingRatioX) || NeedsPrefilter(placement.samplingRatioY);
    placement.valid = true;
}

}  // namespace

const char* ToString(ScaleMode mode) noexcept {
    switch (mode) {
        case ScaleMode::Fit: return "fit";
        case ScaleMode::Fill: return "fill";
        case ScaleMode::Stretch: return "stretch";
    }
    return "fit";
}

std::optional<ScaleMode> ScaleModeFromString(std::string_view text) noexcept {
    if (text == "fit") return ScaleMode::Fit;
    if (text == "fill") return ScaleMode::Fill;
    if (text == "stretch") return ScaleMode::Stretch;
    return std::nullopt;
}

double TilePlacement::visibleSourcePixels() const noexcept {
    return sourceRect.empty() ? 0.0 : sourceRect.width * sourceRect.height;
}

SizeI CanvasGeometry::logical() const noexcept { return PhysicalToLogical(physical, dpi); }

ScaleSnap SnapScaleToInteger(double idealScale, double relativeTolerance) noexcept {
    ScaleSnap result{idealScale, false};
    if (!std::isfinite(idealScale) || idealScale <= 0.0) return result;
    const double tolerance = std::max(0.0, relativeTolerance);
    if (idealScale >= 1.0) {
        const double nearest = std::round(idealScale);
        if (nearest >= 1.0 && std::abs(idealScale - nearest) / nearest <= tolerance) {
            result.scale = nearest;
            result.snapped = true;
        }
        return result;
    }
    // Downscale: prefer an exact 1/k relationship (clean box averaging).
    const double inverse = 1.0 / idealScale;
    const double nearestInverse = std::round(inverse);
    if (nearestInverse >= 2.0 && std::abs(inverse - nearestInverse) / nearestInverse <= tolerance) {
        result.scale = 1.0 / nearestInverse;
        result.snapped = true;
    }
    return result;
}

TilePlacement ComputeTilePlacement(const TileSpec& spec, SizeI canvasPhysical) {
    TilePlacement placement;
    placement.id = spec.id;
    placement.mode = spec.mode;
    placement.opacity = Clamp01(spec.opacity);
    placement.zOrder = spec.zOrder;

    if (spec.source.width <= 0 || spec.source.height <= 0 || canvasPhysical.width <= 0 ||
        canvasPhysical.height <= 0) {
        return placement;
    }

    placement.specDest = ClampToCanvas(NormalizeRect(spec.dest), canvasPhysical);
    if (placement.specDest.empty()) return placement;

    const RectF crop = NormalizeCrop(spec.crop);
    const RectF croppedSource{crop.x * spec.source.width, crop.y * spec.source.height,
                              crop.width * spec.source.width, crop.height * spec.source.height};
    if (croppedSource.empty()) return placement;
    placement.sourceRect = croppedSource;

    const RectI dest = placement.specDest;
    const double idealFitScale = std::min(static_cast<double>(dest.width) / croppedSource.width,
                                          static_cast<double>(dest.height) / croppedSource.height);

    switch (spec.mode) {
        case ScaleMode::Fit: {
            double scale = idealFitScale;
            bool snapped = false;
            if (spec.preferIntegerScale) {
                const ScaleSnap snap = SnapScaleToInteger(idealFitScale, spec.integerScaleTolerance);
                if (snap.snapped) {
                    const double snappedW = croppedSource.width * snap.scale;
                    const double snappedH = croppedSource.height * snap.scale;
                    // An upscale snap may exceed the dest rect after rounding; reject it.
                    if (snappedW <= dest.width + 0.5 && snappedH <= dest.height + 0.5) {
                        scale = snap.scale;
                        snapped = true;
                    }
                }
            }
            int displayW = std::max(1, static_cast<int>(std::llround(croppedSource.width * scale)));
            int displayH = std::max(1, static_cast<int>(std::llround(croppedSource.height * scale)));
            displayW = std::min(displayW, dest.width);
            displayH = std::min(displayH, dest.height);
            const int offsetX = dest.x + (dest.width - displayW) / 2;
            const int offsetY = dest.y + (dest.height - displayH) / 2;
            placement.contentRect = RectI{offsetX, offsetY, displayW, displayH};
            placement.integerScale = snapped;
            break;
        }
        case ScaleMode::Fill: {
            const double idealFillScale =
                std::max(static_cast<double>(dest.width) / croppedSource.width,
                         static_cast<double>(dest.height) / croppedSource.height);
            double scale = idealFillScale;
            bool snapped = false;
            if (spec.preferIntegerScale) {
                const ScaleSnap snap = SnapScaleToInteger(idealFillScale, spec.integerScaleTolerance);
                // The snapped content must still cover the dest rect.
                if (snap.snapped && snap.scale >= idealFillScale - kEps) {
                    scale = snap.scale;
                    snapped = true;
                }
            }
            const int displayW = std::max(dest.width, static_cast<int>(std::llround(croppedSource.width * scale)));
            const int displayH = std::max(dest.height, static_cast<int>(std::llround(croppedSource.height * scale)));
            placement.contentRect = dest;
            // Visible source region = what the full dest rect maps to.
            const double visibleSrcW = static_cast<double>(dest.width) * croppedSource.width / displayW;
            const double visibleSrcH = static_cast<double>(dest.height) * croppedSource.height / displayH;
            placement.sourceRect =
                RectF{croppedSource.x + (croppedSource.width - visibleSrcW) / 2.0,
                      croppedSource.y + (croppedSource.height - visibleSrcH) / 2.0, visibleSrcW,
                      visibleSrcH};
            placement.integerScale = snapped;
            break;
        }
        case ScaleMode::Stretch: {
            placement.contentRect = dest;
            placement.integerScale = false;
            break;
        }
    }

    FillSamplingFields(placement);
    return placement;
}

std::vector<TilePlacement> ComputeScenePlacements(const std::vector<TileSpec>& tiles,
                                                  SizeI canvasPhysical) {
    std::vector<TilePlacement> placements;
    placements.reserve(tiles.size());
    for (const auto& tile : tiles) {
        placements.push_back(ComputeTilePlacement(tile, canvasPhysical));
    }
    return placements;
}

PointF MapCanvasToSource(const TilePlacement& placement, PointF canvasPoint) {
    if (!placement.valid || placement.contentRect.empty() || placement.sourceRect.empty()) return {};
    const double u = (canvasPoint.x - placement.contentRect.x) / placement.contentRect.width;
    const double v = (canvasPoint.y - placement.contentRect.y) / placement.contentRect.height;
    return PointF{placement.sourceRect.x + u * placement.sourceRect.width,
                  placement.sourceRect.y + v * placement.sourceRect.height};
}

PointF MapSourceToCanvas(const TilePlacement& placement, PointF sourcePoint) {
    if (!placement.valid || placement.contentRect.empty() || placement.sourceRect.empty()) return {};
    const double u = (sourcePoint.x - placement.sourceRect.x) / placement.sourceRect.width;
    const double v = (sourcePoint.y - placement.sourceRect.y) / placement.sourceRect.height;
    return PointF{placement.contentRect.x + u * placement.contentRect.width,
                  placement.contentRect.y + v * placement.contentRect.height};
}

PointI MapCanvasPixelToSourcePixel(const TilePlacement& placement, PointI canvasPixel) {
    const PointF source = MapCanvasToSource(
        placement, PointF{static_cast<double>(canvasPixel.x) + 0.5, static_cast<double>(canvasPixel.y) + 0.5});
    return PointI{static_cast<int>(std::floor(source.x)), static_cast<int>(std::floor(source.y))};
}

PointI MapSourcePixelToCanvasPixel(const TilePlacement& placement, PointI sourcePixel) {
    const PointF canvas = MapSourceToCanvas(
        placement, PointF{static_cast<double>(sourcePixel.x) + 0.5, static_cast<double>(sourcePixel.y) + 0.5});
    return PointI{static_cast<int>(std::floor(canvas.x)), static_cast<int>(std::floor(canvas.y))};
}

int ComputeTapCount(double samplingRatio) noexcept {
    if (!std::isfinite(samplingRatio) || samplingRatio <= 0.0) return 0;
    constexpr double kTolerance = 1e-6;
    if (samplingRatio < 1.0 - kTolerance) return 0;   // upscale path
    if (samplingRatio <= 1.0 + kTolerance) return 1;  // identity: never blur
    const int taps = static_cast<int>(std::ceil(samplingRatio - kTolerance));
    return std::clamp(taps, 2, 4);
}

bool NeedsPrefilter(double samplingRatio) noexcept {
    return std::isfinite(samplingRatio) && samplingRatio > 4.0;
}

double DpiScale(int dpi) noexcept { return dpi <= 0 ? 1.0 : static_cast<double>(dpi) / 96.0; }

int LogicalToPhysical(int logicalPixels, int dpi) noexcept {
    const int effective = dpi <= 0 ? 96 : dpi;
    return ScaleRound(logicalPixels, effective, 96);
}

int PhysicalToLogical(int physicalPixels, int dpi) noexcept {
    const int effective = dpi <= 0 ? 96 : dpi;
    return ScaleRound(physicalPixels, 96, effective);
}

PointI LogicalToPhysical(PointI logical, int dpi) noexcept {
    return PointI{LogicalToPhysical(logical.x, dpi), LogicalToPhysical(logical.y, dpi)};
}

PointI PhysicalToLogical(PointI physical, int dpi) noexcept {
    return PointI{PhysicalToLogical(physical.x, dpi), PhysicalToLogical(physical.y, dpi)};
}

SizeI LogicalToPhysical(SizeI logical, int dpi) noexcept {
    return SizeI{LogicalToPhysical(logical.width, dpi), LogicalToPhysical(logical.height, dpi)};
}

SizeI PhysicalToLogical(SizeI physical, int dpi) noexcept {
    return SizeI{PhysicalToLogical(physical.width, dpi), PhysicalToLogical(physical.height, dpi)};
}

RectI ClampToCanvas(const RectI& rect, SizeI canvasPhysical) noexcept {
    return IntersectRect(rect, RectI{0, 0, canvasPhysical.width, canvasPhysical.height});
}

RectI TileUnionBounds(const std::vector<TilePlacement>& placements) noexcept {
    RectI bounds{};
    bool any = false;
    for (const auto& placement : placements) {
        if (!placement.valid || placement.contentRect.empty()) continue;
        // Fill/stretch draw across the whole spec dest; fit only its content.
        const RectI& rect = placement.contentRect;
        bounds = any ? UnionRect(bounds, rect) : rect;
        any = true;
    }
    return bounds;
}

}  // namespace wp::layout
