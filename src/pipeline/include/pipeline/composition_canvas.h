// DirectComposition canvas: one target + one visual + one composition swapchain.
//
// Design:
//   * CreateSwapChainForComposition, FLIP_DISCARD (fallback FLIP_SEQUENTIAL),
//     B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, Scaling = STRETCH.
//   * BufferCount = 2 and FRAME_LATENCY_WAITABLE_OBJECT + SetMaximumFrameLatency(1)
//     for minimum latency. If the waitable flag is rejected on the composition
//     swapchain, fall back to 3 buffers and
//     self-throttle with an ID3D11Fence (at most 2 frames in flight).
//   * Present(0, 0): no vsync wait, no DwmFlush, and - critically - NO Commit
//     per frame. DComp properties are transactional; only layout/visual property
//     changes call Commit().
//   * The compose thread owns all calls after Initialize.
//
// This class does not create or own the host HWND (the desktop-layer module
// parents it under Progman/SHELLDLL_DefView with WS_EX_NOREDIRECTIONBITMAP).
#pragma once

#include "pipeline/common.h"
#include "pipeline/d3d11_context.h"

#include <dcomp.h>

#include <cstdint>
#include <unordered_map>

namespace wp {

class CompositionCanvas {
public:
    struct Options {
        // 2 = lowest latency / lowest memory. Ignored for the
        // fence fallback, which needs 3 buffers.
        UINT buffer_count = 2;

        // Try FRAME_LATENCY_WAITABLE_OBJECT + SetMaximumFrameLatency(1) first.
        bool try_frame_latency_waitable = true;

        // When the waitable flag is unsupported: 3 buffers + self-built fence
        // throttle. If false, fail instead of falling back.
        bool fallback_three_buffers = true;

        // DCompositionCreateTargetForHwnd(hwnd, topmost). The wallpaper canvas
        // is always a child under Progman, so FALSE is the norm.
        bool topmost = false;

        // Initial visual opacity (1.0 for visible canvas).
        float opacity = 1.0f;
    };

    struct Info {
        bool waitable_enabled = false;   // decision input for the power machine
        bool fence_throttled = false;    // fence fallback active
        UINT buffer_count = 0;
        DXGI_FORMAT format = DXGI_FORMAT_B8G8R8A8_UNORM;
        DXGI_ALPHA_MODE alpha_mode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        DXGI_SWAP_EFFECT swap_effect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        bool dcomp_device3 = false;      // DCompositionCreateDevice3 succeeded
        bool visual3_opacity = false;    // IDCompositionVisual3::SetOpacity available
        bool effect_group_opacity = false;  // fallback opacity via effect group
        HRESULT waitable_attempt_result = S_OK;  // first failure when fallback used
        HRESULT preferred_effect_result = S_OK;  // FLIP_DISCARD failure, if any
    };

    CompositionCanvas() = default;
    CompositionCanvas(const CompositionCanvas&) = delete;
    CompositionCanvas& operator=(const CompositionCanvas&) = delete;
    ~CompositionCanvas();

    // Creates the DComp device/target/visual and the composition swapchain,
    // sizes it to `canvas_size` and does the ONE initial Commit. Throws
    // wp::HrError when no swapchain configuration can be created or when the
    // host HWND is invalid.
    void Initialize(D3D11Context& context, HWND host_window, SizeU canvas_size,
                    const Options& options = {});
    // Tears down the DComp/swapchain objects and recreates them against a fresh
    // D3D11Context using the previously configured host HWND, size, and options.
    void Recreate(D3D11Context& context);
    void Release();

    bool initialized() const noexcept { return swapchain_ != nullptr; }
    const Info& info() const noexcept { return info_; }
    const Options& options() const noexcept { return options_; }

    // --- Frame loop -------------------------------------------------------
    // Waits for the throttle object (waitable or fence) up to `timeout_ms` and
    // resolves the current back buffer + cached RTV. Returns false on timeout
    // or device loss (skip the frame). Throws on unexpected HRESULTs.
    bool AcquireFrame(DWORD timeout_ms);
    ID3D11Texture2D* back_buffer() const noexcept { return back_buffer_.Get(); }
    ID3D11RenderTargetView* render_target_view() const noexcept { return back_rtv_.Get(); }
    SizeU canvas_size() const noexcept { return canvas_size_; }

