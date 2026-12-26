#include "pointer_geometry.h"
#include "picture_bounds.h"

#include <dwmapi.h>

#include <algorithm>
#include <cmath>
#include <limits>

namespace wlp::interaction::detail {
namespace {

SIZE Dimensions(RECT rect) {
    return {rect.right - rect.left, rect.bottom - rect.top};
}

LONG BoundedPixel(double value) {
    return static_cast<LONG>(std::clamp(value, static_cast<double>(LONG_MIN),
                                      static_cast<double>(LONG_MAX)));
}

LONG ScalePixel(LONG coordinate, LONG from_origin, LONG from_extent, LONG to_extent,
                double offset = 0) {
    return BoundedPixel(std::floor((static_cast<double>(coordinate) - from_origin + offset) *
                                   to_extent / from_extent));
}

LONG Dips(LONG value, UINT dpi) {
    return ::MulDiv(value, static_cast<int>(dpi), USER_DEFAULT_SCREEN_DPI);
}

LONG FirstEdge(LONG first, LONG last, LONG length, int direction) {
    if (direction > 0) return first;
    if (direction < 0) return last - length;
    return std::lround((static_cast<double>(first) + last - length) / 2);
}

}  // namespace

bool SameRect(const RECT& a, const RECT& b) {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool SameSize(SIZE a, SIZE b) {
    return a.cx == b.cx && a.cy == b.cy;
}

bool Positive(RECT rect) {
    return rect.right > rect.left && rect.bottom > rect.top;
}

bool Positive(SIZE size) {
    return size.cx > 0 && size.cy > 0;
}

bool Contains(RECT rect, POINT point) {
    return point.x >= rect.left && point.x < rect.right &&
           point.y >= rect.top && point.y < rect.bottom;
}

std::optional<WindowClient> ReadWindowClient(HWND hwnd) {
    const auto awareness = ::GetWindowDpiAwarenessContext(hwnd);
    if (awareness == nullptr) return std::nullopt;

    // The hook thread is per-monitor aware. Query the screen rectangle in
    // physical pixels directly so parked, off-screen windows work too.
    WINDOWINFO physical{};
    physical.cbSize = sizeof(physical);
    if (!::GetWindowInfo(hwnd, &physical) || !Positive(physical.rcClient)) return std::nullopt;
    // A PM-aware client already uses physical pixels. Resolve its origin,
    // size and RTL bit from one snapshot, even if a move is in flight.
    if (::GetAwarenessFromDpiAwarenessContext(awareness) == DPI_AWARENESS_PER_MONITOR_AWARE) {
        return WindowClient{physical.rcClient, Dimensions(physical.rcClient),
                            {physical.rcClient.left, physical.rcClient.top},
                            (physical.dwExStyle & WS_EX_LAYOUTRTL) != 0};
    }
    RECT native{};
    WINDOWINFO logical{};
    logical.cbSize = sizeof(logical);
    {
        const DpiContext dpi(awareness);
        if (!dpi || !::GetClientRect(hwnd, &native) || !Positive(native) ||
            !::GetWindowInfo(hwnd, &logical)) return std::nullopt;
    }
    const POINT origin{logical.rcClient.left, logical.rcClient.top};
    return WindowClient{physical.rcClient, Dimensions(native), origin,
                        (physical.dwExStyle & WS_EX_LAYOUTRTL) != 0};
}

std::optional<SourceMapping> ReadSourceMapping(HWND hwnd, SIZE source) {
    if (!Positive(source) || ::IsIconic(hwnd)) return std::nullopt;
    const auto client = ReadWindowClient(hwnd);
    if (!client) return std::nullopt;

    // For a full-client frame the two origins cancel. DWM's last composited
    // frame can still describe the previous position during a window move.
    // Combining it with the new client would offset or drop a real click.
    if (SameSize(Dimensions(client->physical), source)) return SourceMapping{client->physical, *client};

    // A WGC frame is a physical pixel image of the window. Match the actual
    // committed frame dimensions before choosing its origin. During a resize
    // there can be an old frame on screen beside newer HWND geometry.
    RECT frame{};
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS,
                                          &frame, sizeof(frame))) &&
        SameSize(Dimensions(frame), source)) return SourceMapping{frame, *client};

    RECT window{};
    if (::GetWindowRect(hwnd, &window) && SameSize(Dimensions(window), source)) {
        return SourceMapping{window, *client};
    }
    return std::nullopt;
}

