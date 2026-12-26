#pragma once

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <utility>
#include <vector>

#include "app/cursor_picture.h"
#include "app/frame_pacing.h"
#include "app/picture_layout.h"
#include "app/window_stream.h"
#include "common/log.h"
#include "common/win32_util.h"
#include "desktop/compose_target.h"
#include "desktop/desktop_host.h"
#include "interaction/pointer_router.h"

namespace wlp::app {

class FrameOverlay {
 public:
  FrameOverlay() = default;
  FrameOverlay(const FrameOverlay&) = delete;
  FrameOverlay& operator=(const FrameOverlay&) = delete;
  ~FrameOverlay() {
    ReleaseSrv(&handle_srv_);
    ReleaseSrv(&border_srv_);
  }

  bool Create(wp::D3D11Context& context) {
    return CreateSolid(context, 0xFF00D0FFu, &border_srv_) && CreateSolid(context, 0xFFFFB000u, &handle_srv_);
  }

  void Draw(wp::AreaDownscale& scaler, const wp::RectU& tile) const {
    if (border_srv_ == nullptr || handle_srv_ == nullptr) return;
    const LONG left = static_cast<LONG>(tile.left);
    const LONG top = static_cast<LONG>(tile.top);
    const LONG right = static_cast<LONG>(tile.right);
    const LONG bottom = static_cast<LONG>(tile.bottom);
    const LONG thickness = std::min<LONG>({2, right - left, bottom - top});
    DrawRect(scaler, border_srv_, left, top, right, top + thickness);
    DrawRect(scaler, border_srv_, left, bottom - thickness, right, bottom);
    DrawRect(scaler, border_srv_, left, top, left + thickness, bottom);
    DrawRect(scaler, border_srv_, right - thickness, top, right, bottom);
    const LONG handle = std::min<LONG>({14, right - left, bottom - top});
    DrawRect(scaler, handle_srv_, left, top, left + handle, top + handle);
    DrawRect(scaler, handle_srv_, right - handle, top, right, top + handle);
    DrawRect(scaler, handle_srv_, left, bottom - handle, left + handle, bottom);
    DrawRect(scaler, handle_srv_, right - handle, bottom - handle, right, bottom);
  }

 private:
  static void ReleaseSrv(ID3D11ShaderResourceView** srv) {
    if (*srv != nullptr) {
      (*srv)->Release();
      *srv = nullptr;
    }
  }

  static bool CreateSolid(wp::D3D11Context& context, uint32_t bgra, ID3D11ShaderResourceView** out) {
    if (context.device() == nullptr || out == nullptr) return false;
    const uint32_t pixels[16] = {bgra, bgra, bgra, bgra, bgra, bgra, bgra, bgra,
                                 bgra, bgra, bgra, bgra, bgra, bgra, bgra, bgra};
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = 4;
    desc.Height = 4;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data{};
    data.pSysMem = pixels;
    data.SysMemPitch = 4 * sizeof(uint32_t);
    ID3D11Texture2D* texture = nullptr;
    if (FAILED(context.device()->CreateTexture2D(&desc, &data, &texture))) return false;
    D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
    srv_desc.Format = desc.Format;
    srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srv_desc.Texture2D.MipLevels = 1;
    const HRESULT hr = context.device()->CreateShaderResourceView(texture, &srv_desc, out);
    texture->Release();
    return SUCCEEDED(hr);
  }

  static void DrawRect(wp::AreaDownscale& scaler, ID3D11ShaderResourceView* srv, LONG left, LONG top,
                       LONG right, LONG bottom) {
    if (right <= left || bottom <= top) return;
    wp::TileDesc tile{};
    tile.dst_rect = wp::RectU{static_cast<uint32_t>(left), static_cast<uint32_t>(top),
                              static_cast<uint32_t>(right), static_cast<uint32_t>(bottom)};
    tile.src_content = wp::SizeU{4, 4};
    tile.fit = wp::FitMode::Stretch;
    scaler.DrawTile(srv, wp::SizeU{4, 4}, tile);
  }

