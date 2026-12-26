#pragma once

#include <windows.h>

#include <array>
#include <cstdint>
#include <optional>

namespace wlp::interaction::detail {

// A capture callback can arrive several mouse samples after the compositor
// produced its texture. Only match positions confirmed before that frame.
// All points are game pixels, local to this one hover, never persisted.
class CursorTimeline {
public:
    static int64_t Stamp() {
        static const auto frequency = [] {
            LARGE_INTEGER rate{};
            ::QueryPerformanceFrequency(&rate);
            return rate.QuadPart;
        }();
        LARGE_INTEGER time{};
        if (!frequency || !::QueryPerformanceCounter(&time)) return 0;
        constexpr int64_t second = 10000000;
        return (time.QuadPart / frequency) * second + (time.QuadPart % frequency) * second / frequency;
    }

    void Record(POINT point, int64_t stamp) {
        entries_[next_] = {point, stamp};
        next_ = (next_ + 1) % entries_.size();
        if (count_ < entries_.size()) ++count_;
    }

    std::optional<POINT> At(int64_t frame) const {
        auto index = next_;
        for (std::size_t i = 0; i < count_; ++i) {
            index = index ? index - 1 : entries_.size() - 1;
            const auto& entry = entries_[index];
            if (frame <= 0 || entry.stamp <= frame) return entry.point;
        }
        return std::nullopt;
    }

private:
    struct Entry {
        POINT point{};
        int64_t stamp = 0;
    };
    std::array<Entry, 12> entries_{};
    std::size_t next_ = 0, count_ = 0;
};

}  // namespace wlp::interaction::detail