std::optional<MessagePoint> MapPoint(POINT canvas_point, RECT drawn, const SourceMapping& source,
                                     bool captured) {
    if (!captured && !Contains(drawn, canvas_point)) return std::nullopt;
    if (!Positive(drawn) || !Positive(source.capture) || !Positive(source.client.physical) ||
        !Positive(source.client.logical)) return std::nullopt;

    const SIZE drawn_size = Dimensions(drawn);
    const SIZE capture_size = Dimensions(source.capture);
    // The renderer evaluates each destination pixel at its center. Do not
    // add another half pixel when converting the resulting source pixel to DIPs.
    const POINT physical{
        BoundedPixel(static_cast<double>(source.capture.left) +
                     ScalePixel(canvas_point.x, drawn.left, drawn_size.cx, capture_size.cx, 0.5)),
        BoundedPixel(static_cast<double>(source.capture.top) +
                     ScalePixel(canvas_point.y, drawn.top, drawn_size.cy, capture_size.cy, 0.5)),
    };
    if (!captured && !Contains(source.client.physical, physical)) return std::nullopt;

    const SIZE physical_client = Dimensions(source.client.physical);
    const POINT logical{
        ScalePixel(physical.x, source.client.physical.left, physical_client.cx,
                   source.client.logical.cx),
        ScalePixel(physical.y, source.client.physical.top, physical_client.cy,
                   source.client.logical.cy),
    };
    const POINT client{
        source.client.rtl ? BoundedPixel(static_cast<double>(source.client.logical.cx) - 1 - logical.x)
                          : logical.x,
        logical.y,
    };
    const POINT screen{
        BoundedPixel(static_cast<double>(source.client.logical_screen_origin.x) + logical.x),
        BoundedPixel(static_cast<double>(source.client.logical_screen_origin.y) + logical.y),
    };
    const POINT frame{
        BoundedPixel(static_cast<double>(physical.x) - source.capture.left),
        BoundedPixel(static_cast<double>(physical.y) - source.capture.top),
    };
    return MessagePoint{client, screen, frame};
}

std::optional<LPARAM> PackPoint(POINT point) {
    constexpr LONG min = std::numeric_limits<SHORT>::min();
    constexpr LONG max = std::numeric_limits<SHORT>::max();
    if (point.x < min || point.x > max || point.y < min || point.y > max) return std::nullopt;
    return MAKELPARAM(static_cast<WORD>(point.x), static_cast<WORD>(point.y));
}

std::optional<std::size_t> HitTile(std::span<const RECT> tiles, POINT point) {
    for (std::size_t count = tiles.size(); count > 0; --count) {
        if (Contains(tiles[count - 1], point)) return count - 1;
    }
    return std::nullopt;
}

ResizeEdges HitEdges(RECT hit, POINT point, UINT dpi) {
    const SIZE size = Dimensions(hit);
    const LONG edge_x = std::clamp(Dips(14, dpi), 1L, std::max(1L, size.cx / 4));
    const LONG edge_y = std::clamp(Dips(14, dpi), 1L, std::max(1L, size.cy / 4));
    const LONG corner_x = std::clamp(Dips(24, dpi), edge_x, std::max(edge_x, size.cx / 3));
    const LONG corner_y = std::clamp(Dips(24, dpi), edge_y, std::max(edge_y, size.cy / 3));
    const int horizontal = point.x - hit.left < corner_x ? -1 :
                           hit.right - point.x <= corner_x ? 1 : 0;
    const int vertical = point.y - hit.top < corner_y ? -1 :
                         hit.bottom - point.y <= corner_y ? 1 : 0;
    if (horizontal && vertical) return {horizontal, vertical};
    if (point.x - hit.left < edge_x) return {-1, 0};
    if (hit.right - point.x <= edge_x) return {1, 0};
    if (point.y - hit.top < edge_y) return {0, -1};
    if (hit.bottom - point.y <= edge_y) return {0, 1};
    return {};
}