  ID3D11ShaderResourceView* border_srv_ = nullptr;
  ID3D11ShaderResourceView* handle_srv_ = nullptr;
};

enum class DrawOutcome { Skipped, Presented, DeviceLost };

class CaptureSurface {
 public:
  CaptureSurface(wlp::desktop::DesktopHost& host, const CaptureWindowIdentity& target, OverlayRule rule,
                 uint32_t fps)
      : host_(host),
        target_(target),
        popup_(context_, std::move(rule)),
        min_interval_(fps == 0 ? 0 : (1000ULL + fps - 1) / fps) {}

  ~CaptureSurface() { Stop(); }

  bool Start() {
    try {
      if (!context_.initialized()) {
        auto* compose = host_.compose_target();
        if (!compose || !compose->device() || !compose->context() || compose->device_lost()) {
          return false;
        }
        context_.AdoptExisting(compose->device(), compose->context());
        scaler_.Initialize(context_);
        if (auto overlay = std::make_unique<FrameOverlay>(); overlay->Create(context_)) {
          overlay_ = std::move(overlay);
        }
      }
      game_.Start(target_.hwnd);
      return true;
    } catch (const wp::HrError& error) {
      if (wlp::desktop::IsDeviceLostHresult(error.code()) ||
          (host_.compose_target() && host_.compose_target()->device_lost())) {
        wlp::LogWarn(L"capture start hit GPU device loss ({}); scheduling recovery",
                     wlp::win32::FormatHresult(error.code()));
        return false;
      }
      throw;
    }
  }

  void Stop(bool discard_content = false) {
    diagnostics_.Clear(host_.host_hwnd());
    popup_.Reset();
    cursor_.reset();
    game_.Stop(discard_content);
    published_popup_ = nullptr;
    published_size_ = {};
    popup_failure_reported_ = false;
  }

  void ReleaseCaches() {
    Stop(true);
    // Keep the composition device, layer and any reserved presentation
    // slot. Start() restores the scaler and source textures on demand.
    overlay_.reset();
    scaler_.Release();
    context_.Release();
  }

  void ResetDevice() {
    ReleaseCaches();
    pacing_ = {};
  }

  bool running() const { return game_.running(); }

