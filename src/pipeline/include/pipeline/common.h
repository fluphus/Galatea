// Wallpaper pipeline - shared fundamentals.
//
// Module: src/pipeline (standalone, mergeable into the host project).
//
// This header intentionally keeps to the Windows SDK plus WRL ComPtr; the
// Windows.Graphics.Capture wrapper is the only C++/WinRT consumer and is
// isolated in wgc_capture.h.
#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <string_view>

#include <wrl/client.h>

namespace wp {

// ---------------------------------------------------------------------------
// Smart pointer
// ---------------------------------------------------------------------------
// WRL's ComPtr is used for all D3D11 / DXGI / DComp COM objects. It can also
// hold classic COM interfaces exposed by the C++/WinRT interop layer.
template <typename T>
using ComPtr = Microsoft::WRL::ComPtr<T>;

template <typename T>
T* AddrOf(ComPtr<T>& p) noexcept {
    p.Reset();
    return p.GetAddressOf();
}

// ---------------------------------------------------------------------------
// HRESULT plumbing
// ---------------------------------------------------------------------------
class HrError : public std::runtime_error {
public:
    HrError(HRESULT code, std::string message);
    HRESULT code() const noexcept { return code_; }

private:
    HRESULT code_;
};

std::string HresultToString(HRESULT hr);

// Throws wp::HrError on failure.
void CheckHr(HRESULT hr, const char* what);

// Returns true for the device-loss family; used by the compose loop to trigger
// the §3.9 recovery path instead of crashing.
bool IsDeviceLost(HRESULT hr);

// ---------------------------------------------------------------------------
// Logging (optional integration hook)
// ---------------------------------------------------------------------------
enum class LogLevel : int { Debug = 0, Info = 1, Warning = 2, Error = 3 };

using LogFn = std::function<void(LogLevel, std::string_view)>;

// Replaces the sink. Default sink prints to OutputDebugStringA.
// Thread-safe; may be called from WGC callback threads.
void SetLogCallback(LogFn sink);
void Log(LogLevel level, std::string_view message);

// Small formatting helpers (no <format> dependency; MSVC 17.10+ is not assumed).
std::string FormatHr(HRESULT hr);
std::string WideToUtf8(std::wstring_view text);

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
struct SizeU {
    uint32_t width = 0;
    uint32_t height = 0;
};

inline bool operator==(SizeU a, SizeU b) noexcept {
    return a.width == b.width && a.height == b.height;
}
inline bool operator!=(SizeU a, SizeU b) noexcept { return !(a == b); }
inline bool Empty(SizeU s) noexcept { return s.width == 0 || s.height == 0; }

// Half-open integer rectangle in pixels: [left, right) x [top, bottom).
struct RectU {
    uint32_t left = 0;
    uint32_t top = 0;
    uint32_t right = 0;
    uint32_t bottom = 0;

    uint32_t width() const noexcept { return right > left ? right - left : 0; }
    uint32_t height() const noexcept { return bottom > top ? bottom - top : 0; }
    bool empty() const noexcept { return width() == 0 || height() == 0; }
};

// Half-open float rectangle in texel/pixel coordinates.
struct RectF {
    float left = 0.0f;
    float top = 0.0f;
    float right = 0.0f;
    float bottom = 0.0f;

    float width() const noexcept { return right > left ? right - left : 0.0f; }
    float height() const noexcept { return bottom > top ? bottom - top : 0.0f; }
    bool empty() const noexcept { return width() <= 0.0f || height() <= 0.0f; }
};

// Snaps a float rectangle to integer pixels by flooring left/top and using
// round()-of-extent semantics; keeps a non-empty 1px minimum when needed.
// Layout code must use this so tiles land on physical pixel boundaries
// (spec: "tile 目标矩形 floor 到整数物理像素").
RectU AlignRectToPixels(float left, float top, float width, float height);

// Intersection / containment helpers.
bool RectContains(RectU outer, RectU inner) noexcept;
RectU RectIntersect(RectU a, RectU b) noexcept;

// ---------------------------------------------------------------------------
// Timing
// ---------------------------------------------------------------------------
// QPC -> 100ns units. WGC frame timestamps (SystemRelativeTime) are also in
// 100ns units, so latency statistics can use a single unit.
int64_t QpcNow100ns();
int64_t QpcFrequency();

namespace detail {
// Multiplying the full counter first overflows after about 25.6 hours at
// 10 MHz. Convert only the subsecond remainder via multiplication.
constexpr int64_t QpcTo100ns(int64_t ticks, int64_t frequency) noexcept {
    constexpr int64_t units = 10000000;
    if (frequency <= 0) return 0;
    return (ticks / frequency) * units + ((ticks % frequency) * units) / frequency;
}
}  // namespace detail

}  // namespace wp