    // Present(0, 0). No vsync wait; no Commit. Returns the HRESULT for the
    // caller's device-loss handling (DXGI_STATUS_OCCLUDED counts as success).
    HRESULT Present();

    // --- Layout (transactional; commits only when something changed) ------
    // Visual offset in DIPs/pixels (the visual is identity-scaled 1:1 with
    // physical pixels). Commits at most once per call and only when changed.
    void SetVisualOffset(float offset_x, float offset_y);
    void SetOpacity(float opacity);
    void SetVisible(bool visible) { SetOpacity(visible ? 1.0f : 0.0f); }

    // Recreates swapchain buffers for a new canvas size. No Commit needed
    // (swapchain content is a live surface), but call it only with no present
    // in flight (the compose loop calls it right after AcquireFrame).
    void Resize(SizeU size);

    // --- Integration accessors -------------------------------------------
    IDCompositionDevice* dcomp_device() const noexcept { return dcomp_device_.Get(); }
    IDCompositionTarget* dcomp_target() const noexcept { return target_.Get(); }
    IDCompositionVisual* root_visual() const noexcept { return visual_.Get(); }
    IDXGISwapChain1* swapchain() const noexcept { return swapchain_.Get(); }
    HANDLE frame_latency_waitable() const noexcept { return frame_latency_waitable_; }
    bool waitable_based() const noexcept { return frame_latency_waitable_ != nullptr; }

    bool device_lost() const noexcept { return device_lost_; }
    uint64_t present_count() const noexcept { return present_count_; }
    uint64_t skipped_frames() const noexcept { return skipped_frames_; }

    // Waits for the next compositor clock tick (Windows 11 22000+). Returns
    // false when the API is unavailable or the wait timed out. Use this as the
    // frame pacing signal when no new capture frame arrives but a software
    // cursor animation must be presented.
    static bool WaitForCompositorClock(DWORD timeout_ms);

private:
    HRESULT TryCreateSwapChain(IDXGIFactory2* factory, DXGI_SWAP_EFFECT effect, UINT buffer_count,
                               UINT flags);
    void CreateFenceThrottle();
    void ReleaseBackBufferCache();
    void Commit();

    D3D11Context* context_ = nullptr;
    HWND host_window_ = nullptr;
    Options options_{};
    Info info_{};
    SizeU canvas_size_{};

    ComPtr<IDCompositionDevice3> dcomp_device3_;
    ComPtr<IDCompositionDevice> dcomp_device_;
    ComPtr<IDCompositionTarget> target_;
    ComPtr<IDCompositionVisual> visual_;
    // SetOpacity lives on IDCompositionVisual3; when a session only exposes the
    // base DComp device (observed on the target machine: Device2/Device3 return
    // E_NOINTERFACE), opacity goes through an IDCompositionEffectGroup instead.
    ComPtr<IDCompositionVisual3> visual3_;
    ComPtr<IDCompositionEffectGroup> opacity_effect_;
    ComPtr<IDXGISwapChain1> swapchain_;
    ComPtr<IDXGISwapChain2> swapchain2_;

    HANDLE frame_latency_waitable_ = nullptr;

    ComPtr<ID3D11Fence> fence_;
    HANDLE fence_wait_event_ = nullptr;
    uint64_t present_fence_value_ = 0;
    UINT swapchain_flags_ = 0;

    ComPtr<ID3D11Texture2D> back_buffer_;
    ComPtr<ID3D11RenderTargetView> back_rtv_;
    std::unordered_map<ID3D11Texture2D*, ComPtr<ID3D11RenderTargetView>> rtv_cache_;

    float visual_offset_x_ = 0.0f;
    float visual_offset_y_ = 0.0f;
    float visual_opacity_ = 1.0f;
    bool device_lost_ = false;
    uint64_t present_count_ = 0;
    uint64_t skipped_frames_ = 0;
};

}  // namespace wp
