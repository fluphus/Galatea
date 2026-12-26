#pragma once

#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <array>
#include <memory>
#include <optional>

#include "app/cursor_presence.h"

namespace wlp::app {

// Compare the current and previous mouse locations in the same game frame.
// Read only small patches asynchronously, never the full desktop.
class CursorPicture {
 public:
  uint32_t reviews() const { return reviews_; }
  uint32_t matches() const { return matches_; }
  bool learned() const { return shape_.learned(); }
  bool from_entry() const { return shape_.from_entry(); }
  bool from_trail() const { return shape_.from_trail(); }
  unsigned compared() const { return compared_; }
  unsigned candidates() const { return candidates_; }

  // Offer the stream a slot for its last retained texture, only at the
  // beginning of a genuine hover. The first confirmed position can arrive
  // several frames later. Never use a delayed or stale frame as "before".
  Microsoft::WRL::ComPtr<ID3D11Texture2D>* BeforeFrame(ULONGLONG now, ULONGLONG hover) {
    if (learned()) return nullptr;
    const bool first = hover != entry_;
    if (first) {
      DropReference();
      entry_ = last_motion_ = hover;
      compared_ = candidates_ = 0;
    }
    if (!hover || now > last_motion_ + 750 || !last_frame_ || now >= last_frame_ + 200) {
      DropReference();
      return nullptr;
    }
    // Receipt of the preceding frame can race the input thread. On the
    // first offer it is still the last image shown before this hover.
    if (before_ || now > hover + 64 || (!first && last_frame_ > hover)) return nullptr;
    return std::addressof(before_);
  }

  std::optional<bool> Update(ID3D11DeviceContext* context, ID3D11Texture2D* game,
                             ID3D11ShaderResourceView* view, SIZE size, std::optional<POINT> position,
                             ULONGLONG now, uint64_t motion = 0) {
    if (!game || !context) {
      Leave();
      return false;
    }
    if (size.cx != size_.cx || size.cy != size_.cy) {
      *this = {};
      size_ = size;
      // Prepare before interaction starts. The render path already owns
      // a raw, non-sRGB view of this full-resolution game texture.
      presence_.Initialize(context);
    }
    if (now - last_frame_ >= 200) {
      pending_ = false;
      if (shape_.shown()) Leave();
    }
    last_frame_ = now;
    if (!position) {
      trail_size_ = 0;
      pending_ = false;
      return shape_.Outside();
    }
    if (position->x < 0 || position->y < 0 || position->x >= size.cx || position->y >= size.cy) {
      Leave();
      return false;
    }
    std::optional<bool> result;
    if (pending_) {
      D3D11_MAPPED_SUBRESOURCE pixels{};
      const auto hr = context->Map(staging_.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &pixels);
      if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return std::nullopt;
      pending_ = false;
      if (FAILED(hr)) {
        Leave();
        return false;
      }
      if (now - issued_ < 140) {
        const auto* start = static_cast<const uint8_t*>(pixels.pData);
        const auto patch = cursor_detail::Edges::Read(start, pixels.RowPitch, sample_[0]);
        const auto previous = cursor_detail::Edges::Read(start + kExtent * 4, pixels.RowPitch, sample_[1]);
        std::optional<bool> anywhere;
        if (review_requested_) {
          if (reviewing_) anywhere = presence_.Read(context);
          if (anywhere.has_value()) {
            ++reviews_;
            if (*anywhere) ++matches_;
          } else {
            // If the GPU cannot run this query, do not keep the pointer
            // hidden indefinitely. Two inconclusive reviews fall back to
            // Windows. A local match still takes precedence.
            anywhere = false;
          }
        }
        const auto entry = before_ ? ReadEntry(start, pixels.RowPitch, patch) : std::nullopt;
        if (before_) {
          ++compared_;
          if (entry) ++candidates_;
        }
        std::optional<cursor_detail::Edges> low_contrast;
        if (shape_.learned()) {
          low_contrast = cursor_detail::Edges::Read(start, pixels.RowPitch, sample_[0], 40);
        }
        const bool on_trail =
            sampled_stop_ && shape_.CheckStop(patch, issued_) && ReadStop(start, pixels.RowPitch);
        result = shape_.Observe(at_, patch, previous, issued_, moving_ || motion != motion_, anywhere,
                                entry ? &*entry : nullptr, on_trail,
                                low_contrast ? &*low_contrast : nullptr);
        if (learned() && before_) before_.Reset();
      }
      context->Unmap(staging_.Get(), 0);
    }
    // Keep the clean frame through a long approach. A stationary
    // loading screen still releases it after the same short idle period.
    if (before_ && (motion != motion_ || cursor_detail::Distance(*position, at_) > 2)) last_motion_ = now;
    if (before_ || shape_.shown())
      Remember(*position, now);
    else
      trail_size_ = 0;
    if (now < next_) return result;
    if (!staging_) {
      Microsoft::WRL::ComPtr<ID3D11Device> device;
      context->GetDevice(&device);
      D3D11_TEXTURE2D_DESC desc{};
      desc.Width = (1 + 2 * kTrail) * kExtent;
      desc.Height = kExtent;
      desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
      desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
      desc.Usage = D3D11_USAGE_STAGING;
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      if (!device || FAILED(device->CreateTexture2D(&desc, nullptr, &staging_))) {
        next_ = now + 1000;
        return false;
      }
    }
    issued_ = now;
    // Process consecutive frames only for the short first-hover comparison.
    next_ = now + (before_ ? 8 : 22);
    at_ = *position;
    moving_ = motion != motion_;
    motion_ = motion;
    const auto* review = shape_.Review(at_, moving_, now);
    review_requested_ = review != nullptr;
    reviewing_ = review && presence_.Submit(context, view, size, *review);
    // Preserve the hotspot in local coordinates at all four edges. An
    // incomplete 64 px neighborhood must not starve the frame watchdog.
    const auto copy = [&](unsigned lane, ID3D11Texture2D* source, POINT pt) {
      const LONG l = pt.x - kHot, t = pt.y - kHot;
      RECT valid{std::max(0L, -l), std::max(0L, -t), std::min<LONG>(kExtent, size.cx - l),
                 std::min<LONG>(kExtent, size.cy - t)};
      const D3D11_BOX box{static_cast<UINT>(l + valid.left),  static_cast<UINT>(t + valid.top),    0,
                          static_cast<UINT>(l + valid.right), static_cast<UINT>(t + valid.bottom), 1};
      context->CopySubresourceRegion(staging_.Get(), 0, lane * kExtent + static_cast<UINT>(valid.left),
                                     static_cast<UINT>(valid.top), 0, source, 0, &box);
      sample_[lane] = valid;
    };
    copy(0, game, at_);
    copy(1, game, shape_.Previous(at_));
    sampled_stop_ = shape_.shown() && !moving_ && trail_size_ > 1;
    if (before_) {
      // Lanes 0/1 stay the normal current and previous samples. Pair
      // each extra location with that exact spot in the pre-hover cache.
      copy(2, before_.Get(), at_);
      for (unsigned i = 1; i < trail_size_; ++i) {
        copy(2 * i + 1, game, trail_[i].point);
        copy(2 * i + 2, before_.Get(), trail_[i].point);
      }
    } else if (sampled_stop_) {
      // An abrupt stop can precede the last rendered movement. Require a
      // positive match in this frame rather than holding a timed verdict.
      for (unsigned i = 1; i < trail_size_; ++i) copy(i + 1, game, trail_[i].point);
    }
    pending_ = true;
    return result;
  }