  // The independently owned texture lets a layout change redraw a static
  // source without holding WinRT frame-pool buffers across frames or resizes.
  DrawOutcome Draw(ULONGLONG now, SIZE canvas, std::vector<RECT>& tiles, bool editing,
                   bool layout_dirty, interaction::PointerRouter& pointer,
                   std::vector<RECT>* fitted) {
    new_game_frame_ = false;
    auto* compose = host_.compose_target();
    if (!compose || compose->device_lost()) return DrawOutcome::DeviceLost;
    game_.Maintain();
    if (!layout_dirty && now - last_present_ < min_interval_) {
      Phase(FramePhase::Idle);
      return DrawOutcome::Skipped;
    }
    if (!pacing_.Ready(compose->frame_latency_waitable(), now)) {
      Phase(FramePhase::NoSlot);
      return DrawOutcome::Skipped;
    }
    Phase(FramePhase::Acquire);
    const ULONGLONG draw_start = ::GetTickCount64();
    auto* previous =
        cursor_ && !cursor_->learned()
            ? cursor_->BeforeFrame(draw_start, editing || popup_.hwnd() ? 0 : pointer.CursorHoverStart())
            : nullptr;
    const auto previous_size = game_.size();
    bool frame = false;
    try {
      frame = game_.Update(previous);
    } catch (const wp::HrError& error) {
      if (wlp::desktop::IsDeviceLostHresult(error.code()) || compose->device_lost()) {
        wlp::LogWarn(L"capture update hit GPU device loss ({}); scheduling recovery",
                     wlp::win32::FormatHresult(error.code()));
        return DrawOutcome::DeviceLost;
      }
      throw;
    }
    new_game_frame_ = frame;
    if (frame) diagnostics_.Source(game_.source_stamp(), game_.arrival_stamp(), game_.pop_stamp());
    const bool change = popup_.Update(target_, now);
    if (popup_.failures() && !popup_failure_reported_) {
      popup_failure_reported_ = true;
      wlp::LogWarn(L"owned game overlay is not delivering frames. Retrying separately.");
    }
    if (!popup_.hwnd()) popup_failure_reported_ = false;
    if (!game_.view() || (!frame && !change && !layout_dirty)) {
      Phase(FramePhase::NoFrame);
      return DrawOutcome::Skipped;
    }

    Phase(FramePhase::Draw);
    ID3D11RenderTargetView* render_target = nullptr;
    const auto buffer = compose->GetBackBufferRtv(&render_target);
    if (!buffer.ok()) {
      if (compose->device_lost() || wlp::desktop::IsDeviceLostHresult(buffer.error().code())) {
        return DrawOutcome::DeviceLost;
      }
      throw std::runtime_error("cannot acquire the wallpaper back buffer");
    }
    // A layout edit or a new source aspect can expose different pixels.
    // Only a settled tile can use the region applied after its last Present.
    const bool cleared = !layout_dirty && !editing && tiles.size() == 1 &&
                         game_.size() == previous_size && compose->TryClearWindowRegion();
    constexpr float transparent[]{0, 0, 0, 0};
    try {
      scaler_.BeginFrame(render_target,
                         {static_cast<uint32_t>(canvas.cx), static_cast<uint32_t>(canvas.cy)},
                         cleared ? nullptr : transparent);
      fitted->clear();
      fitted->reserve(tiles.size());
      for (RECT& bounds : tiles) {
        const PictureLayout picture(bounds, game_.size());
        // If a new stream changes aspect ratio, a letterbox can be all that
        // remains in view. Keep the image, not the letterbox, reachable.
        const RECT full =
            interaction::detail::ReachablePicture(picture.full, canvas,
                                                  ::GetDpiForWindow(host_.host_hwnd()));
        ::OffsetRect(&bounds, full.left - picture.full.left, full.top - picture.full.top);
        fitted->push_back(full);
        scaler_.SetCanvasOrigin(bounds.left, bounds.top);
        game_.Draw(scaler_, picture.tile);
        popup_.Draw(scaler_, picture.local);
        if (editing && overlay_) overlay_->Draw(scaler_, picture.local);
      }
      scaler_.EndFrame();
    } catch (const wp::HrError& error) {
      if (wlp::desktop::IsDeviceLostHresult(error.code()) || compose->device_lost()) {
        wlp::LogWarn(L"wallpaper draw hit GPU device loss ({}); scheduling recovery",
                     wlp::win32::FormatHresult(error.code()));
        return DrawOutcome::DeviceLost;
      }
      throw;
    }
    const Status status = host_.PresentCanvas();
    if (!status.ok()) {
      if (compose->device_lost() || wlp::desktop::IsDeviceLostHresult(status.error().code())) {
        return DrawOutcome::DeviceLost;
      }
      throw std::runtime_error(wlp::win32::WideToUtf8(status.error().ToString()));
    }
    pacing_.Presented();
    last_present_ = now;
    ++presented_;
    diagnostics_.Report(host_.host_hwnd(), draw_start, ::GetTickCount64(), presented_,
                        pacing_.timeouts(), cursor_ ? cursor_->reviews() : 0,
                        cursor_ ? cursor_->matches() : 0);
    return DrawOutcome::Presented;
  }

