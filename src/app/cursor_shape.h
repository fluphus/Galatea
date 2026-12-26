#pragma once

#include <windows.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <optional>

namespace wlp::app::cursor_detail {

enum class EntryQuality { None, Weak, Clear };

// Keep only high-contrast edge directions, never game images. Four signed
// planes prevent a plain line or a uniformly flashing panel from qualifying.
struct Edges {
  static constexpr int extent = 64;
  static constexpr int hotspot = 18;
  using Plane = std::array<uint64_t, extent>;
  std::array<Plane, 4> bits{};
  RECT coverage{0, 0, extent, extent};

  static Edges Read(const uint8_t* base, size_t stride, RECT valid = {0, 0, extent, extent},
                    int contrast = 62) {
    Edges result;
    result.coverage = valid;
    const auto light = [](const uint8_t* p) { return (p[0] + 2 * p[1] + p[2]) / 4; };
    // Both neighbors must have been copied this frame. Padding in a
    // partially covered staging lane can still contain older pixels.
    for (LONG y = valid.top + 1; y < valid.bottom - 1; ++y) {
      for (LONG x = valid.left + 1; x < valid.right - 1; ++x) {
        const auto* p = base + y * stride + x * 4;
        const int dx = light(p + 4) - light(p - 4);
        const int dy = light(p + stride) - light(p - stride);
        const auto bit = uint64_t{1} << x;
        if (std::abs(dx) >= contrast) result.bits[dx < 0 ? 0 : 1][y] |= bit;
        if (std::abs(dy) >= contrast) result.bits[dy < 0 ? 2 : 3][y] |= bit;
      }
    }
    return result;
  }

  // In a very busy patch, unrelated pixels can agree by chance.
  int Count() const {
    int count = 0;
    for (const auto& plane : bits)
      for (auto row : plane) count += std::popcount(row);
    return count;
  }

  bool Distinct() const {
    uint64_t rows = 0, columns = 0;
    int total = 0, center = 0;
    int axes[2]{};
    for (int p = 0; p < 4; ++p) {
      const auto& plane = bits[p];
      int count = 0;
      for (int y = 1; y < extent - 1; ++y) {
        if (!plane[y]) continue;
        count += std::popcount(plane[y]);
        columns |= plane[y];
        rows |= uint64_t{1} << y;
        if (std::abs(y - hotspot) <= 12)
          center += std::popcount(plane[y] & (((uint64_t{1} << 25) - 1) << (hotspot - 12)));
      }
      axes[p / 2] += count;
      total += count;
    }
    return axes[0] >= 12 && axes[1] >= 12 && total >= 66 && center >= 16 && std::popcount(columns) >= 9 &&
           std::popcount(rows) >= 9;
  }

  // A native profile can attest that its pointer appears at the start
  // of a hover. Require the new strokes to start at the hotspot, with
  // very little material above or to its left (e.g. a panel or a halo).
  EntryQuality EntryStrength() const {
    constexpr auto tip = ((uint64_t{1} << 21) - 1) << (hotspot - 10);
    constexpr auto left = (uint64_t{1} << (hotspot - 5)) - 1;
    int near_tip = 0, behind = 0, total = 0;
    for (const auto& plane : bits)
      for (int y = 1; y < extent - 1; ++y) {
        const auto row = plane[y];
        if (!row) continue;
        total += std::popcount(row);
        if (std::abs(y - hotspot) <= 10) near_tip += std::popcount(row & tip);
        behind += std::popcount(y < hotspot - 5 ? row : row & left);
      }
    // On dark scenes only the inner contour may be visible near the tip.
    if (near_tip < 6 || behind * 6 > total || !Distinct()) return EntryQuality::None;
    // A clear tip and a sparse outline can be compared while in flight.
    // A weak outline must still pass the stationary check.
    if (near_tip >= 14 && total >= 96 && total <= 640 && behind * 12 <= total) return EntryQuality::Clear;
    return EntryQuality::Weak;
  }

