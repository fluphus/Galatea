#include "desktop/compose_target.h"

#include <d2derr.h>
#include <d3d11_1.h>
#include <dcomp.h>
#include <dxgi1_2.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cassert>
#include <format>
#include <string>
#include <utility>

#include "common/log.h"
#include "common/win32_raii.h"

namespace wlp::desktop {

using Microsoft::WRL::ComPtr;

const wchar_t* ToString(SwapChainPresentMode mode) noexcept {
  switch (mode) {
    case SwapChainPresentMode::FlipSequential:
      return L"FLIP_SEQUENTIAL";
    default:
      return L"FLIP_DISCARD";
  }
}

struct ComposeTarget::Impl {
  ComposeTargetDesc desc{};
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  ComPtr<ID3D11DeviceContext1> clear_context;
  ComPtr<IDXGISwapChain1> swapchain;
  ComPtr<IDXGISwapChain2> swapchain2;
  ComPtr<ID3D11RenderTargetView> backbuffer_rtv;
  ComPtr<IDCompositionDesktopDevice> dcomp_device;
  ComPtr<IDCompositionTarget> dcomp_target;
  ComPtr<IDCompositionVisual2> root_visual;

  win32::UniqueHandle frame_latency_waitable;
  UINT swapchain_flags = 0;
  SwapChainPresentMode present_mode = SwapChainPresentMode::FlipDiscard;
  uint32_t actual_buffer_count = 2;
  uint32_t width_px = 0;
  uint32_t height_px = 0;
  bool waitable_supported = false;
  DWORD owner_thread_id = 0;

  void Reset() noexcept {
    frame_latency_waitable.reset();
    backbuffer_rtv.Reset();
    root_visual.Reset();
    dcomp_target.Reset();
    dcomp_device.Reset();
    swapchain2.Reset();
    swapchain.Reset();
    clear_context.Reset();
    context.Reset();
    device.Reset();
    swapchain_flags = 0;
    waitable_supported = false;
    width_px = 0;
    height_px = 0;
  }

  [[nodiscard]] bool owner_thread() const noexcept {
    return owner_thread_id == 0 || ::GetCurrentThreadId() == owner_thread_id;
  }