  void Leave() {
    DropReference();
    shape_.Leave();
    pending_ = false;
  }

 private:
  static constexpr int kHot = cursor_detail::Edges::hotspot;
  static constexpr int kExtent = cursor_detail::Edges::extent;
  void DropReference() {
    before_.Reset();
    trail_size_ = 0;
    shape_.CancelEntry();
  }
  Microsoft::WRL::ComPtr<ID3D11Texture2D> before_;
  ULONGLONG entry_ = 0, last_motion_ = 0;
  unsigned compared_ = 0, candidates_ = 0;
  // The client may render several frames behind input. Keep only points
  // confirmed for this source and hover, newest first. Never extrapolate.
  static constexpr unsigned kTrail = 8;
  struct Sample {
    POINT point;
    ULONGLONG time;
  };
  std::array<Sample, kTrail> trail_{};
  unsigned trail_size_ = 0;
  bool sampled_stop_ = false;
  RECT sample_[1 + 2 * kTrail]{};

  void Remember(POINT point, ULONGLONG now) {
    while (trail_size_ && now - trail_[trail_size_ - 1].time > 125) --trail_size_;
    if (!trail_size_ || cursor_detail::Distance(trail_[0].point, point) > 2) {
      trail_size_ = std::min(trail_size_ + 1, kTrail);
      for (unsigned i = trail_size_ - 1; i > 0; --i) trail_[i] = trail_[i - 1];
    }
    trail_[0] = {point, now};
  }

  bool ReadStop(const uint8_t* start, size_t stride) const {
    for (unsigned i = 1; i < trail_size_; ++i) {
      const auto lane = i + 1;
      if (shape_.OnTrail(cursor_detail::Edges::Read(start + lane * kExtent * 4, stride, sample_[lane])))
        return true;
    }
    return false;
  }

  std::optional<cursor_detail::EntryObservation> ReadEntry(const uint8_t* start, size_t stride,
                                                           const cursor_detail::Edges& current) const {
    const auto read = [&](unsigned lane) {
      return cursor_detail::Edges::Read(start + lane * kExtent * 4, stride, sample_[lane]);
    };
    std::optional<cursor_detail::EntryObservation> weak;
    for (unsigned i = 0; i < trail_size_; ++i) {
      const auto patch = i ? read(2 * i + 1) : current;
      if (!patch.Distinct() || patch.Count() > kExtent * kExtent / 2) continue;
      const auto gained = patch.Moved(patch, read(2 * i + 2));
      const auto strength = gained.EntryStrength();
      if (strength == cursor_detail::EntryQuality::Clear)
        return cursor_detail::EntryObservation{gained, trail_[i].point, strength};
      if (i == 0 && strength != cursor_detail::EntryQuality::None)
        weak = cursor_detail::EntryObservation{gained, at_, strength};
    }
    return weak;
  }
  cursor_detail::CursorShape shape_;
  cursor_detail::CursorPresence presence_;
  uint64_t motion_ = 0;
  uint32_t reviews_ = 0, matches_ = 0;
  bool review_requested_ = false, reviewing_ = false, moving_ = false;
  POINT at_{};
  SIZE size_{};
  Microsoft::WRL::ComPtr<ID3D11Texture2D> staging_;
  ULONGLONG issued_ = 0, next_ = 0, last_frame_ = 0;
  bool pending_ = false;
};

}  // namespace wlp::app