RECT DragTile(RECT original, RECT hit, POINT start, POINT point, ResizeEdges edges,
              SIZE canvas, UINT dpi) {
    const SIZE size = Dimensions(original);
    if (!Positive(size) || !Positive(canvas) || !Positive(hit)) return original;
    const double dx = static_cast<double>(point.x) - start.x;
    const double dy = static_cast<double>(point.y) - start.y;
    if (dx == 0 && dy == 0) return original;

    if (!edges.horizontal && !edges.vertical) {
        const LONG left = std::clamp(BoundedPixel(original.left + dx), -size.cx, canvas.cx);
        const LONG top = std::clamp(BoundedPixel(original.top + dy), -size.cy, canvas.cy);
        return ReachablePicture({left, top, left + size.cx, top + size.cy}, canvas, dpi);
    }

    const double maximum = std::min(static_cast<double>(canvas.cx) / size.cx,
                                    static_cast<double>(canvas.cy) / size.cy);
    const double minimum_width = std::min(static_cast<double>(Dips(120, dpi)),
                                          static_cast<double>(size.cx));
    const double minimum_height = std::min(static_cast<double>(Dips(68, dpi)),
                                           static_cast<double>(size.cy));
    const double minimum = std::min(maximum, std::max(minimum_width / size.cx,
                                                      minimum_height / size.cy));
    const double direction_x = edges.horizontal * static_cast<double>(Dimensions(hit).cx);
    const double direction_y = edges.vertical * static_cast<double>(Dimensions(hit).cy);
    const double delta = (dx * direction_x + dy * direction_y) /
                         (direction_x * direction_x + direction_y * direction_y);
    const double scale = std::clamp(1.0 + delta, minimum, maximum);
    const LONG width = std::clamp(static_cast<LONG>(std::lround(size.cx * scale)), 1L, canvas.cx);
    const LONG height = std::clamp(static_cast<LONG>(std::lround(size.cy * scale)), 1L, canvas.cy);
    const LONG left = FirstEdge(original.left, original.right, width, edges.horizontal);
    const LONG top = FirstEdge(original.top, original.bottom, height, edges.vertical);
    return ReachablePicture({left, top, left + width, top + height}, canvas, dpi);
}

PreciseRect PreciseTile(RECT rect) {
    const SIZE size = Dimensions(rect);
    return {static_cast<double>(rect.left), static_cast<double>(rect.top),
            static_cast<double>(size.cx), static_cast<double>(size.cy)};
}

PreciseRect ZoomTile(PreciseRect tile, RECT original, POINT anchor, double wheel_delta,
                     SIZE canvas, UINT dpi) {
    const SIZE original_size = Dimensions(original);
    if (tile.width <= 0 || tile.height <= 0 || !Positive(original_size) || !Positive(canvas)) {
        return tile;
    }
    const double max_scale = std::min(canvas.cx / tile.width, canvas.cy / tile.height);
    const double min_width = std::min(Dips(120, dpi), original_size.cx);
    const double min_height = std::min(Dips(68, dpi), original_size.cy);
    const double min_scale = std::min(max_scale, std::max(min_width / tile.width,
                                                          min_height / tile.height));
    const double scale = std::clamp(std::pow(1.12, wheel_delta / WHEEL_DELTA),
                                    min_scale, max_scale);
    const double x = anchor.x + 0.5;
    const double y = anchor.y + 0.5;
    const double width = std::min(tile.width * scale, static_cast<double>(canvas.cx));
    const double height = std::min(tile.height * scale, static_cast<double>(canvas.cy));
    const double left = x - (x - tile.left) * scale;
    const double top = y - (y - tile.top) * scale;
    const double gx = std::min(width, static_cast<double>(GrabSize(canvas.cx, dpi)));
    const double gy = std::min(height, static_cast<double>(GrabSize(canvas.cy, dpi)));
    return {std::clamp(left, gx - width, canvas.cx - gx),
            std::clamp(top, gy - height, canvas.cy - gy), width, height};
}

RECT RoundTile(PreciseRect tile, SIZE canvas) {
    if (!Positive(canvas)) return {};
    const LONG left = std::lround(tile.left);
    const LONG top = std::lround(tile.top);
    const LONG width = std::clamp(std::lround(tile.width), 1L, canvas.cx);
    const LONG height = std::clamp(std::lround(tile.height), 1L, canvas.cy);
    return {left, top, left + width, top + height};
}

}  // namespace wlp::interaction::detail