  // Only grant an input surface after a successful Present. A detected but
  // not yet rendered overlay blocks the base and has no clickable rectangle.
  void PublishOverlay(interaction::PointerRouter& pointer, const std::vector<RECT>& fitted,
                      bool layout_changed) {
    const SIZE pixels = popup_.pixels();
    const bool changed = published_popup_ != popup_.hwnd() || pixels.cx != published_size_.cx ||
                         pixels.cy != published_size_.cy;
    if (!changed && (!layout_changed || !popup_.hwnd())) return;
    if (popup_.visible()) {
      pointer.SetPopup(popup_.hwnd(), popup_.pid(), pixels, fitted);
      if (changed) {
        wlp::LogInfo(L"owned game overlay presented: source={}x{} tiles={}", pixels.cx, pixels.cy,
                     fitted.size());
      }
    } else {
      pointer.SetPopup(popup_.hwnd(), popup_.pid(), {}, {});
    }
    published_popup_ = popup_.hwnd();
    published_size_ = pixels;
  }

  void CheckCursor(interaction::PointerRouter& pointer, std::optional<bool> drawn, bool reset) {
    if (reset || popup_.hwnd()) drawn = false;
    if (drawn.has_value()) {
      if (cursor_) cursor_->Leave();
      if (*drawn || cursor_was_drawn_) pointer.ReportCursorPicture(*drawn);
      cursor_was_drawn_ = *drawn;
      return;
    }
    if (!new_game_frame_) {
      // On a static menu where WGC legitimately emits no new frame, keep a
      // verified software cursor hidden while the pointer itself stays still.
      // As soon as the pointer moves without a new frame, let the 200 ms
      // watchdog expire and restore the OS cursor so a hung game never hides it.
      if (cursor_was_drawn_ && game_.running() && !game_.closed()) {
        uint64_t motion = 0;
        const auto location = pointer.CursorSample(game_.source_stamp(), &motion);
        if (location.has_value() && motion == last_cursor_motion_) {
          pointer.ReportCursorPicture(true);
        }
      }
      return;
    }
    if (!cursor_) cursor_ = std::make_unique<CursorPicture>();
    uint64_t motion = 0;
    const auto location = pointer.CursorSample(game_.source_stamp(), &motion);
    last_cursor_motion_ = motion;
    const bool learned = cursor_->learned();
    const auto evidence = cursor_->Update(context_.immediate_context(), game_.texture(), game_.view(),
                                          game_.pixels(), location, ::GetTickCount64(), motion);
    if (!learned && cursor_->learned()) {
      const auto hover = pointer.CursorHoverStart();
      wlp::LogInfo(L"game cursor verified: method={} hover_ms={} compared={} candidates={}",
                   cursor_->from_trail()   ? L"trail"
                   : cursor_->from_entry() ? L"entry"
                                           : L"motion",
                   hover ? ::GetTickCount64() - hover : 0, cursor_->compared(), cursor_->candidates());
    }
    if (evidence) {
      if (*evidence || cursor_was_drawn_) pointer.ReportCursorPicture(*evidence);
      cursor_was_drawn_ = *evidence;
    }
  }

  void Phase(FramePhase phase) { diagnostics_.Phase(phase); }
  void WaitForWork() { pacing_.WaitForWork(game_.arrival_event(), popup_.arrival_event(), 5); }
  uint32_t presented() const { return presented_; }
  uint64_t delivered() const { return game_.stats().delivered; }
  uint64_t dropped() const { return game_.stats().dropped; }
  bool closed() const { return game_.closed(); }
  SIZE source() const { return game_.pixels(); }

 private:
  wlp::desktop::DesktopHost& host_;
  CaptureWindowIdentity target_;
  wp::D3D11Context context_;
  wp::AreaDownscale scaler_;
  WindowStream game_{context_};
  std::unique_ptr<CursorPicture> cursor_;
  bool new_game_frame_ = false;
  bool cursor_was_drawn_ = false;
  uint64_t last_cursor_motion_ = 0;
  PopupLayer popup_;
  FramePacing pacing_;
  FrameStats diagnostics_;
  std::unique_ptr<FrameOverlay> overlay_;
  HWND published_popup_ = nullptr;
  SIZE published_size_{};
  bool popup_failure_reported_ = false;
  uint32_t presented_ = 0;
  ULONGLONG min_interval_ = 0;
  ULONGLONG last_present_ = 0;
};

}  // namespace wlp::app