  [[nodiscard]] Status CreateDevice() {
    // Deliberately NO D3D11_CREATE_DEVICE_SINGLETHREADED: it is incompatible
    // with WGC free-threaded capture and with multi-thread device usage.
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    const D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0};
    constexpr UINT kFeatureLevelCount =
        static_cast<UINT>(sizeof(feature_levels) / sizeof(feature_levels[0]));
    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_10_0;
    HRESULT hr = ::D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                     feature_levels, kFeatureLevelCount, D3D11_SDK_VERSION,
                                     &device, &feature_level, &context);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"D3D11CreateDevice(HARDWARE, BGRA_SUPPORT)"));
    }
    D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
    if (SUCCEEDED(device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options))) &&
        options.ClearView) {
      context.As(&clear_context);
    }
    ComPtr<IDXGIDevice> dxgi_device;
    hr = device.As(&dxgi_device);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"ID3D11Device::QueryInterface(IDXGIDevice)"));
    }
    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDXGIDevice::GetAdapter"));
    }
    DXGI_ADAPTER_DESC adapter_desc{};
    if (SUCCEEDED(adapter->GetDesc(&adapter_desc))) {
      LogInfo(L"D3D11 device created: adapter='{}' feature_level=0x{:X} flags=0x{:X}",
              adapter_desc.Description, static_cast<uint32_t>(feature_level), flags);
    }
    return Status::Ok();
  }

  [[nodiscard]] Status CreateDcompDeviceAndTarget() {
    ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = device.As(&dxgi_device);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"ID3D11Device::QueryInterface(IDXGIDevice)"));
    }
    hr = ::DCompositionCreateDevice3(dxgi_device.Get(), IID_PPV_ARGS(&dcomp_device));
    if (FAILED(hr)) {
      LogWarn(L"DCompositionCreateDevice3 failed (0x{:08X}); trying CreateDevice2",
              static_cast<uint32_t>(hr));
      hr = ::DCompositionCreateDevice2(dxgi_device.Get(), IID_PPV_ARGS(&dcomp_device));
    }
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"DCompositionCreateDevice3/2"));
    }
    // At most two targets per HWND (topmost/non-topmost); this is the
    // non-topmost one.
    hr = dcomp_device->CreateTargetForHwnd(desc.hwnd, FALSE, &dcomp_target);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDCompositionDesktopDevice::CreateTargetForHwnd"));
    }
    hr = dcomp_device->CreateVisual(&root_visual);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDCompositionDevice2::CreateVisual(root)"));
    }
    return Status::Ok();
  }

  [[nodiscard]] Status CreateSwapchain(bool try_waitable, uint32_t buffer_count,
                                       SwapChainPresentMode mode) {
    ComPtr<IDXGIDevice> dxgi_device;
    HRESULT hr = device.As(&dxgi_device);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"ID3D11Device::QueryInterface(IDXGIDevice)"));
    }
    ComPtr<IDXGIAdapter> adapter;
    hr = dxgi_device->GetAdapter(&adapter);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDXGIDevice::GetAdapter"));
    }
    ComPtr<IDXGIFactory2> factory;
    hr = adapter->GetParent(IID_PPV_ARGS(&factory));
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDXGIAdapter::GetParent(IDXGIFactory2)"));
    }

    DXGI_SWAP_CHAIN_DESC1 swap_desc{};
    swap_desc.Width = width_px;
    swap_desc.Height = height_px;
    swap_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;  // sRGB-encoded desktop content
    swap_desc.Stereo = FALSE;
    swap_desc.SampleDesc.Count = 1;
    swap_desc.SampleDesc.Quality = 0;
    swap_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    swap_desc.BufferCount = buffer_count;
    swap_desc.Scaling = DXGI_SCALING_STRETCH;  // required by composition swap chains
    swap_desc.SwapEffect = (mode == SwapChainPresentMode::FlipSequential)
                               ? DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL
                               : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap_desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    swap_desc.Flags =
        try_waitable ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : static_cast<UINT>(0);

    ComPtr<IDXGISwapChain1> created;
    hr = factory->CreateSwapChainForComposition(device.Get(), &swap_desc, nullptr, &created);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDXGIFactory2::CreateSwapChainForComposition"));
    }
    swapchain = std::move(created);
    swapchain_flags = swap_desc.Flags;
    actual_buffer_count = swap_desc.BufferCount;
    present_mode = mode;
    waitable_supported = false;
    frame_latency_waitable.reset();
    if (SUCCEEDED(swapchain.As(&swapchain2))) {
      if (try_waitable) {
        frame_latency_waitable.reset(swapchain2->GetFrameLatencyWaitableObject());
        waitable_supported = frame_latency_waitable.valid();
      }
      // One frame in flight; DWM provides the cadence. Failure is non-fatal.
      swapchain2->SetMaximumFrameLatency(1);
    }
    LogInfo(L"composition swapchain: mode={} buffers={} format={} waitable={}", ToString(mode),
            actual_buffer_count,
            swap_desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ? L"B8G8R8A8_UNORM" : L"other",
            waitable_supported ? L"yes" : L"no");
    return Status::Ok();
  }

  [[nodiscard]] Status CreateBackBufferRtv() {
    ComPtr<ID3D11Texture2D> backbuffer;
    HRESULT hr = swapchain->GetBuffer(0, IID_PPV_ARGS(&backbuffer));
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDXGISwapChain1::GetBuffer(0)"));
    }
    hr = device->CreateRenderTargetView(backbuffer.Get(), nullptr, &backbuffer_rtv);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"ID3D11Device::CreateRenderTargetView"));
    }
    return Status::Ok();
  }
};

ComposeTarget::ComposeTarget() : impl_(std::make_unique<Impl>()) {}

ComposeTarget::~ComposeTarget() { Shutdown(); }

bool ComposeTarget::initialized() const noexcept {
  return impl_ != nullptr && impl_->device != nullptr && impl_->swapchain != nullptr &&
         impl_->dcomp_target != nullptr;
}

