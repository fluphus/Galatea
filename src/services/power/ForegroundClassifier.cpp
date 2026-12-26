// Wallpaper project — services/power/ForegroundClassifier.cpp
#include "power/ForegroundClassifier.h"

#include <algorithm>

namespace wp::power {

const char* ToString(ForegroundKind kind) noexcept {
    switch (kind) {
        case ForegroundKind::NotForeground: return "not_foreground";
        case ForegroundKind::Excluded: return "excluded";
        case ForegroundKind::Normal: return "normal";
        case ForegroundKind::Maximized: return "maximized";
        case ForegroundKind::Fullscreen: return "fullscreen";
    }
    return "unknown";
}

float ComputeMonitorCoverage(RectI windowBounds, RectI monitorBounds) noexcept {
    const int64_t monitorArea = monitorBounds.area();
    if (monitorArea <= 0) return 0.0f;
    const int64_t intersection = IntersectionArea(NormalizeRect(windowBounds), monitorBounds);
    return static_cast<float>(static_cast<double>(intersection) / static_cast<double>(monitorArea));
}

bool RectNearlyEquals(const RectI& a, const RectI& b, int tolerancePx) noexcept {
    if (a.empty() || b.empty()) return false;
    const int tolerance = std::max(0, tolerancePx);
    return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance &&
           std::abs(a.right() - b.right()) <= tolerance &&
           std::abs(a.bottom() - b.bottom()) <= tolerance;
}

bool RectCovers(const RectI& outer, const RectI& inner, int tolerancePx) noexcept {
    if (outer.empty() || inner.empty()) return false;
    const int tolerance = std::max(0, tolerancePx);
    return outer.x <= inner.x + tolerance && outer.y <= inner.y + tolerance &&
           outer.right() >= inner.right() - tolerance &&
           outer.bottom() >= inner.bottom() - tolerance;
}

ForegroundKind ClassifyForegroundWindow(const WindowGeometryInfo& info,
                                        const ForegroundClassifierConfig& config) noexcept {
    if (!info.valid) return ForegroundKind::NotForeground;
    if (info.ownProcess || info.shellWindow) return ForegroundKind::Excluded;
    if (!info.visible || info.iconic || info.cloaked) return ForegroundKind::Excluded;
    if (info.windowBounds.empty() || info.monitorBounds.empty()) {
        return ForegroundKind::NotForeground;
    }

    const int tolerance = std::max(0, config.rectTolerancePx);
    const float coverage = ComputeMonitorCoverage(info.windowBounds, info.monitorBounds);
    const bool equalsMonitor = RectNearlyEquals(info.windowBounds, info.monitorBounds, tolerance) ||
                               RectCovers(info.windowBounds, info.monitorBounds, tolerance);
    const bool equalsWorkArea = !info.workAreaBounds.empty() &&
                                RectNearlyEquals(info.windowBounds, info.workAreaBounds, tolerance);

    if (info.spansMultipleMonitors) {
        return coverage >= config.fullscreenCoverageThreshold ? ForegroundKind::Fullscreen
                                                              : ForegroundKind::Normal;
    }
    // A maximized window exactly matches the work area (monitor minus taskbar):
    // it must not be treated as fullscreen even when its 95%+ coverage passes
    // the generic threshold.
    if (equalsMonitor) return ForegroundKind::Fullscreen;
    if (equalsWorkArea) return ForegroundKind::Maximized;
    if (coverage >= config.fullscreenCoverageThreshold) return ForegroundKind::Fullscreen;
    return ForegroundKind::Normal;
}

}  // namespace wp::power