  // The same edges must follow the hotspot AND disappear from the old
  // location in this frame. Identical toolbar icons therefore cannot train it.
  Edges Moved(const Edges& next, const Edges& old_location) const {
    Edges common;
    for (int p = 0; p < 4; ++p)
      for (int y = 1; y < extent - 1; ++y)
        common.bits[p][y] = bits[p][y] & next.bits[p][y] & ~old_location.bits[p][y];
    return common;
  }

  // While the mouse is moving, the client's rendered hotspot may be
  // between two confirmed positions. Find one rigid translation for the
  // whole outline, not an independent tolerance for every stroke. Only
  // used while acquiring a new pointer and centering it at the first stop.
  std::optional<POINT> AlignTo(const Edges& next, int minimum) const {
    constexpr int radius = 12;
    int best = minimum - 1;
    std::optional<POINT> found;
    for (int dy = -radius; dy <= radius; ++dy) {
      const int top = std::max(1, 1 - dy), bottom = std::min(extent - 1, extent - 1 - dy);
      for (int dx = -radius; dx <= radius; ++dx) {
        int count = 0;
        for (int p = 0; p < 4; ++p)
          for (int y = top; y < bottom; ++y) {
            const auto row = bits[p][y];
            if (row) count += std::popcount((dx < 0 ? row >> -dx : row << dx) & next.bits[p][y + dy]);
          }
        if (count > best) {
          best = count;
          found = POINT{dx, dy};
        }
      }
    }
    return found;
  }

  Edges Translate(POINT delta) const {
    Edges shifted;
    constexpr uint64_t interior = (uint64_t{1} << (extent - 1)) - 2;
    for (int p = 0; p < 4; ++p)
      for (int y = 1; y < extent - 1; ++y) {
        const auto row = bits[p][y];
        const auto dest = y + delta.y;
        if (row && dest > 0 && dest < extent - 1)
          shifted.bits[p][dest] = (delta.x < 0 ? row >> -delta.x : row << delta.x) & interior;
      }
    return shifted;
  }

  // An outlined cursor can lose its outer contour when the background
  // changes color. Prefer strokes bracketed by other edges on both sides
  // of the same scanline. A plain, unoutlined cursor keeps its full shape.
  Edges Interior() const {
    Edges core;
    Plane above{};
    uint64_t before = 0, after = 0;
    for (int y = 2; y < extent; ++y) {
      before |= bits[2][y - 2] | bits[3][y - 2];
      above[y] = before;
    }
    for (int y = extent - 2; y > 0; --y) {
      if (y + 2 < extent) after |= bits[2][y + 2] | bits[3][y + 2];
      const auto vertical = above[y] & after;
      const uint64_t row = bits[0][y] | bits[1][y];
      if (row) {
        const int left = std::countr_zero(row) + 2;
        const int right = extent - std::countl_zero(row) - 2;
        if (right > left) {
          const auto horizontal = (uint64_t{1} << right) - (uint64_t{1} << left);
          for (int p : {0, 1}) core.bits[p][y] = bits[p][y] & horizontal;
        }
      }
      for (int p : {2, 3}) core.bits[p][y] = bits[p][y] & vertical;
    }
    return core.Distinct() ? core : *this;
  }

