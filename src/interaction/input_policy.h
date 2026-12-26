#pragma once

#include <string_view>

namespace wlp::interaction {

// A per-target contract. The hook consumes a copy and never looks up titles,
// files or installation data. Only native code can opt into popup routing.
using PopupClassFilter = bool (*)(std::wstring_view) noexcept;

struct InputPolicy {
    bool focus_notifications = false;
    bool hover = false;
    PopupClassFilter popup_class = nullptr;
    // A reviewed, invisible player may also require a WM_ACTIVATE pair.
    bool window_activation = false;
    // The client draws a software pointer with a top-left hotspot on hover.
    // Only a native adapter can request the fresh-frame comparison.
    bool cursor_appears_on_hover = false;
    // Keep the non-stealing activation notifications active for the entire
    // visible wallpaper interval so games that throttle unfocused rendering
    // (such as BD2) stay at normal frame rate without taking OS foreground.
    bool keep_active = false;
    bool operator==(const InputPolicy&) const = default;
};

}  // namespace wlp::interaction
