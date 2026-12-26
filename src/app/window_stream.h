#pragma once

#include <windows.h>

#include <cstdint>
#include <utility>

#include "app/owned_popup.h"
#include "pipeline/area_downscale.h"
#include "pipeline/d3d11_context.h"
#include "pipeline/wgc_capture.h"

namespace wlp::app {

// Every HWND has its own capture session and retained image. A static
// Qt window may produce exactly one frame for the whole life of the dialog.
// The retained texture is in the source resolution, never a copy of the tile.
class WindowStream {
 public:
  enum class Content { Game, PremultipliedPopup };
  explicit WindowStream(wp::D3D11Context& context, Content content = Content::Game)
      : context_(context), content_(content) {}
  ~WindowStream() { Stop(true); }

  void Start(HWND window) {
    if (capture_.running() && capture_.target_window() == window) return;
    if (capture_.running()) Stop(true);
    capture_.Initialize(context_, window);
    capture_.SetMinUpdateInterval(1);
    capture_.Start();
  }

  void Stop(bool discard = true) noexcept {
    if (capture_.running()) capture_.Stop();
    if (discard) {
      cache_ = {};
      size_ = {};
    }
  }

  void Maintain() { capture_.Maintain(); }

  bool Update(Microsoft::WRL::ComPtr<ID3D11Texture2D>* previous = nullptr) {
    wp::WgcFrame frame;
    for (int i = 0; i < 3; ++i) {
      wp::WgcFrame next;
      if (!capture_.TryPopLatest(next)) break;
      frame.Close();
      frame = std::move(next);
    }
    if (!frame) return false;
    source_stamp_ = frame.system_relative_time_100ns();
    arrival_stamp_ = frame.received_100ns();
    pop_stamp_ = wp::QpcNow100ns();
    const auto content = frame.content_size();
    const auto surface = frame.surface_size();
    if (wp::Empty(content) || content.width > surface.width || content.height > surface.height ||
        !frame.ResolveTexture()) return false;
    const auto& texture = frame.texture_desc();
    if (content.width > texture.Width || content.height > texture.Height) return false;
    if (!cache_.texture || size_ != content) {
      cache_ = context_.CreateBgraCache(content, content_ == Content::Game);
      size_ = content;
    } else if (previous) {
      // Hand off the old game cache without copying a second full frame
      // or retaining any borrowed capture buffers.
      try {
        auto next = context_.CreateBgraCache(content, content_ == Content::Game);
        *previous = std::move(cache_.texture);
        cache_ = std::move(next);
      } catch (const wp::HrError& error) {
        // Low memory only disables the optional first-hover shortcut.
        if (error.code() != E_OUTOFMEMORY) throw;
      }
    }
    const D3D11_BOX box{0, 0, 0, size_.width, size_.height, 1};
    context_.immediate_context()->CopySubresourceRegion(
        cache_.texture.Get(), 0, 0, 0, 0, frame.texture(), 0, &box);
    // The WGC pool and this immediate context use the same D3D11 device.
    // Only the copy reads the checkout. Drop all borrowed references as
    // soon as it is issued. Draws sample our independent retained texture.
    frame.Close();
    return true;
  }

  bool closed() const { return capture_.running() && capture_.item_closed(); }
  HANDLE arrival_event() const { return capture_.arrival_event(); }
  bool running() const { return capture_.running(); }
  ID3D11ShaderResourceView* view() const { return cache_.raw.Get(); }
  ID3D11Texture2D* texture() const { return cache_.texture.Get(); }
  void Draw(wp::AreaDownscale& scaler, wp::TileDesc tile) const {
    tile.src_content = size_;
    tile.source_premultiplied = content_ == Content::PremultipliedPopup;
    scaler.DrawTile(cache_.raw.Get(), size_, tile, cache_.srgb.Get());
  }
  wp::SizeU size() const { return size_; }
  SIZE pixels() const { return {static_cast<LONG>(size_.width), static_cast<LONG>(size_.height)}; }
  wp::WgcCapture::Stats stats() const { return capture_.stats(); }
  int64_t source_stamp() const { return source_stamp_; }
  int64_t arrival_stamp() const { return arrival_stamp_; }
  int64_t pop_stamp() const { return pop_stamp_; }

 private:
  wp::D3D11Context& context_;
  const Content content_;
  wp::WgcCapture capture_;
  wp::D3D11Context::BgraCache cache_;
  wp::SizeU size_{};
  int64_t source_stamp_ = 0, arrival_stamp_ = 0, pop_stamp_ = 0;
};

// No independent popup coordinates are persisted. The full overlay and
// the base share a single destination and have independent native extents.
class PopupLayer {
 public:
  PopupLayer(wp::D3D11Context& context, OverlayRule rule)
      : identity_(std::move(rule)), stream_(context, WindowStream::Content::PremultipliedPopup) {}

  void Reset() {
    stream_.Stop();
    identity_.Reset();
    visible_ = false;
    retry_at_ = first_frame_deadline_ = 0;
    failures_ = 0;
  }

  // A transition, including the close of a static popup, invalidates the
  // composition even when neither capture has produced a new frame.
  bool Update(const CaptureWindowIdentity& owner, ULONGLONG now) {
    const bool changed = identity_.Refresh(owner, now);
    if (changed) {
      stream_.Stop();
      retry_at_ = first_frame_deadline_ = 0;
      failures_ = 0;
    }
    bool fresh = false;
    if (identity_.hwnd() && now >= retry_at_) {
      try {
        if (!stream_.running()) {
          stream_.Start(identity_.hwnd());
          first_frame_deadline_ = now + 1200;
        }
        stream_.Maintain();
        fresh = stream_.Update();
        if (stream_.closed() || (!stream_.view() && now >= first_frame_deadline_)) {
          Failed(now);
        }
      } catch (...) {
        // A Qt tool window can disappear during CreateForWindow. That is
        // local to this stream, never a reason to terminate the game host.
        Failed(now);
      }
    }
    const bool visible = stream_.view() && identity_.FitsFrame(owner, stream_.pixels());
    const bool invalidate = changed || visible != visible_ || (visible && fresh);
    visible_ = visible;
    return invalidate;
  }

  void Draw(wp::AreaDownscale& scaler, wp::RectU fitted) const {
    if (!visible_ || fitted.empty()) return;
    wp::TileDesc desc{};
    desc.dst_rect = fitted;
    desc.fit = wp::FitMode::Stretch;
    stream_.Draw(scaler, desc);
  }

  HWND hwnd() const { return identity_.hwnd(); }
  HANDLE arrival_event() const { return stream_.arrival_event(); }
  DWORD pid() const { return identity_.pid(); }
  bool visible() const { return visible_; }
  SIZE pixels() const { return visible_ ? stream_.pixels() : SIZE{}; }
  unsigned failures() const { return failures_; }

 private:
  void Failed(ULONGLONG now) {
    stream_.Stop();
    retry_at_ = now + (++failures_ <= 2 ? 250 : 3000);
  }

  OwnedPopup identity_;
  WindowStream stream_;
  ULONGLONG first_frame_deadline_ = 0;
  ULONGLONG retry_at_ = 0;
  unsigned failures_ = 0;
  bool visible_ = false;
};

}  // namespace wlp::app