  // A subpixel conversion can shift the whole sprite by one source pixel.
  // Use one translation for the entire shape, never one per edge.
  bool Matches(const Edges& current, bool strict_low_contrast = false) const {
    // Near a boundary, compare only reference edges the frame could
    // observe. A sliver or a blank strip must never qualify on its own.
    const RECT area = current.coverage;
    if (area.right - area.left < 3 || area.bottom - area.top < 3) return false;
    const auto columns = (uint64_t{1} << (area.right - 1)) - (uint64_t{1} << (area.left + 1));
    int visible = 0;
    for (const auto& plane : bits)
      for (LONG y = area.top + 1; y < area.bottom - 1; ++y) visible += std::popcount(plane[y] & columns);
    const bool clipped =
        area.left > 0 || area.top > 0 || area.right < extent || area.bottom < extent;
    const int min_edges = (!strict_low_contrast && clipped) ? 14 : 24;
    if (visible < min_edges) return false;
    const int ratio = strict_low_contrast ? 72 : (clipped && visible < 24 ? 78 : 60);
    const int threshold = std::max(strict_low_contrast ? 28 : min_edges,
                                   (visible * ratio + 99) / 100);
    const int min_axis = strict_low_contrast ? 6 : 4;
    for (int dy : {0, -1, 1}) {
      int axes[2][3]{};
      for (int p = 0; p < 4; ++p)
        for (int y = 1; y < extent - 1; ++y) {
          auto& same = axes[p / 2];
          const auto wanted = bits[p][y];
          if (!wanted) continue;
          const auto row = current.bits[p][y + dy];
          same[0] += std::popcount(wanted & row);
          same[1] += std::popcount(wanted & (row << 1));
          same[2] += std::popcount(wanted & (row >> 1));
        }
      for (int dx = 0; dx < 3; ++dx) {
        const int x = axes[0][dx], y = axes[1][dx];
        if (x >= min_axis && y >= min_axis && x + y >= threshold) return true;
      }
    }
    return false;
  }
};

inline int Distance(POINT a, POINT b) { return std::max(std::abs(a.x - b.x), std::abs(a.y - b.y)); }

struct EntryObservation {
  Edges strokes;
  POINT at;
  EntryQuality strength;
};

class CursorShape {
 public:
  // A missed local sample while in motion is inconclusive. Only recheck
  // a previously verified cursor. A similar-looking icon elsewhere may
  // never teach, activate or revive a game cursor.
  const Edges* Review(POINT at, bool moving, ULONGLONG stamp) {
    if (!shown_ || !next_review_ || stamp < next_review_) return nullptr;
    if (!moving && last_ && Distance(*last_, at) <= 2) return nullptr;
    next_review_ = stamp + kReviewMs;
    return &shape_;
  }

  bool CheckStop(const Edges& current, ULONGLONG stamp) const {
    return shown_ && stamp - settled_since_ >= kSettleMs && !shape_.Matches(current);
  }

  bool OnTrail(const Edges& patch) const {
    if (shape_.Matches(patch)) return true;
    // Between two input samples the client can have rasterized the
    // pointer a few pixels off either stop. Require the same signed edges.
    return patch.Distinct() && shape_.AlignTo(patch, (shape_.Count() * 7 + 9) / 10).has_value();
  }

  bool Observe(POINT at, const Edges& current, const Edges& previous, ULONGLONG stamp, bool moving,
               std::optional<bool> elsewhere, const EntryObservation* entry = nullptr,
               bool on_trail = false, const Edges* low_contrast_current = nullptr) {
    const bool moved = moving || !last_ || Distance(*last_, at) > 2;
    if (moved) settled_since_ = stamp;
    last_ = at;
    if (known_) {
      const auto quiet = stamp - settled_since_;
      if (shape_.Matches(current) ||
          (low_contrast_current && shape_.Matches(*low_contrast_current, true))) {
        if (quiet >= 125) centering_ = false;
        return Confirm(stamp);
      }
      if (on_trail || (moved && shape_.Matches(previous))) return Confirm(stamp);
      if (quiet >= kSettleMs) {
        // This moves only the learned outline, never the routed point.
        if (centering_ && current.Distinct()) {
          const auto delta = shape_.AlignTo(current, (shape_.Count() * 7 + 9) / 10);
          if (delta) {
            auto centered = shape_.Translate(*delta);
            if (centered.Distinct() && centered.Matches(current)) {
              shape_ = centered;
              if (quiet >= 125) centering_ = false;
              return Confirm(stamp);
            }
          }
        }
        return Hide();
      }
      if (!shown_) return false;
      if (elsewhere.has_value()) {
        if (*elsewhere) return Confirm(stamp);
        if (++misses_ >= 2) return Hide();
      }
      if (!next_review_) next_review_ = stamp + kReviewMs;
      return true;
    }

    if (!entry) {
      // A fast sweep can skip the hotspot between two samples. Only
      // a change in its actual screen position may bridge that gap.
      if (!moving || stamp - candidate_since_ >= 125) CancelEntry();
      interrupted_ = true;
    } else if (Appeared(*entry, at, moving, stamp)) {
      return Confirm(stamp);
    }
    const int count = current.Count();
    if (count > Edges::extent * Edges::extent / 2 || !current.Distinct()) return false;

    // Without a trustworthy pre-hover frame, require the same strokes
    // to move from a settled observation and vanish at their old location.
    if (anchor_ && Distance(*anchor_, at) >= 26) {
      const auto common = shape_.Moved(current, previous);
      if (common.Distinct() && common.Count() * 3 >= std::min(shape_.Count(), count)) {
        shape_ = common.Interior();
        known_ = true;
        CancelEntry();
        return Confirm(stamp);
      }
    }
    if (stamp - settled_since_ >= kSettleMs) {
      anchor_ = at;
      shape_ = current;
    }
    return false;
  }

