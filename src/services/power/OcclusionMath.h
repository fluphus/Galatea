// Wallpaper project — services/power/OcclusionMath.h
//
// Pure rectangle-union math for "is our wallpaper layer occluded?".
// There is no official occlusion API; use the
// z-order rectangles above the wallpaper window.  This helper computes the
// exact union area (sweep line over x), so overlapping occluders are counted
// once.  Never mutates OS state.
#pragma once

#include <cstdint>
#include <span>

#include "common/Geometry.h"

namespace wp::power {

// Area of `target` covered by the union of `occluders` (each clipped to target).
int64_t ComputeCoveredArea(const RectI& target, std::span<const RectI> occluders) noexcept;

// 1.0 = fully visible, 0.0 = fully covered.  Returns 1.0 for an empty target.
float ComputeVisibleFraction(const RectI& target, std::span<const RectI> occluders) noexcept;

struct OcclusionThresholds {
    // OCCLUDED only when our layer is essentially invisible;
    // PARTIAL when geometrically visible but covered enough to matter.
    float fullyOccludedMaxVisible = 0.02f;
    float partiallyOccludedMaxVisible = 0.95f;
};

struct OcclusionVerdict {
    float visibleFraction = 1.0f;
    bool fullyOccluded = false;
    bool partiallyOccluded = false;
};

OcclusionVerdict ClassifyOcclusion(
    float visibleFraction, const OcclusionThresholds& thresholds = {}) noexcept;

}  // namespace wp::power
