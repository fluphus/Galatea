#include "pipeline/composition_canvas.h"

#include <dxgi1_6.h>

#include <algorithm>

namespace wp {
namespace {

const wchar_t* SwapEffectName(DXGI_SWAP_EFFECT effect) {
    switch (effect) {
        case DXGI_SWAP_EFFECT_FLIP_DISCARD: return L"FLIP_DISCARD";
        case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return L"FLIP_SEQUENTIAL";
        default: return L"other";
    }
}

}  // namespace

CompositionCanvas::~CompositionCanvas() { Release(); }

void CompositionCanvas::Initialize(D3D11Context& context, HWND host_window, SizeU canvas_size,
                                   const Options& options) {
    Release();

    if (!context.initialized()) {
        throw HrError(E_INVALIDARG, "wp: CompositionCanvas needs an initialized D3D11Context");
    }
    if (!host_window) {
        throw HrError(E_INVALIDARG, "wp: CompositionCanvas needs a host HWND");
    }
    if (Empty(canvas_size)) {
        throw HrError(E_INVALIDARG, "wp: CompositionCanvas got an empty canvas size");
    }

    context_ = &context;
    host_window_ = host_window;
    options_ = options;
    canvas_size_ = canvas_size;
    if (options_.buffer_count < 2) {
        options_.buffer_count = 2;
    }
    visual_opacity_ = options_.opacity;
    visual_offset_x_ = 0.0f;
    visual_offset_y_ = 0.0f;

    // --- DComp device / target / visual ---------------------------------
    HRESULT hr = DCompositionCreateDevice3(context.dxgi_device(), IID_PPV_ARGS(&dcomp_device3_));
    if (SUCCEEDED(hr)) {
        info_.dcomp_device3 = true;
        dcomp_device3_.As(&dcomp_device_);
    } else {
        Log(LogLevel::Warning,
            "wp: DCompositionCreateDevice3 failed (" + HresultToString(hr) +
                "); falling back to DCompositionCreateDevice");
        CheckHr(DCompositionCreateDevice(context.dxgi_device(), IID_PPV_ARGS(&dcomp_device_)),
                "DCompositionCreateDevice");
    }
    CheckHr(dcomp_device_->CreateTargetForHwnd(host_window, options_.topmost ? TRUE : FALSE,
                                               target_.GetAddressOf()),
            "IDCompositionDevice::CreateTargetForHwnd");
    CheckHr(dcomp_device_->CreateVisual(visual_.GetAddressOf()),
            "IDCompositionDevice::CreateVisual");
    CheckHr(target_->SetRoot(visual_.Get()), "IDCompositionTarget::SetRoot");
    CheckHr(visual_->SetOffsetX(visual_offset_x_), "IDCompositionVisual::SetOffsetX");
    CheckHr(visual_->SetOffsetY(visual_offset_y_), "IDCompositionVisual::SetOffsetY");
    // Opacity: prefer IDCompositionVisual3::SetOpacity. Some sessions expose
    // only the base DComposition device (Device2/Device3 returned E_NOINTERFACE
    // in the headless capability probe), so fall back to an
    // IDCompositionEffectGroup - identical result, one extra DComp object.
    if (SUCCEEDED(visual_.As(&visual3_))) {
        info_.visual3_opacity = true;
        CheckHr(visual3_->SetOpacity(visual_opacity_), "IDCompositionVisual3::SetOpacity");
    } else {
        CheckHr(dcomp_device_->CreateEffectGroup(opacity_effect_.ReleaseAndGetAddressOf()),
                "IDCompositionDevice::CreateEffectGroup");
        CheckHr(opacity_effect_->SetOpacity(visual_opacity_),
                "IDCompositionEffectGroup::SetOpacity");
        CheckHr(visual_->SetEffect(opacity_effect_.Get()), "IDCompositionVisual::SetEffect");
        info_.effect_group_opacity = true;
    }

    // --- Composition swapchain: try the preferred config, then fall back --
    // FLIP_DISCARD / BufferCount=2 /
    // FRAME_LATENCY_WAITABLE_OBJECT are the target; if the waitable flag is
    // rejected we fall back to 3 buffers + an ID3D11Fence throttle.
    IDXGIFactory2* factory = context.dxgi_factory();
    DXGI_SWAP_EFFECT effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    UINT buffer_count = options_.buffer_count;
    UINT flags = options_.try_frame_latency_waitable
                     ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                     : 0;

    HRESULT create_hr = TryCreateSwapChain(factory, effect, buffer_count, flags);
    if (SUCCEEDED(create_hr)) {
        info_.waitable_enabled = (flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
    } else {
        if ((flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0) {
            info_.waitable_attempt_result = create_hr;
            Log(LogLevel::Warning,
                "wp: composition swapchain rejected FRAME_LATENCY_WAITABLE_OBJECT (" +
                    HresultToString(create_hr) + "); using 3 buffers + D3D11 fence throttle");
        }
        // Keep FLIP_DISCARD, drop the waitable flag, use 3 buffers for latency
        // headroom.
        buffer_count = options_.fallback_three_buffers ? 3 : options_.buffer_count;
        create_hr = TryCreateSwapChain(factory, effect, buffer_count, 0);
        if (FAILED(create_hr)) {
            // Some drivers rejected FLIP_DISCARD on a composition swapchain;
            // Try FLIP_SEQUENTIAL as the final fallback.
            info_.preferred_effect_result = create_hr;
            Log(LogLevel::Warning, "wp: FLIP_DISCARD composition swapchain failed (" +
                                       HresultToString(create_hr) +
                                       "); retrying with FLIP_SEQUENTIAL");
            effect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
            create_hr = TryCreateSwapChain(factory, effect, buffer_count, 0);
        }
        if (FAILED(create_hr)) {
            throw HrError(create_hr,
                          "wp: could not create a composition swapchain (FLIP_DISCARD and "
                          "FLIP_SEQUENTIAL both failed)");
        }
        info_.waitable_enabled = false;
    }

    info_.buffer_count = buffer_count;
    info_.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    info_.alpha_mode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    info_.swap_effect = effect;
    swapchain_flags_ = flags;

    if (info_.waitable_enabled) {
        if (FAILED(swapchain_.As(&swapchain2_))) {
            info_.waitable_enabled = false;
        } else {
            HRESULT latency_hr = swapchain2_->SetMaximumFrameLatency(1);
            if (FAILED(latency_hr)) {
                Log(LogLevel::Warning, "wp: SetMaximumFrameLatency(1) failed (" +
                                           HresultToString(latency_hr) + ")");
            }
            frame_latency_waitable_ = swapchain2_->GetFrameLatencyWaitableObject();
            if (!frame_latency_waitable_) {
                Log(LogLevel::Warning,
                    "wp: GetFrameLatencyWaitableObject returned null; falling back to fence");
                info_.waitable_enabled = false;
            }
        }
    }
    if (!frame_latency_waitable_) {
        CreateFenceThrottle();
    }

    // Attach the swapchain to the single root visual and commit exactly once.
    CheckHr(visual_->SetContent(swapchain_.Get()), "IDCompositionVisual::SetContent");
    Commit();

    Log(LogLevel::Info,
        "wp: CompositionCanvas " + std::to_string(canvas_size.width) + "x" +
            std::to_string(canvas_size.height) + " (" + std::to_string(info_.buffer_count) +
            " buffers, " +
            (info_.waitable_enabled ? "waitable latency=1" : "fence throttle") + ", " +
            WideToUtf8(SwapEffectName(info_.swap_effect)) + ")");
}

HRESULT CompositionCanvas::TryCreateSwapChain(IDXGIFactory2* factory, DXGI_SWAP_EFFECT effect,
                                              UINT buffer_count, UINT flags) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = canvas_size_.width;
    desc.Height = canvas_size_.height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = buffer_count;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = effect;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags = flags;

    swapchain_.Reset();
    swapchain2_.Reset();
    return factory->CreateSwapChainForComposition(context_->device(), &desc, nullptr,
                                                  swapchain_.GetAddressOf());
}

void CompositionCanvas::CreateFenceThrottle() {
    // Fallback path: self-throttle with a fence so at most
    // BufferCount-1 frames are in flight, mirroring SetMaximumFrameLatency(1)
    // for a 2-buffer swapchain / (=2 in flight) for 3 buffers.
    fence_ = context_->CreateFence(0);
    present_fence_value_ = 0;
    fence_wait_event_ = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
    if (!fence_wait_event_) {
        throw HrError(HRESULT_FROM_WIN32(GetLastError()),
                      "wp: CreateEventExW(fence throttle)");
    }
    info_.fence_throttled = true;
    info_.waitable_enabled = false;
}

void CompositionCanvas::Commit() {
    if (dcomp_device_) {
        CheckHr(dcomp_device_->Commit(), "IDCompositionDevice::Commit");
    }
}

void CompositionCanvas::ReleaseBackBufferCache() {
    back_rtv_.Reset();
    back_buffer_.Reset();
    rtv_cache_.clear();
}

void CompositionCanvas::Release() {
    ReleaseBackBufferCache();
    if (fence_wait_event_) {
        CloseHandle(fence_wait_event_);
        fence_wait_event_ = nullptr;
    }
    if (frame_latency_waitable_) {
        CloseHandle(frame_latency_waitable_);
        frame_latency_waitable_ = nullptr;
    }
    swapchain2_.Reset();
    swapchain_.Reset();
    fence_.Reset();
    if (visual_) {
        try {
            visual_->SetContent(nullptr);
        } catch (...) {
        }
    }
    dcomp_device3_.Reset();
    visual3_.Reset();
    opacity_effect_.Reset();
    visual_.Reset();
    target_.Reset();
    dcomp_device_.Reset();
    present_fence_value_ = 0;
    swapchain_flags_ = 0;
    info_ = Info{};
    canvas_size_ = SizeU{};
    options_ = Options{};
    device_lost_ = false;
    present_count_ = 0;
    skipped_frames_ = 0;
    host_window_ = nullptr;
    context_ = nullptr;
}

void CompositionCanvas::Recreate(D3D11Context& context) {
    const HWND saved_window = host_window_;
    const SizeU saved_size = canvas_size_;
    const Options saved_options = options_;
    const float saved_offset_x = visual_offset_x_;
    const float saved_offset_y = visual_offset_y_;
    const float saved_opacity = visual_opacity_;
    if (!saved_window || Empty(saved_size)) {
        throw HrError(E_INVALIDARG, "wp: CompositionCanvas::Recreate without prior Initialize");
    }
    Initialize(context, saved_window, saved_size, saved_options);
    if (saved_offset_x != 0.0f || saved_offset_y != 0.0f) {
        SetVisualOffset(saved_offset_x, saved_offset_y);
    }
    if (saved_opacity != saved_options.opacity) {
        SetOpacity(saved_opacity);
    }
}

bool CompositionCanvas::AcquireFrame(DWORD timeout_ms) {
    if (!swapchain_ || device_lost_) {
        return false;
    }

    if (frame_latency_waitable_) {
        DWORD wait_result = WaitForSingleObjectEx(frame_latency_waitable_, timeout_ms, FALSE);
        if (wait_result != WAIT_OBJECT_0) {
            skipped_frames_++;
            return false;
        }
    } else if (fence_) {
        // At most (buffer_count - 1) presents in flight.
        const uint64_t max_in_flight = info_.buffer_count > 1 ? info_.buffer_count - 1 : 1;
        if (present_fence_value_ > max_in_flight) {
            const uint64_t target = present_fence_value_ - max_in_flight;
            if (!context_->WaitForFence(fence_.Get(), target, fence_wait_event_, timeout_ms)) {
                skipped_frames_++;
                return false;
            }
        }
    }

    HRESULT hr = swapchain_->GetBuffer(0, IID_PPV_ARGS(back_buffer_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        if (IsDeviceLost(hr)) {
            device_lost_ = true;
            return false;
        }
        throw HrError(hr, "wp: IDXGISwapChain::GetBuffer");
    }

    auto it = rtv_cache_.find(back_buffer_.Get());
    if (it != rtv_cache_.end()) {
        back_rtv_ = it->second;
    } else {
        auto rtv = context_->CreateRenderTargetView(back_buffer_.Get());
        back_rtv_ = rtv;
        rtv_cache_.emplace(back_buffer_.Get(), std::move(rtv));
    }
    return true;
}

HRESULT CompositionCanvas::Present() {
    if (!swapchain_ || device_lost_) {
        return E_FAIL;
    }

    // No vsync wait, no Commit: the swapchain content update is picked up by the
    // compositor; DComp properties are committed only on layout changes.
    HRESULT hr = swapchain_->Present(0, 0);
    present_count_++;

    if (!frame_latency_waitable_ && fence_) {
        present_fence_value_++;
        try {
            context_->SignalFence(fence_.Get(), present_fence_value_);
        } catch (const HrError& error) {
            if (IsDeviceLost(error.code())) {
                device_lost_ = true;
            }
            return error.code();
        }
    }

    if (FAILED(hr)) {
        if (IsDeviceLost(hr)) {
            device_lost_ = true;
        }
    }
    return hr;
}

void CompositionCanvas::SetVisualOffset(float offset_x, float offset_y) {
    if (!visual_ || (offset_x == visual_offset_x_ && offset_y == visual_offset_y_)) {
        return;
    }
    visual_offset_x_ = offset_x;
    visual_offset_y_ = offset_y;
    CheckHr(visual_->SetOffsetX(offset_x), "IDCompositionVisual::SetOffsetX");
    CheckHr(visual_->SetOffsetY(offset_y), "IDCompositionVisual::SetOffsetY");
    Commit();
}

void CompositionCanvas::SetOpacity(float opacity) {
    opacity = std::min(1.0f, std::max(0.0f, opacity));
    if (!visual_ || opacity == visual_opacity_) {
        return;
    }
    visual_opacity_ = opacity;
    if (visual3_) {
        CheckHr(visual3_->SetOpacity(opacity), "IDCompositionVisual3::SetOpacity");
    } else if (opacity_effect_) {
        CheckHr(opacity_effect_->SetOpacity(opacity), "IDCompositionEffectGroup::SetOpacity");
    }
    Commit();
}

void CompositionCanvas::Resize(SizeU size) {
    if (!swapchain_) {
        throw HrError(E_FAIL, "wp: CompositionCanvas::Resize before Initialize");
    }
    if (Empty(size) || size == canvas_size_) {
        return;
    }
    ReleaseBackBufferCache();
    CheckHr(swapchain_->ResizeBuffers(info_.buffer_count, size.width, size.height, info_.format,
                                      swapchain_flags_),
            "wp: IDXGISwapChain::ResizeBuffers");
    canvas_size_ = size;
    // No Commit: the swapchain is a live content surface whose buffers were
    // resized in place; only visual properties need the transaction.
    Log(LogLevel::Info, "wp: CompositionCanvas resized to " + std::to_string(size.width) + "x" +
                            std::to_string(size.height));
}

bool CompositionCanvas::WaitForCompositorClock(DWORD timeout_ms) {
    const DWORD result = DCompositionWaitForCompositorClock(0, nullptr, timeout_ms);
    return result != WAIT_TIMEOUT && result != WAIT_FAILED;
}

}  // namespace wp