Status ComposeTarget::Initialize(const ComposeTargetDesc& desc) {
  if (initialized()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED)),
                        L"ComposeTarget::Initialize", L"compose target already initialized"));
  }
  if (desc.hwnd == nullptr || ::IsWindow(desc.hwnd) == FALSE) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"ComposeTarget::Initialize", L"invalid host HWND"));
  }
  if (desc.width_px == 0 || desc.height_px == 0) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"ComposeTarget::Initialize", L"zero-sized canvas"));
  }
  uint32_t buffer_count = desc.buffer_count;
  if (buffer_count != 2 && buffer_count != 3) {
    LogWarn(L"swapchain_buffer_count={} invalid; clamping to 2 (primary)", buffer_count);
    buffer_count = 2;
  }

  impl_->desc = desc;
  impl_->desc.buffer_count = buffer_count;
  impl_->width_px = desc.width_px;
  impl_->height_px = desc.height_px;
  impl_->owner_thread_id = ::GetCurrentThreadId();

  auto fail = [this](const Status& status) {
    LogError(status.error());
    impl_->Reset();
    return status;
  };

  {
    const Status status = impl_->CreateDevice();
    if (!status.ok()) {
      return fail(status);
    }
  }
  {
    const Status status = impl_->CreateDcompDeviceAndTarget();
    if (!status.ok()) {
      return fail(status);
    }
  }

  // Swapchain ladder:
  //   1) FLIP_DISCARD + frame-latency waitable + requested buffer count
  //   2) FLIP_DISCARD without waitable + 3 buffers (design fallback)
  //   3) FLIP_SEQUENTIAL without waitable + 3 buffers
  Status swap_status = Status::Ok();
  if (impl_->desc.try_frame_latency_waitable) {
    swap_status = impl_->CreateSwapchain(true, buffer_count, SwapChainPresentMode::FlipDiscard);
    if (!swap_status.ok()) {
      LogWarn(L"FLIP_DISCARD + waitable swapchain failed ({}); retrying without waitable",
              swap_status.error().message());
      impl_->swapchain.Reset();
      impl_->swapchain2.Reset();
      impl_->frame_latency_waitable.reset();
    }
  } else {
    swap_status = Status(
        Error(static_cast<HRESULT>(E_FAIL), L"ComposeTarget::Initialize", L"waitable disabled"));
  }
  if (!swap_status.ok()) {
    swap_status = impl_->CreateSwapchain(false, 3, SwapChainPresentMode::FlipDiscard);
    if (!swap_status.ok()) {
      LogWarn(L"FLIP_DISCARD fallback (3 buffers, no waitable) failed: {}",
              swap_status.error().message());
    }
  }
  if (!swap_status.ok() && impl_->desc.allow_flip_sequential_fallback) {
    swap_status = impl_->CreateSwapchain(false, 3, SwapChainPresentMode::FlipSequential);
  }
  if (!swap_status.ok()) {
    return fail(swap_status);
  }
  {
    const Status status = impl_->CreateBackBufferRtv();
    if (!status.ok()) {
      return fail(status);
    }
  }

  impl_->root_visual->SetContent(impl_->swapchain.Get());
  impl_->dcomp_target->SetRoot(impl_->root_visual.Get());
  // Root transform stays identity (physical-pixel composition).
  const HRESULT commit_hr = impl_->dcomp_device->Commit();
  if (FAILED(commit_hr)) {
    return fail(Status(Error::FromHresult(commit_hr, L"IDCompositionDevice::Commit(initial)")));
  }
  LogInfo(L"ComposeTarget initialized: {}x{} hwnd=0x{:X} dcomp=yes waitable={}", impl_->width_px,
          impl_->height_px, reinterpret_cast<uintptr_t>(desc.hwnd),
          impl_->waitable_supported ? L"yes" : L"no");
  return Status::Ok();
}

Status ComposeTarget::Resize(uint32_t width_px, uint32_t height_px) {
  if (!initialized()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::Resize", L"compose target is not initialized"));
  }
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"ComposeTarget::Resize", L"called from a non-owner thread"));
  }
  if (width_px == 0 || height_px == 0) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"ComposeTarget::Resize", L"zero-sized canvas"));
  }
  if (width_px == impl_->width_px && height_px == impl_->height_px) {
    return Status::Ok();
  }
  // The pipeline must release its own back-buffer views before this call.
  impl_->backbuffer_rtv.Reset();
  const HRESULT hr = impl_->swapchain->ResizeBuffers(impl_->actual_buffer_count, width_px,
                                                     height_px, DXGI_FORMAT_UNKNOWN,
                                                     impl_->swapchain_flags);
  if (FAILED(hr)) {
    return Status(Error::FromHresult(hr, L"IDXGISwapChain1::ResizeBuffers"));
  }
  const Status rtv_status = impl_->CreateBackBufferRtv();
  if (!rtv_status.ok()) {
    return rtv_status;
  }
  impl_->width_px = width_px;
  impl_->height_px = height_px;
  impl_->desc.width_px = width_px;
  impl_->desc.height_px = height_px;
  LogInfo(L"ComposeTarget resized: {}x{}", width_px, height_px);
  return Status::Ok();
}

