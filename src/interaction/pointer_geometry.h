#pragma once

#include <windows.h>

#include <cstddef>
#include <optional>
#include <span>

namespace wlp::interaction::detail {

class DpiContext {
public:
    explicit DpiContext(DPI_AWARENESS_CONTEXT context = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
        : previous_(::SetThreadDpiAwarenessContext(context)) {}
    ~DpiContext() {
        if (previous_ != nullptr) ::SetThreadDpiAwarenessContext(previous_);
    }
    DpiContext(const DpiContext&) = delete;
    DpiContext& operator=(const DpiContext&) = delete;
    explicit operator bool() const { return previous_ != nullptr; }

private:
    DPI_AWARENESS_CONTEXT previous_;
};

bool SameRect(const RECT& a, const RECT& b);
bool SameSize(SIZE a, SIZE b);
bool Positive(RECT rect);
bool Positive(SIZE size);
bool Contains(RECT rect, POINT point);

struct WindowClient {
    RECT physical;
    SIZE logical;
    POINT logical_screen_origin;
    bool rtl;
};
std::optional<WindowClient> ReadWindowClient(HWND hwnd);

struct SourceMapping {
    RECT capture;
    WindowClient client;
};
std::optional<SourceMapping> ReadSourceMapping(HWND hwnd, SIZE source);

struct MessagePoint {
    POINT client;
    POINT screen;
    POINT frame;  // Physical WGC pixels, independent of client DPI and input normalization.
};
std::optional<MessagePoint> MapPoint(POINT canvas_point, RECT drawn, const SourceMapping& source,
                                     bool captured);
std::optional<LPARAM> PackPoint(POINT point);
std::optional<std::size_t> HitTile(std::span<const RECT> tiles, POINT point);

struct ResizeEdges {
    int horizontal = 0;
    int vertical = 0;
};
ResizeEdges HitEdges(RECT hit, POINT point, UINT dpi);
RECT DragTile(RECT original, RECT hit, POINT start, POINT point,
              ResizeEdges edges, SIZE canvas, UINT dpi);

struct PreciseRect {
    double left;
    double top;
    double width;
    double height;
};
PreciseRect PreciseTile(RECT rect);
PreciseRect ZoomTile(PreciseRect tile, RECT original, POINT anchor, double wheel_delta,
                     SIZE canvas, UINT dpi);
RECT RoundTile(PreciseRect tile, SIZE canvas);

}  // namespace wlp::interaction::detail
