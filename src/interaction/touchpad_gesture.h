#pragma once

#include <windows.h>

#include <array>
#include <cstddef>
#include <optional>
#include <span>

namespace wlp::interaction::detail {

struct TouchpadContact {
    unsigned id;
    double x;
    double y;
    bool tip;
    bool confident;
};

struct TouchpadPacket {
    unsigned scan;
    unsigned total;
    std::span<const TouchpadContact> slots;
    bool clicked;
};

struct TouchpadTarget {
    POINT screen;
    std::size_t tile;
};

struct TouchpadOptions {
    bool pan = true;
    bool pinch = true;
    bool reversed_scroll = false;
};

struct TouchpadZoom {
    TouchpadTarget target;
    double wheel_delta;
};

class TouchpadGesture {
public:
    void Reset();
    bool Tracking() const;
    std::optional<TouchpadZoom> Feed(const TouchpadPacket& packet, TouchpadTarget target,
                                     TouchpadOptions options);

private:
    struct Motion {
        unsigned first;
        unsigned second;
        double x;
        double y;
        double span;
    };
    enum class Kind { Undecided, Horizontal, Vertical, Pinch };

    void ResetMotion();
    std::optional<TouchpadZoom> Complete(TouchpadTarget target, TouchpadOptions options);

    std::array<TouchpadContact, 5> contacts_{};
    std::size_t expected_ = 0;
    std::size_t collected_ = 0;
    unsigned scan_ = 0;
    bool blocked_ = false;
    std::optional<TouchpadTarget> target_;
    Motion start_{};
    Motion previous_{};
    Kind kind_ = Kind::Undecided;
};

}  // namespace wlp::interaction::detail