void ComposeTarget::Shutdown() noexcept {
  if (impl_ != nullptr) {
    impl_->Reset();
    impl_->owner_thread_id = 0;
  }
}

ID3D11Device* ComposeTarget::device() const noexcept {
  return impl_ != nullptr ? impl_->device.Get() : nullptr;
}

ID3D11DeviceContext* ComposeTarget::context() const noexcept {
  return impl_ != nullptr ? impl_->context.Get() : nullptr;
}

IDXGISwapChain1* ComposeTarget::swapchain() const noexcept {
  return impl_ != nullptr ? impl_->swapchain.Get() : nullptr;
}

IDCompositionDesktopDevice* ComposeTarget::dcomp_device() const noexcept {
  return impl_ != nullptr ? impl_->dcomp_device.Get() : nullptr;
}

IDCompositionTarget* ComposeTarget::dcomp_target() const noexcept {
  return impl_ != nullptr ? impl_->dcomp_target.Get() : nullptr;
}

IDCompositionVisual2* ComposeTarget::root_visual() const noexcept {
  return impl_ != nullptr ? impl_->root_visual.Get() : nullptr;
}

ID3D11RenderTargetView* ComposeTarget::backbuffer_rtv() const noexcept {
  return impl_ != nullptr ? impl_->backbuffer_rtv.Get() : nullptr;
}

uint32_t ComposeTarget::width_px() const noexcept {
  return impl_ != nullptr ? impl_->width_px : 0;
}

uint32_t ComposeTarget::height_px() const noexcept {
  return impl_ != nullptr ? impl_->height_px : 0;
}

SwapChainPresentMode ComposeTarget::present_mode() const noexcept {
  return impl_ != nullptr ? impl_->present_mode : SwapChainPresentMode::FlipDiscard;
}

uint32_t ComposeTarget::actual_buffer_count() const noexcept {
  return impl_ != nullptr ? impl_->actual_buffer_count : 0;
}

bool ComposeTarget::frame_latency_waitable_supported() const noexcept {
  return impl_ != nullptr && impl_->waitable_supported;
}

HANDLE ComposeTarget::frame_latency_waitable() const noexcept {
  return impl_ && impl_->frame_latency_waitable ? impl_->frame_latency_waitable.get() : nullptr;
}

const ComposeTargetDesc& ComposeTarget::desc() const noexcept { return impl_->desc; }

Status ComposeTarget::GetBackBufferRtv(ID3D11RenderTargetView** rtv) const {
  if (rtv == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"ComposeTarget::GetBackBufferRtv", L"null out pointer"));
  }
  if (!initialized() || impl_->backbuffer_rtv == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::GetBackBufferRtv", L"no back buffer"));
  }
  *rtv = impl_->backbuffer_rtv.Get();
  return Status::Ok();
}

Status ComposeTarget::ClearCanvas(float r, float g, float b, float a) const {
  if (!initialized() || impl_->backbuffer_rtv == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::ClearCanvas", L"no back buffer"));
  }
  const float color[4] = {r, g, b, a};
  impl_->context->ClearRenderTargetView(impl_->backbuffer_rtv.Get(), color);
  return Status::Ok();
}

bool ComposeTarget::TryClearWindowRegion() const {
  if (!impl_->clear_context || !impl_->backbuffer_rtv) return false;
  // Only target a real, rectangular window clip. FLIP_DISCARD may discard
  // everything outside it. Keep the swap chain at full size for 1:1 mapping.
  RECT clip{};
  if (::GetWindowRgnBox(impl_->desc.hwnd, &clip) != SIMPLEREGION || ::IsRectEmpty(&clip) ||
      clip.left < 0 || clip.top < 0 || static_cast<UINT>(clip.right) > impl_->width_px ||
      static_cast<UINT>(clip.bottom) > impl_->height_px) {
    return false;
  }
  // Leave large areas to the driver's full-target clear.
  const auto area = static_cast<uint64_t>(clip.right - clip.left) * (clip.bottom - clip.top);
  if (area * 2 > static_cast<uint64_t>(impl_->width_px) * impl_->height_px) return false;
  constexpr float transparent[4]{};
  impl_->clear_context->ClearView(impl_->backbuffer_rtv.Get(), transparent, &clip, 1);
  return true;
}

