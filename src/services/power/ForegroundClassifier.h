// Wallpaper project — services/power/ForegroundClassifier.h
//
// Pure classification of the foreground window: is another application truly
// fullscreen, merely maximized, or just a normal window?  The detector feeds
// this with DWMWA_EXTENDED_FRAME_BOUNDS + MonitorFromWindow/GetMonitorInfo data
// to keep the decision independent of the window APIs.
//
// Why not just QUNS_BUSY: SHQueryUserNotificationState can be noisy and says
// nothing about which monitor/window; geometry is the authoritative check.
#pragma once

#include <string_view>

#include "common/Geometry.h"

namespace wp::power {

struct WindowGeometryInfo {
    bool valid = false;        // foreground window exists and rects were obtained
    bool ownProcess = false;   // foreground belongs to us (never pause for ourselves)
    bool shellWindow = false;  // Progman / WorkerW / taskbar / start / alt-tab shell
    bool cloaked = false;      // DWMWA_CLOAKED != 0 (UWP minimized etc.)
    bool iconic = false;       // IsIconic
    bool visible = true;       // IsWindowVisible
    RectI windowBounds;        // DWMWA_EXTENDED_FRAME_BOUNDS, physical px
    RectI monitorBounds;       // rcMonitor of the nearest monitor, physical px
    RectI workAreaBounds;      // rcWork of the nearest monitor, physical px
    bool spansMultipleMonitors = false;
};

enum class ForegroundKind : int {
    NotForeground = 0,  // no foreground window / no geometry
    Excluded,           // our own window, shell, minimized, cloaked, invisible
    Normal,             // ordinary windowed app
    Maximized,          // covers work area but not the monitor (taskbar visible)
    Fullscreen,         // covers the whole monitor (or >= threshold of it)
};

const char* ToString(ForegroundKind kind) noexcept;

struct ForegroundClassifierConfig {
    // Use a >= 95% coverage rule.
    float fullscreenCoverageThreshold = 0.95f;
    // Tolerance for "bounds == monitor/work area" edge comparisons (DWM frames
    // are integer physical pixels; 2 px absorbs rounding/borders).
    int rectTolerancePx = 2;
};

float ComputeMonitorCoverage(RectI windowBounds, RectI monitorBounds) noexcept;
bool RectNearlyEquals(const RectI& a, const RectI& b, int tolerancePx) noexcept;
bool RectCovers(const RectI& outer, const RectI& inner, int tolerancePx) noexcept;

ForegroundKind ClassifyForegroundWindow(
    const WindowGeometryInfo& info,
    const ForegroundClassifierConfig& config = {}) noexcept;

}  // namespace wp::power
