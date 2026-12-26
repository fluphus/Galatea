// D3D11 device / immediate context wrapper and resource factories.
//
// Performance rules enforced here:
//   * D3D11_CREATE_DEVICE_BGRA_SUPPORT is always requested (WGC + DComp need it).
//   * D3D11_CREATE_DEVICE_SINGLETHREADED is NEVER requested (incompatible with
//     WGC's internal threads; see the Magpie source comment cited in §3.6).
//   * No per-frame device/resource creation: callers cache shaders, states and
//     views; this class only offers creation helpers.
//   * A single ID3D11Fence is used by the compose thread for frame lifecycle
//     (WGC delayed Close / canvas throttling fallback). Signaling does not
//     Flush(); flush only when a blocking wait is about to happen.
#pragma once

#include "pipeline/common.h"

#include <d3d11_4.h>
#include <dxgi1_6.h>

#include <string>

namespace wp {

class D3D11Context {
public:
    struct Options {
        // Adapter selection. `adapter_index` is an index into the enumeration
        // of non-software adapters; `adapter_luid` (if non-zero) wins.
        UINT adapter_index = 0;
        LUID adapter_luid{};
        bool has_adapter_luid = false;

        // Debug layer: attempted only when requested. If the Graphics Tools
        // feature is missing, device creation is retried without it and
        // `debug_layer_enabled()` stays false (no hard failure).
        bool enable_debug_layer = false;

        // WARP is only useful for headless tests; production wants the GPU that
        // the swapchain/DWM composites on.
        bool allow_warp_fallback = false;

        // Minimum D3D feature level (11.0 is enough for everything here).
        D3D_FEATURE_LEVEL minimum_feature_level = D3D_FEATURE_LEVEL_11_0;
    };

    D3D11Context() = default;
    D3D11Context(const D3D11Context&) = delete;
    D3D11Context& operator=(const D3D11Context&) = delete;
    ~D3D11Context();

    // Throws wp::HrError on failure. Safe to call again (releases first).
    void Initialize(const Options& options = {});

    // Adopt an already-created device/context (e.g. the host ComposeTarget's
    // single device) so capture, area-downscale and the DComp canvas share one
    // immediate context and can sample each other's textures with zero copies.
    // The pointers are borrowed; this wrapper takes its own references.
    void AdoptExisting(ID3D11Device* device, ID3D11DeviceContext* context);

    // Explicit release, e.g. for device-loss recovery (§3.9: stop Present ->
    // release DComp/swapchain -> Release() -> Initialize() -> rebuild).
    void Release();

    bool initialized() const noexcept { return device_ != nullptr; }

    ID3D11Device* device() const noexcept { return device_.Get(); }
    ID3D11DeviceContext* immediate_context() const noexcept { return context_.Get(); }
    IDXGIDevice* dxgi_device() const noexcept { return dxgi_device_.Get(); }
    IDXGIAdapter1* adapter() const noexcept { return adapter_.Get(); }
    IDXGIFactory2* dxgi_factory() const noexcept { return factory_.Get(); }

    bool debug_layer_enabled() const noexcept { return debug_layer_enabled_; }
    D3D_FEATURE_LEVEL feature_level() const noexcept { return feature_level_; }
    const std::wstring& adapter_description() const noexcept { return adapter_description_; }
    LUID adapter_luid() const noexcept { return adapter_luid_; }

    // --- Resources ------------------------------------------------------
    ComPtr<ID3D11Buffer> CreateBuffer(const D3D11_BUFFER_DESC& desc,
                                      const D3D11_SUBRESOURCE_DATA* initial = nullptr) const;
    ComPtr<ID3D11Texture2D> CreateTexture2D(const D3D11_TEXTURE2D_DESC& desc,
                                            const D3D11_SUBRESOURCE_DATA* initial = nullptr) const;

    // Default-usage BGRA texture suitable for WGC-compatible sampling and as a
    // render target (the canvas is not this: canvas lives in the swapchain).
    ComPtr<ID3D11Texture2D> CreateBgraTexture(
        SizeU size, UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
        UINT misc_flags = 0, UINT mip_levels = 1) const;

    // Retain one copy of the source bytes. Optional sRGB decoding is a
    // second view of the same texture, not another full-resolution image.
    struct BgraCache {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> raw;
        ComPtr<ID3D11ShaderResourceView> srgb;
    };
    BgraCache CreateBgraCache(SizeU size, bool allow_srgb_view) const;

    // FP16 scratch used only by the f>4 prefilter path (two reusable ping-pong textures).
    ComPtr<ID3D11Texture2D> CreateFp16Texture(
        SizeU size, UINT bind_flags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
        UINT mip_levels = 1) const;

    ComPtr<ID3D11ShaderResourceView> CreateShaderResourceView(
        ID3D11Resource* resource, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN, UINT first_mip = 0,
        UINT mip_count = 1) const;
    ComPtr<ID3D11RenderTargetView> CreateRenderTargetView(
        ID3D11Resource* resource, DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN) const;

    ComPtr<ID3D11SamplerState> CreateSampler(const D3D11_SAMPLER_DESC& desc) const;
    ComPtr<ID3D11SamplerState> CreatePointClampSampler() const;
    ComPtr<ID3D11BlendState> CreatePremultipliedBlendState() const;
    ComPtr<ID3D11RasterizerState> CreateScissorRasterizerState() const;
    ComPtr<ID3D11DepthStencilState> CreateDepthDisabledState() const;

    // --- Fence / frame lifecycle ---------------------------------------
    ComPtr<ID3D11Fence> CreateFence(UINT64 initial_value = 0) const;

    // Signal on the immediate context; never Flushes (callers that are about
    // to block call WaitForFence which flushes first).
    void SignalFence(ID3D11Fence* fence, UINT64 value) const;

    static bool IsFenceComplete(ID3D11Fence* fence, UINT64 value) noexcept;

    // Blocking wait (only for the fallback path / teardown; the render loop
    // polls GetCompletedValue instead). Flushes the immediate context before
    // blocking - the only place Flush() is allowed in this path.
    // Returns false on timeout or fence/event failure.
    bool WaitForFence(ID3D11Fence* fence, UINT64 value, HANDLE event, DWORD timeout_ms);

    // --- Diagnostics ----------------------------------------------------
    // S_OK if the device is alive, or the removal reason.
    HRESULT GetDeviceRemovedReason() const noexcept;
    bool IsDeviceLost() const noexcept;

    // Optional integration helper: adapter-local video memory (budget/usage in
    // bytes) via IDXGIAdapter3::QueryVideoMemoryInfo, used by §3.8 checks.
    bool QueryVideoMemory(uint64_t& budget_bytes, uint64_t& usage_bytes) const;

private:
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11Device5> device5_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11DeviceContext4> context4_;
    ComPtr<IDXGIDevice> dxgi_device_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIAdapter3> adapter3_;
    ComPtr<IDXGIFactory2> factory_;

    D3D_FEATURE_LEVEL feature_level_ = D3D_FEATURE_LEVEL_11_0;
    bool debug_layer_enabled_ = false;
    std::wstring adapter_description_;
    LUID adapter_luid_{};
};

}  // namespace wp
