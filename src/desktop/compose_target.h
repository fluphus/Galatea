// D3D11 + DirectComposition presentation target for the desktop host window.
//
// Design constraints:
//   * device: D3D11CreateDevice, BGRA_SUPPORT, NEVER SINGLETHREADED
//   * target: IDCompositionDesktopDevice::CreateTargetForHwnd(child HWND, FALSE)
//   * canvas: CreateSwapChainForComposition, FLIP_DISCARD (fallback
//     FLIP_SEQUENTIAL), B8G8R8A8_UNORM, PREMULTIPLIED alpha, BufferCount=2
//   * Present(0,0) per frame; Commit() only when visual properties change.
//
// Threading: a ComposeTarget is owned by one thread (the composition thread).
// All methods must be called from that thread. The D3D11 immediate context is
// the single GPU context of the pipeline; capture/render modules borrow
// device()/context() from here.
#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>

#include "common/error.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct IDXGISwapChain1;
struct IDCompositionDesktopDevice;
struct IDCompositionTarget;
struct IDCompositionVisual2;

namespace wlp::desktop {

enum class SwapChainPresentMode { FlipDiscard = 0, FlipSequential = 1 };
[[nodiscard]] const wchar_t* ToString(SwapChainPresentMode mode) noexcept;
[[nodiscard]] bool IsDeviceLostHresult(HRESULT hr) noexcept;

struct ComposeTargetDesc {
  HWND hwnd = nullptr;
  uint32_t width_px = 0;
  uint32_t height_px = 0;
  uint32_t buffer_count = 2;  // 2 primary, 3 fallback when waitable is unsupported
  bool try_frame_latency_waitable = true;
  bool allow_flip_sequential_fallback = true;
};

class ComposeTarget {
 public:
  ComposeTarget();
  ~ComposeTarget();

  ComposeTarget(const ComposeTarget&) = delete;
  ComposeTarget& operator=(const ComposeTarget&) = delete;
  ComposeTarget(ComposeTarget&&) = delete;
  ComposeTarget& operator=(ComposeTarget&&) = delete;

  [[nodiscard]] Status Initialize(const ComposeTargetDesc& desc);
  [[nodiscard]] Status Resize(uint32_t width_px, uint32_t height_px);
  void Shutdown() noexcept;
  [[nodiscard]] bool initialized() const noexcept;

  // Borrowed raw pointers; the ComposeTarget retains ownership.
  [[nodiscard]] ID3D11Device* device() const noexcept;
  [[nodiscard]] ID3D11DeviceContext* context() const noexcept;
  [[nodiscard]] IDXGISwapChain1* swapchain() const noexcept;
  [[nodiscard]] IDCompositionDesktopDevice* dcomp_device() const noexcept;
  [[nodiscard]] IDCompositionTarget* dcomp_target() const noexcept;
  [[nodiscard]] IDCompositionVisual2* root_visual() const noexcept;
  [[nodiscard]] ID3D11RenderTargetView* backbuffer_rtv() const noexcept;

  [[nodiscard]] uint32_t width_px() const noexcept;
  [[nodiscard]] uint32_t height_px() const noexcept;
  [[nodiscard]] SwapChainPresentMode present_mode() const noexcept;
  [[nodiscard]] uint32_t actual_buffer_count() const noexcept;
  [[nodiscard]] bool frame_latency_waitable_supported() const noexcept;
  [[nodiscard]] HANDLE frame_latency_waitable() const noexcept;
  [[nodiscard]] const ComposeTargetDesc& desc() const noexcept;

  // Canvas operations. GetBackBufferRtv() returns the RTV for the current
  // back buffer; the render pipeline draws the whole canvas in one pass.
  [[nodiscard]] Status GetBackBufferRtv(ID3D11RenderTargetView** rtv) const;
  [[nodiscard]] Status ClearCanvas(float r, float g, float b, float a) const;
  // For a fixed, borderless tile. Clear the full canvas on any layout change
  // or if this returns false. No pixels outside the window region are retained.
  [[nodiscard]] bool TryClearWindowRegion() const;
  [[nodiscard]] Status Present(uint32_t sync_interval = 0, uint32_t flags = 0);
  [[nodiscard]] Status WaitForFrameLatency(uint32_t timeout_ms) const;
  [[nodiscard]] bool device_lost() const noexcept;

  // Visual-property changes only (layout/opacity/z-order). Content updates do
  // NOT need Commit.
  [[nodiscard]] Status CommitDcomp();
  [[nodiscard]] Status CreateChildVisual(IDCompositionVisual2* parent,
                                         IDCompositionVisual2** visual) const;

  // Device-lost / resize recovery: tears down D3D/DComp/swapchain and rebuilds
  // them against the same HWND. Optionally overrides canvas dimensions.
  [[nodiscard]] Status Recreate();
  [[nodiscard]] Status Recreate(uint32_t width_px, uint32_t height_px);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace wlp::desktop
