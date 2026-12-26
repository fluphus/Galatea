#include "pipeline/common.h"

#include <dxgitype.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace wp {
namespace {

std::mutex& LogMutex() {
    static std::mutex m;
    return m;
}

LogFn& LogSink() {
    static LogFn sink = [](LogLevel level, std::string_view message) {
        char prefix = 'I';
        switch (level) {
            case LogLevel::Debug: prefix = 'D'; break;
            case LogLevel::Info: prefix = 'I'; break;
            case LogLevel::Warning: prefix = 'W'; break;
            case LogLevel::Error: prefix = 'E'; break;
        }
        char buffer[2048];
        int written = _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "[wp:%c] %.*s\n", prefix,
                                  static_cast<int>(message.size()), message.data());
        if (written > 0) {
            OutputDebugStringA(buffer);
        }
    };
    return sink;
}

const char* HresultName(HRESULT hr) {
    switch (static_cast<unsigned long>(hr)) {
        case S_OK: return "S_OK";
        case E_INVALIDARG: return "E_INVALIDARG";
        case E_OUTOFMEMORY: return "E_OUTOFMEMORY";
        case E_NOTIMPL: return "E_NOTIMPL";
        case E_ACCESSDENIED: return "E_ACCESSDENIED";
        case E_FAIL: return "E_FAIL";
        case E_NOINTERFACE: return "E_NOINTERFACE";
        case DXGI_ERROR_DEVICE_REMOVED: return "DXGI_ERROR_DEVICE_REMOVED";
        case DXGI_ERROR_DEVICE_RESET: return "DXGI_ERROR_DEVICE_RESET";
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR: return "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
        case DXGI_ERROR_INVALID_CALL: return "DXGI_ERROR_INVALID_CALL";
        case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE: return "DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
        case DXGI_ERROR_SDK_COMPONENT_MISSING: return "DXGI_ERROR_SDK_COMPONENT_MISSING";
        case DXGI_ERROR_UNSUPPORTED: return "DXGI_ERROR_UNSUPPORTED";
        case DXGI_ERROR_WAIT_TIMEOUT: return "DXGI_ERROR_WAIT_TIMEOUT";
        case DXGI_ERROR_NOT_FOUND: return "DXGI_ERROR_NOT_FOUND";
        case HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED): return "ERROR_NOT_SUPPORTED";
        case HRESULT_FROM_WIN32(ERROR_INVALID_STATE): return "ERROR_INVALID_STATE";
        case HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND): return "ERROR_FILE_NOT_FOUND";
        default: return nullptr;
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// HrError / HRESULT helpers
// ---------------------------------------------------------------------------
HrError::HrError(HRESULT code, std::string message)
    : std::runtime_error(message + " (hr=" + FormatHr(code) + ")"), code_(code) {}

std::string FormatHr(HRESULT hr) {
    char buffer[32];
    _snprintf_s(buffer, sizeof(buffer), _TRUNCATE, "0x%08lX", static_cast<unsigned long>(hr));
    return std::string(buffer);
}

std::string HresultToString(HRESULT hr) {
    std::string result = FormatHr(hr);
    if (const char* name = HresultName(hr)) {
        result += " (";
        result += name;
        result += ")";
        return result;
    }

    wchar_t* system_text = nullptr;
    DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr), MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<wchar_t*>(&system_text), 0, nullptr);
    if (length && system_text) {
        std::wstring_view view(system_text, length);
        while (!view.empty() && (view.back() == L'\r' || view.back() == L'\n' || view.back() == L' ')) {
            view.remove_suffix(1);
        }
        result += " (";
        result += WideToUtf8(view);
        result += ")";
    }
    if (system_text) {
        LocalFree(system_text);
    }
    return result;
}

void CheckHr(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        throw HrError(hr, std::string("wp: ") + (what ? what : "HRESULT failure"));
    }
}

bool IsDeviceLost(HRESULT hr) {
    switch (static_cast<unsigned long>(hr)) {
        case DXGI_ERROR_DEVICE_REMOVED:
        case DXGI_ERROR_DEVICE_RESET:
        case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
            return true;
        default:
            return false;
    }
}

// ---------------------------------------------------------------------------
// Logging
// ---------------------------------------------------------------------------
void SetLogCallback(LogFn sink) {
    std::lock_guard<std::mutex> lock(LogMutex());
    LogSink() = std::move(sink);
}

void Log(LogLevel level, std::string_view message) {
    // Copy the sink under the lock so a concurrent SetLogCallback cannot race
    // with invocation; std::function copies are cheap here (low frequency).
    LogFn sink;
    {
        std::lock_guard<std::mutex> lock(LogMutex());
        sink = LogSink();
    }
    if (sink) {
        sink(level, message);
    }
}

std::string WideToUtf8(std::wstring_view text) {
    if (text.empty()) {
        return {};
    }
    int needed = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), result.data(),
                        needed, nullptr, nullptr);
    return result;
}

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------
RectU AlignRectToPixels(float left, float top, float width, float height) {
    RectU r;
    if (!(width > 0.0f) || !(height > 0.0f)) {
        return r;
    }
    int32_t l = static_cast<int32_t>(std::floor(left + 0.5f));
    int32_t t = static_cast<int32_t>(std::floor(top + 0.5f));
    int32_t w = static_cast<int32_t>(std::floor(width + 0.5f));
    int32_t h = static_cast<int32_t>(std::floor(height + 0.5f));
    if (w <= 0) w = 1;
    if (h <= 0) h = 1;
    r.left = static_cast<uint32_t>(std::max<int32_t>(l, 0));
    r.top = static_cast<uint32_t>(std::max<int32_t>(t, 0));
    r.right = static_cast<uint32_t>(std::max<int32_t>(l + w, 1));
    r.bottom = static_cast<uint32_t>(std::max<int32_t>(t + h, 1));
    return r;
}

bool RectContains(RectU outer, RectU inner) noexcept {
    return inner.left >= outer.left && inner.top >= outer.top && inner.right <= outer.right &&
           inner.bottom <= outer.bottom;
}

RectU RectIntersect(RectU a, RectU b) noexcept {
    RectU r;
    r.left = std::max(a.left, b.left);
    r.top = std::max(a.top, b.top);
    r.right = std::min(a.right, b.right);
    r.bottom = std::min(a.bottom, b.bottom);
    if (r.right < r.left || r.bottom < r.top) {
        r = RectU{};
    }
    return r;
}

// ---------------------------------------------------------------------------
// Timing
// ---------------------------------------------------------------------------
int64_t QpcFrequency() {
    static int64_t frequency = [] {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    return frequency;
}

int64_t QpcNow100ns() {
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    return detail::QpcTo100ns(now.QuadPart, QpcFrequency());
}

}  // namespace wp