Status ComposeTarget::Present(uint32_t sync_interval, uint32_t flags) {
  if (!initialized()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::Present", L"compose target is not initialized"));
  }
  assert(impl_->owner_thread() && "ComposeTarget::Present called from non-owner thread");
  const HRESULT hr = impl_->swapchain->Present(sync_interval, flags);
  if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
    const HRESULT reason =
        impl_->device != nullptr ? impl_->device->GetDeviceRemovedReason() : hr;
    return Status(Error::FromHresult(reason, L"Present: device removed/reset"));
  }
  if (FAILED(hr)) {
    return Status(Error::FromHresult(hr, L"IDXGISwapChain1::Present"));
  }
  return Status::Ok();
}

Status ComposeTarget::WaitForFrameLatency(uint32_t timeout_ms) const {
  if (impl_ == nullptr || !impl_->frame_latency_waitable) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)),
                        L"ComposeTarget::WaitForFrameLatency",
                        L"frame-latency waitable object is not available"));
  }
  const DWORD wait_result = ::WaitForSingleObject(impl_->frame_latency_waitable.get(), timeout_ms);
  if (wait_result == WAIT_OBJECT_0) {
    return Status::Ok();
  }
  if (wait_result == WAIT_TIMEOUT) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_TIMEOUT)),
                        L"ComposeTarget::WaitForFrameLatency", L"timed out waiting for a frame"));
  }
  return Status(Error::FromLastError(L"WaitForSingleObject(frame-latency waitable)"));
}

bool ComposeTarget::device_lost() const noexcept {
  if (impl_ == nullptr || impl_->device == nullptr) {
    return false;
  }
  return FAILED(impl_->device->GetDeviceRemovedReason());
}

Status ComposeTarget::CommitDcomp() {
  if (!initialized()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::CommitDcomp", L"compose target is not initialized"));
  }
  const HRESULT hr = impl_->dcomp_device->Commit();
  if (FAILED(hr)) {
    return Status(Error::FromHresult(hr, L"IDCompositionDevice::Commit"));
  }
  return Status::Ok();
}

Status ComposeTarget::CreateChildVisual(IDCompositionVisual2* parent,
                                        IDCompositionVisual2** visual) const {
  if (visual == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"ComposeTarget::CreateChildVisual", L"null out pointer"));
  }
  *visual = nullptr;
  if (!initialized()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::CreateChildVisual", L"compose target is not initialized"));
  }
  ComPtr<IDCompositionVisual2> child;
  HRESULT hr = impl_->dcomp_device->CreateVisual(&child);
  if (FAILED(hr)) {
    return Status(Error::FromHresult(hr, L"IDCompositionDevice2::CreateVisual(child)"));
  }
  if (parent != nullptr) {
    hr = parent->AddVisual(child.Get(), FALSE, nullptr);
    if (FAILED(hr)) {
      return Status(Error::FromHresult(hr, L"IDCompositionVisual2::AddVisual(child)"));
    }
  }
  *visual = child.Detach();
  return Status::Ok();
}

bool IsDeviceLostHresult(HRESULT hr) noexcept {
  return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET ||
         hr == DXGI_ERROR_DEVICE_HUNG || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR ||
         hr == D2DERR_RECREATE_TARGET;
}

Status ComposeTarget::Recreate() {
  const uint32_t w = impl_ != nullptr && impl_->width_px != 0 ? impl_->width_px : 0;
  const uint32_t h = impl_ != nullptr && impl_->height_px != 0 ? impl_->height_px : 0;
  return Recreate(w, h);
}

Status ComposeTarget::Recreate(uint32_t width_px, uint32_t height_px) {
  ComposeTargetDesc saved = impl_ != nullptr ? impl_->desc : ComposeTargetDesc{};
  if (width_px != 0 && height_px != 0) {
    saved.width_px = width_px;
    saved.height_px = height_px;
  }
  Shutdown();
  if (saved.hwnd == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"ComposeTarget::Recreate", L"no previous descriptor"));
  }
  LogInfo(L"ComposeTarget::Recreate: rebuilding D3D11/DComp/swapchain ({}x{}) for hwnd=0x{:X}",
          saved.width_px, saved.height_px, reinterpret_cast<uintptr_t>(saved.hwnd));
  return Initialize(saved);
}

}  // namespace wlp::desktop
