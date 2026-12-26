// Wallpaper project — services/common/Geometry.h
// Pure integer rectangle / point helpers shared by the layout, power and audio
// modules.  No Win32 types are used here (buildable on any platform), but the
// coordinate convention is the Win32 physical-pixel one: origin top-left, x to
// the right, y down, half-open ranges.
#pragma once

#include <algorithm>
#include <cstdint>
#include <span>

namespace wp {

struct PointI {
    int x = 0;
    int y = 0;
};

struct SizeI {
    int width = 0;
    int height = 0;
};

// x/y is the top-left corner, width/height are extents (not right/bottom), i.e.
// the rectangle covers [x, x+width) x [y, y+height).
struct RectI {
    int x = 0;
    int y = 0;
    int width = 0;
    int height = 0;

    constexpr bool empty() const noexcept { return width <= 0 || height <= 0; }
    constexpr int right() const noexcept { return x + width; }
    constexpr int bottom() const noexcept { return y + height; }
    constexpr int64_t area() const noexcept {
        return empty() ? 0 : static_cast<int64_t>(width) * static_cast<int64_t>(height);
    }
};

constexpr bool operator==(const RectI& a, const RectI& b) noexcept {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}
constexpr bool operator!=(const RectI& a, const RectI& b) noexcept { return !(a == b); }

constexpr bool operator==(const SizeI& a, const SizeI& b) noexcept {
    return a.width == b.width && a.height == b.height;
}
constexpr bool operator!=(const SizeI& a, const SizeI& b) noexcept { return !(a == b); }

constexpr bool Contains(const RectI& r, PointI p) noexcept {
    return p.x >= r.x && p.y >= r.y && p.x < r.right() && p.y < r.bottom();
}

constexpr bool Contains(const RectI& outer, const RectI& inner) noexcept {
    if (inner.empty()) return true;
    return inner.x >= outer.x && inner.y >= outer.y && inner.right() <= outer.right() &&
           inner.bottom() <= outer.bottom();
}

inline RectI NormalizeRect(const RectI& r) noexcept {
    RectI out;
    out.x = std::min(r.x, r.x + r.width);
    out.y = std::min(r.y, r.y + r.height);
    out.width = std::abs(r.width);
    out.height = std::abs(r.height);
    return out;
}

// Returns the intersection of a and b (an empty rect when they do not overlap).
inline RectI IntersectRect(const RectI& a, const RectI& b) noexcept {
    if (a.empty() || b.empty()) return {};
    const int left = std::max(a.x, b.x);
    const int top = std::max(a.y, b.y);
    const int right = std::min(a.right(), b.right());
    const int bottom = std::min(a.bottom(), b.bottom());
    if (right <= left || bottom <= top) return {};
    return RectI{left, top, right - left, bottom - top};
}

// Smallest rect containing both inputs; empty rects are ignored.
inline RectI UnionRect(const RectI& a, const RectI& b) noexcept {
    if (a.empty()) return b;
    if (b.empty()) return a;
    const int left = std::min(a.x, b.x);
    const int top = std::min(a.y, b.y);
    const int right = std::max(a.right(), b.right());
    const int bottom = std::max(a.bottom(), b.bottom());
    return RectI{left, top, right - left, bottom - top};
}

inline int64_t IntersectionArea(const RectI& a, const RectI& b) noexcept {
    return IntersectRect(a, b).area();
}

// Bounding box of a set of rects (empty when the set is empty / all empty).
inline RectI BoundingBox(std::span<const RectI> rects) noexcept {
    RectI out{};
    bool any = false;
    for (const auto& r : rects) {
        if (r.empty()) continue;
        out = any ? UnionRect(out, r) : r;
        any = true;
    }
    return any ? out : RectI{};
}

// Rounds `value * numerator / denominator` to the nearest integer (half away
// from zero), with 64-bit intermediates.  This mirrors MulDiv's rounding, which
// is what the Win32 DPI helpers (`GetDpiForWindow` + MulDiv) effectively do.
inline int ScaleRound(int value, int numerator, int denominator) noexcept {
    if (denominator == 0) return 0;
    const int64_t n = static_cast<int64_t>(value) * static_cast<int64_t>(numerator);
    const int64_t d = static_cast<int64_t>(denominator);
    const int64_t rounded = n >= 0 ? (n + d / 2) / d : -((-n + d / 2) / d);
    return static_cast<int>(rounded);
}

inline int ClampInt(int value, int lo, int hi) noexcept {
    return std::clamp(value, lo, hi);
}

}  // namespace wp
