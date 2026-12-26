// Wallpaper project — services/power/OcclusionMath.cpp
#include "power/OcclusionMath.h"

#include <algorithm>
#include <vector>

namespace wp::power {

int64_t ComputeCoveredArea(const RectI& target, std::span<const RectI> occluders) noexcept {
    if (target.empty()) return 0;
    std::vector<RectI> clipped;
    clipped.reserve(occluders.size());
    std::vector<int> xs;
    xs.reserve(occluders.size() * 2 + 1);
    for (const RectI& occluder : occluders) {
        const RectI r = IntersectRect(target, NormalizeRect(occluder));
        if (r.empty()) continue;
        clipped.push_back(r);
        xs.push_back(r.x);
        xs.push_back(r.right());
    }
    if (clipped.empty()) return 0;
    std::sort(xs.begin(), xs.end());
    xs.erase(std::unique(xs.begin(), xs.end()), xs.end());

    int64_t area = 0;
    std::vector<std::pair<int, int>> spans;
    for (size_t i = 0; i + 1 < xs.size(); ++i) {
        const int left = xs[i];
        const int right = xs[i + 1];
        if (right <= left) continue;
        spans.clear();
        for (const RectI& r : clipped) {
            if (r.x <= left && r.right() >= right) spans.emplace_back(r.y, r.bottom());
        }
        if (spans.empty()) continue;
        std::sort(spans.begin(), spans.end());
        int64_t coveredY = 0;
        int runStart = spans.front().first;
        int runEnd = spans.front().second;
        for (size_t s = 1; s < spans.size(); ++s) {
            if (spans[s].first > runEnd) {
                coveredY += runEnd - runStart;
                runStart = spans[s].first;
                runEnd = spans[s].second;
            } else {
                runEnd = std::max(runEnd, spans[s].second);
            }
        }
        coveredY += runEnd - runStart;
        area += static_cast<int64_t>(right - left) * coveredY;
    }
    return area;
}

float ComputeVisibleFraction(const RectI& target, std::span<const RectI> occluders) noexcept {
    const int64_t targetArea = target.area();
    if (targetArea <= 0) return 1.0f;
    const int64_t covered = ComputeCoveredArea(target, occluders);
    if (covered <= 0) return 1.0f;
    if (covered >= targetArea) return 0.0f;
    return static_cast<float>(1.0 - static_cast<double>(covered) / static_cast<double>(targetArea));
}

OcclusionVerdict ClassifyOcclusion(float visibleFraction,
                                   const OcclusionThresholds& thresholds) noexcept {
    OcclusionVerdict verdict;
    verdict.visibleFraction = std::clamp(visibleFraction, 0.0f, 1.0f);
    verdict.fullyOccluded = verdict.visibleFraction <= thresholds.fullyOccludedMaxVisible;
    verdict.partiallyOccluded =
        !verdict.fullyOccluded && verdict.visibleFraction < thresholds.partiallyOccludedMaxVisible;
    return verdict;
}

}  // namespace wp::power
