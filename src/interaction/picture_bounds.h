#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>

namespace wlp::interaction::detail {

// Layout and projection use the whole signed picture. Only the canvas
// region and the final raster pass are clipped to the monitor.
inline RECT VisiblePart(RECT picture, SIZE canvas) {
    const RECT bounds{0, 0, canvas.cx, canvas.cy};
    RECT result{};
    ::IntersectRect(&result, &picture, &bounds);
    return result;
}

inline bool FitsPicture(RECT r, SIZE canvas) {
    const auto w = static_cast<int64_t>(r.right) - r.left;
    const auto h = static_cast<int64_t>(r.bottom) - r.top;
    return w > 0 && h > 0 && w <= canvas.cx && h <= canvas.cy &&
           r.right > 0 && r.bottom > 0 && r.left < canvas.cx && r.top < canvas.cy;
}

// Keep enough of each axis to grab the body beyond the 24-DIP resize corners.
inline LONG GrabSize(LONG length, UINT dpi) {
    return std::min(length, std::max<LONG>(1, ::MulDiv(36, dpi ? static_cast<int>(dpi) : 96, 96)));
}

inline RECT ReachablePicture(RECT r, SIZE canvas, UINT dpi) {
    if (canvas.cx <= 0 || canvas.cy <= 0) return {};
    const auto length = [](LONG a, LONG b, LONG max_len) {
        return static_cast<LONG>(std::clamp<int64_t>(static_cast<int64_t>(b) - a, 1, max_len));
    };
    const LONG w = length(r.left, r.right, canvas.cx);
    const LONG h = length(r.top, r.bottom, canvas.cy);
    const LONG x = GrabSize(w, dpi), y = GrabSize(h, dpi);
    const LONG left = std::clamp(r.left, x - w, canvas.cx - x);
    const LONG top = std::clamp(r.top, y - h, canvas.cy - y);
    return {left, top, left + w, top + h};
}

}  // namespace wlp::interaction::detail