  // No input position is not a blank game frame. End the motion sample,
  // but keep this scene's last verdict until a new observation changes it.
  bool shown() const { return shown_; }
  bool learned() const { return known_; }
  bool from_entry() const { return from_entry_; }
  bool from_trail() const { return from_trail_; }
  void CancelEntry() { candidate_.reset(); }
  bool Outside() {
    CancelEntry();
    last_.reset();
    anchor_.reset();
    next_review_ = 0;
    misses_ = 0;
    return shown_;
  }
  void Leave() {
    Outside();
    shown_ = false;
  }
  POINT Previous(POINT at) const { return (known_ ? last_ : anchor_).value_or(at); }

 private:
  static constexpr ULONGLONG kSettleMs = 70;
  static constexpr ULONGLONG kReviewMs = 240;
  bool Appeared(const EntryObservation& entry, POINT current, bool moving, ULONGLONG stamp) {
    const bool here = Distance(current, entry.at) <= 2;
    if (candidate_) {
      const auto elapsed = stamp - candidate_since_;
      const int size = std::max(entry.strokes.Count(), candidate_->strokes.Count());
      auto stable = candidate_->strokes.Moved(entry.strokes, {});
      POINT shift{};
      const int required = (size * 7 + 9) / 10;
      const bool clear = entry.strength == EntryQuality::Clear && candidate_->strength == EntryQuality::Clear;
      if (clear && elapsed < 125 && stable.Count() < required && Distance(candidate_->at, entry.at) > 2) {
        if (auto offset = candidate_->strokes.AlignTo(entry.strokes, required)) {
          shift = *offset;
          stable = candidate_->strokes.Translate(shift).Moved(entry.strokes, {});
        }
      }
      // Compensate for the sample origin before deciding whether anything
      // actually moved. A fixed button seen in two patches is not motion.
      const POINT relative{entry.at.x + shift.x, entry.at.y + shift.y};
      const bool followed = Distance(candidate_->at, relative) > 2;
      const bool fixed =
          here && !interrupted_ && !moving && !followed && Distance(candidate_->at, entry.at) <= 2;
      const bool fast = clear && elapsed >= 8 && elapsed < 125 && (fixed || followed) &&
                        stable.Count() >= required && stable.EntryStrength() == EntryQuality::Clear;
      const bool steady =
          fixed && stable.Count() * 3 >= size * 2 && stable.EntryStrength() != EntryQuality::None;
      if (fast || steady) {
        if (!fast && elapsed < 45) return false;
        shape_ = stable.Interior();
        known_ = from_entry_ = true;
        from_trail_ = !here || followed;
        centering_ = from_trail_ || stamp - settled_since_ < kSettleMs;
        CancelEntry();
        return true;
      }
    }
    interrupted_ = false;
    candidate_ = entry;
    candidate_since_ = stamp;
    return false;
  }
  bool Hide() {
    shown_ = false;
    return false;
  }
  bool Confirm(ULONGLONG stamp) {
    next_review_ = stamp + kReviewMs;
    misses_ = 0;
    shown_ = true;
    return true;
  }
  ULONGLONG next_review_ = 0;
  unsigned misses_ = 0;
  Edges shape_{};
  std::optional<EntryObservation> candidate_;
  ULONGLONG candidate_since_ = 0;
  bool from_entry_ = false, from_trail_ = false;
  bool centering_ = false, interrupted_ = false;
  std::optional<POINT> last_, anchor_;
  ULONGLONG settled_since_ = 0;
  bool known_ = false, shown_ = false;
};

}  // namespace wlp::app::cursor_detail
