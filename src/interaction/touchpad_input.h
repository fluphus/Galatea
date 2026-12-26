#pragma once

#include <windows.h>

#include <cstddef>
#include <memory>
#include <optional>

namespace wlp::interaction::detail {

inline constexpr wchar_t kTouchpadStateProperty[] = L"WlpTouchpadStateV2";
enum class TouchpadState : ULONG_PTR {
    Offline = 1, Ready, Unavailable, Listening, Data, Decoded, Zoom
};

inline const char* TouchpadStateName(TouchpadState state) {
    switch (state) {
    case TouchpadState::Offline: return "off";
    case TouchpadState::Ready: return "ready";
    case TouchpadState::Unavailable: return "unavailable";
    case TouchpadState::Listening: return "armed";
    case TouchpadState::Data: return "raw";
    case TouchpadState::Decoded: return "decoded";
    case TouchpadState::Zoom: return "zoom";
    }
    return "unknown";
}

// Lives on the pointer router's message-pump thread. Only message dispatch
// calls the callbacks. Start, SetEnabled, and Stop do not call them.
class TouchpadInput {
public:
    using Hit = std::optional<std::size_t> (*)(void*, POINT);
    using Zoom = void (*)(void*, POINT, std::size_t, double);

    TouchpadInput();
    ~TouchpadInput();
    TouchpadInput(const TouchpadInput&) = delete;
    TouchpadInput& operator=(const TouchpadInput&) = delete;

    bool Start(void* context, Hit hit, Zoom zoom);
    void SetEnabled(bool enabled);
    bool ActiveGesture() const;
    TouchpadState State() const;
    void Stop();

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wlp::interaction::detail
