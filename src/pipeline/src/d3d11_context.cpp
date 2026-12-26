#include "pipeline/d3d11_context.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

namespace wp {
namespace {

constexpr D3D_FEATURE_LEVEL kFeatureLevelsWith11_1[] = {
    D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
    D3D_FEATURE_LEVEL_10_0};

constexpr D3D_FEATURE_LEVEL kFeatureLevelsNo11_1[] = {
    D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};

HRESULT CreateDeviceAttempt(IDXGIAdapter1* adapter, D3D_DRIVER_TYPE driver_type, UINT flags,
                            bool include_11_1, ID3D11Device** device,
                            D3D_FEATURE_LEVEL* feature_level,
                            ID3D11DeviceContext** context) {
    const D3D_FEATURE_LEVEL* levels = include_11_1 ? kFeatureLevelsWith11_1 : kFeatureLevelsNo11_1;
    UINT level_count = include_11_1 ? static_cast<UINT>(std::size(kFeatureLevelsWith11_1))
                                    : static_cast<UINT>(std::size(kFeatureLevelsNo11_1));
    return D3D11CreateDevice(adapter, driver_type, nullptr, flags, levels, level_count,
                             D3D11_SDK_VERSION, device, feature_level, context);
}

}  // namespace

D3D11Context::~D3D11Context() { Release(); }

void D3D11Context::Initialize(const Options& options) {
    Release();

    // --- DXGI factory ---------------------------------------------------
    ComPtr<IDXGIFactory2> factory;
    CheckHr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");

    // --- Adapter selection ---------------------------------------------
    // Enumerate non-software adapters; fall back to any adapter only when no
    // hardware adapter exists (headless test machines).
    ComPtr<IDXGIAdapter1> chosen;
    std::vector<ComPtr<IDXGIAdapter1>> hardware_adapters;
    std::vector<ComPtr<IDXGIAdapter1>> all_adapters;
    for (UINT index = 0;; ++index) {
        ComPtr<IDXGIAdapter1> candidate;
        if (factory->EnumAdapters1(index, candidate.ReleaseAndGetAddressOf()) ==
            DXGI_ERROR_NOT_FOUND) {
            break;
        }
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
            (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
            all_adapters.push_back(candidate);
        } else {
            hardware_adapters.push_back(candidate);
            all_adapters.push_back(candidate);
        }
    }

    auto& candidates = hardware_adapters.empty() ? all_adapters : hardware_adapters;
    if (candidates.empty()) {
        throw HrError(E_FAIL, "wp: no DXGI adapters available");
    }

    if (options.has_adapter_luid) {
        for (auto& candidate : candidates) {
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(candidate->GetDesc1(&desc)) &&
                std::memcmp(&desc.AdapterLuid, &options.adapter_luid, sizeof(LUID)) == 0) {
                chosen = candidate;
                break;
            }
        }
        if (!chosen) {
            Log(LogLevel::Warning, "wp: requested adapter LUID not found, using default adapter");
        }
    }
    if (!chosen) {
        const UINT index = std::min<UINT>(options.adapter_index,
                                          static_cast<UINT>(candidates.size() - 1));
        chosen = candidates[index];
    }

    // --- Device creation ------------------------------------------------
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (options.enable_debug_layer) {
        flags |= D3D11_CREATE_DEVICE_DEBUG;
    }

    D3D_FEATURE_LEVEL feature_level = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;

    HRESULT hr = CreateDeviceAttempt(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, flags,
                                     /*include_11_1=*/true, device.GetAddressOf(),
                                     &feature_level, context.GetAddressOf());
    if (hr == E_INVALIDARG) {
        // 11_1 runtime not available; retry without that feature level.
        hr = CreateDeviceAttempt(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, flags, false,
                                 device.GetAddressOf(), &feature_level,
                                 context.GetAddressOf());
    }

    if (FAILED(hr) && (flags & D3D11_CREATE_DEVICE_DEBUG) != 0) {
        // The D3D11 debug layer is an optional Windows "Graphics Tools"
        // feature. Retry without it rather than failing the whole pipeline.
        Log(LogLevel::Warning,
            "wp: D3D11 debug layer unavailable (" + HresultToString(hr) +
                "); retrying without D3D11_CREATE_DEVICE_DEBUG");
        flags &= ~static_cast<UINT>(D3D11_CREATE_DEVICE_DEBUG);
        hr = CreateDeviceAttempt(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, flags, true,
                                 device.GetAddressOf(), &feature_level,
                                 context.GetAddressOf());
        if (hr == E_INVALIDARG) {
            hr = CreateDeviceAttempt(chosen.Get(), D3D_DRIVER_TYPE_UNKNOWN, flags, false,
                                     device.GetAddressOf(), &feature_level,
                                     context.GetAddressOf());
        }
    }

    bool using_warp = false;
    if (FAILED(hr) && options.allow_warp_fallback) {
        Log(LogLevel::Warning, "wp: hardware device creation failed (" + HresultToString(hr) +
                                   "); falling back to WARP");
        chosen.Reset();
        using_warp = true;
        hr = CreateDeviceAttempt(nullptr, D3D_DRIVER_TYPE_WARP, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                 true, device.GetAddressOf(), &feature_level,
                                 context.GetAddressOf());
        if (hr == E_INVALIDARG) {
            hr = CreateDeviceAttempt(nullptr, D3D_DRIVER_TYPE_WARP,
                                     D3D11_CREATE_DEVICE_BGRA_SUPPORT, false,
                                     device.GetAddressOf(), &feature_level,
                                     context.GetAddressOf());
        }
    }

    if (FAILED(hr)) {
        throw HrError(hr, "wp: D3D11CreateDevice");
    }
    if (feature_level < options.minimum_feature_level) {
        throw HrError(E_FAIL, "wp: D3D11 feature level below the required minimum");
    }

    // --- Retrieve the rest of the interfaces ---------------------------
    ComPtr<IDXGIDevice> dxgi_device;
    CheckHr(device.As(&dxgi_device), "ID3D11Device -> IDXGIDevice");

    ComPtr<IDXGIAdapter1> device_adapter;
    if (!using_warp) {
        ComPtr<IDXGIAdapter> generic_adapter;
        CheckHr(dxgi_device->GetAdapter(generic_adapter.GetAddressOf()),
                "IDXGIDevice::GetAdapter");
        CheckHr(generic_adapter.As(&device_adapter), "IDXGIAdapter -> IDXGIAdapter1");
    }

    ComPtr<IDXGIFactory2> device_factory;
    if (device_adapter) {
        ComPtr<IDXGIFactory1> parent_factory;
        if (SUCCEEDED(device_adapter->GetParent(IID_PPV_ARGS(parent_factory.GetAddressOf())))) {
            parent_factory.As(&device_factory);
        }
    }
    if (!device_factory) {
        device_factory = factory;
    }

    ComPtr<ID3D11Device5> device5;
    if (FAILED(device.As(&device5))) {
        // ID3D11Device5 (fences) exists since Windows 10; a missing interface
        // means we cannot satisfy the fence-based frame lifecycle.
        throw HrError(E_NOINTERFACE, "wp: ID3D11Device5 unavailable (fences required)");
    }

    ComPtr<ID3D11DeviceContext4> context4;
    if (FAILED(context.As(&context4))) {
        throw HrError(E_NOINTERFACE, "wp: ID3D11DeviceContext4 unavailable (fences required)");
    }

    ComPtr<IDXGIAdapter3> adapter3;
    if (device_adapter) {
        device_adapter.As(&adapter3);
    }

    device_ = std::move(device);
    device5_ = std::move(device5);
    context_ = std::move(context);
    context4_ = std::move(context4);
    dxgi_device_ = std::move(dxgi_device);
    adapter_ = std::move(device_adapter);
    adapter3_ = std::move(adapter3);
    factory_ = std::move(device_factory);
    feature_level_ = feature_level;
    debug_layer_enabled_ = (flags & D3D11_CREATE_DEVICE_DEBUG) != 0;

    if (adapter_) {
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(adapter_->GetDesc1(&desc))) {
            adapter_description_ = desc.Description;
            adapter_luid_ = desc.AdapterLuid;
        }
    }

    {
        char buffer[512];
        _snprintf_s(buffer, sizeof(buffer), _TRUNCATE,
                    "wp: D3D11 device created (feature level 0x%X, debug=%d, warp=%d, adapter=%s)",
                    static_cast<unsigned>(feature_level_), debug_layer_enabled_ ? 1 : 0,
                    using_warp ? 1 : 0,
                    WideToUtf8(adapter_description_).c_str());
        Log(LogLevel::Info, buffer);
    }
}

void D3D11Context::AdoptExisting(ID3D11Device* device, ID3D11DeviceContext* context) {
    if (device == nullptr || context == nullptr) {
        throw HrError(E_INVALIDARG, "wp: AdoptExisting requires non-null device and context");
    }
    Release();

    ComPtr<ID3D11Device> adopted_device(device);
    ComPtr<ID3D11DeviceContext> adopted_context(context);

    ComPtr<IDXGIDevice> dxgi_device;
    CheckHr(adopted_device.As(&dxgi_device), "ID3D11Device -> IDXGIDevice");

    ComPtr<IDXGIAdapter> generic_adapter;
    CheckHr(dxgi_device->GetAdapter(generic_adapter.GetAddressOf()), "IDXGIDevice::GetAdapter");
    ComPtr<IDXGIAdapter1> adapter;
    CheckHr(generic_adapter.As(&adapter), "IDXGIAdapter -> IDXGIAdapter1");

    ComPtr<IDXGIFactory2> factory;
    {
        ComPtr<IDXGIFactory1> parent_factory;
        if (SUCCEEDED(adapter->GetParent(IID_PPV_ARGS(parent_factory.GetAddressOf())))) {
            parent_factory.As(&factory);
        }
    }

    ComPtr<ID3D11Device5> device5;
    CheckHr(adopted_device.As(&device5), "ID3D11Device -> ID3D11Device5 (fences)");
    ComPtr<ID3D11DeviceContext4> context4;
    CheckHr(adopted_context.As(&context4), "ID3D11DeviceContext -> ID3D11DeviceContext4");

    ComPtr<IDXGIAdapter3> adapter3;
    adapter.As(&adapter3);

    device_ = std::move(adopted_device);
    device5_ = std::move(device5);
    context_ = std::move(adopted_context);
    context4_ = std::move(context4);
    dxgi_device_ = std::move(dxgi_device);
    adapter_ = std::move(adapter);
    adapter3_ = std::move(adapter3);
    factory_ = std::move(factory);
    feature_level_ = device_->GetFeatureLevel();
    debug_layer_enabled_ = false;

    DXGI_ADAPTER_DESC1 desc{};
    if (adapter_ && SUCCEEDED(adapter_->GetDesc1(&desc))) {
        adapter_description_ = desc.Description;
        adapter_luid_ = desc.AdapterLuid;
    }
    {
        char buffer[256];
        _snprintf_s(buffer, sizeof(buffer), _TRUNCATE,
                    "wp: adopted existing D3D11 device/context (feature level 0x%X)",
                    static_cast<unsigned>(feature_level_));
        Log(LogLevel::Info, buffer);
    }
}

void D3D11Context::Release() {
    adapter3_.Reset();
    factory_.Reset();
    adapter_.Reset();
    dxgi_device_.Reset();
    context4_.Reset();
    context_.Reset();
    device5_.Reset();
    device_.Reset();
    feature_level_ = D3D_FEATURE_LEVEL_11_0;
    debug_layer_enabled_ = false;
    adapter_description_.clear();
    adapter_luid_ = LUID{};
}

// ---------------------------------------------------------------------------
// Resource factories
// ---------------------------------------------------------------------------
ComPtr<ID3D11Buffer> D3D11Context::CreateBuffer(
    const D3D11_BUFFER_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial) const {
    ComPtr<ID3D11Buffer> buffer;
    CheckHr(device_->CreateBuffer(&desc, initial, buffer.GetAddressOf()),
            "ID3D11Device::CreateBuffer");
    return buffer;
}

ComPtr<ID3D11Texture2D> D3D11Context::CreateTexture2D(
    const D3D11_TEXTURE2D_DESC& desc, const D3D11_SUBRESOURCE_DATA* initial) const {
    ComPtr<ID3D11Texture2D> texture;
    CheckHr(device_->CreateTexture2D(&desc, initial, texture.GetAddressOf()),
            "ID3D11Device::CreateTexture2D");
    return texture;
}

ComPtr<ID3D11Texture2D> D3D11Context::CreateBgraTexture(SizeU size, UINT bind_flags,
                                                        UINT misc_flags,
                                                        UINT mip_levels) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size.width;
    desc.Height = size.height;
    desc.MipLevels = mip_levels;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    desc.CPUAccessFlags = 0;
    desc.MiscFlags = misc_flags;
    return CreateTexture2D(desc);
}

D3D11Context::BgraCache D3D11Context::CreateBgraCache(SizeU size, bool allow_srgb_view) const {
    constexpr auto srgb = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    constexpr UINT needed = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD;
    UINT supported = 0;
    if (allow_srgb_view && SUCCEEDED(device_->CheckFormatSupport(srgb, &supported)) &&
        (supported & needed) == needed) {
        try {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = size.width;
            desc.Height = size.height;
            desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
            desc.Format = DXGI_FORMAT_B8G8R8A8_TYPELESS;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            BgraCache cache;
            cache.texture = CreateTexture2D(desc);
            cache.raw = CreateShaderResourceView(cache.texture.Get(), DXGI_FORMAT_B8G8R8A8_UNORM);
            cache.srgb = CreateShaderResourceView(cache.texture.Get(), srgb);
            return cache;
        } catch (const HrError& error) {
            if (wp::IsDeviceLost(error.code()) || error.code() == E_OUTOFMEMORY) throw;
            // Unsupported view pairing. Fall back to shader decoding.
        }
    }
    BgraCache cache;
    cache.texture = CreateBgraTexture(size, D3D11_BIND_SHADER_RESOURCE);
    cache.raw = CreateShaderResourceView(cache.texture.Get());
    return cache;
}

ComPtr<ID3D11Texture2D> D3D11Context::CreateFp16Texture(SizeU size, UINT bind_flags,
                                                        UINT mip_levels) const {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = size.width;
    desc.Height = size.height;
    desc.MipLevels = mip_levels;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = bind_flags;
    return CreateTexture2D(desc);
}

ComPtr<ID3D11ShaderResourceView> D3D11Context::CreateShaderResourceView(
    ID3D11Resource* resource, DXGI_FORMAT format, UINT first_mip, UINT mip_count) const {
    D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
    if (format == DXGI_FORMAT_UNKNOWN) {
        D3D11_RESOURCE_DIMENSION dimension = D3D11_RESOURCE_DIMENSION_UNKNOWN;
        resource->GetType(&dimension);
        if (dimension == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC texture_desc{};
            static_cast<ID3D11Texture2D*>(resource)->GetDesc(&texture_desc);
            desc.Format = texture_desc.Format;
            mip_count = std::min<UINT>(mip_count, texture_desc.MipLevels - first_mip);
        } else {
            throw HrError(E_INVALIDARG, "wp: CreateShaderResourceView needs explicit format");
        }
    } else {
        desc.Format = format;
    }
    desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MostDetailedMip = first_mip;
    desc.Texture2D.MipLevels = mip_count;

    ComPtr<ID3D11ShaderResourceView> view;
    CheckHr(device_->CreateShaderResourceView(resource, &desc, view.GetAddressOf()),
            "ID3D11Device::CreateShaderResourceView");
    return view;
}

ComPtr<ID3D11RenderTargetView> D3D11Context::CreateRenderTargetView(
    ID3D11Resource* resource, DXGI_FORMAT format) const {
    D3D11_RENDER_TARGET_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (format == DXGI_FORMAT_UNKNOWN) {
        D3D11_TEXTURE2D_DESC texture_desc{};
        static_cast<ID3D11Texture2D*>(resource)->GetDesc(&texture_desc);
        desc.Format = texture_desc.Format;
    } else {
        desc.Format = format;
    }
    ComPtr<ID3D11RenderTargetView> view;
    CheckHr(device_->CreateRenderTargetView(resource, &desc, view.GetAddressOf()),
            "ID3D11Device::CreateRenderTargetView");
    return view;
}

ComPtr<ID3D11SamplerState> D3D11Context::CreateSampler(const D3D11_SAMPLER_DESC& desc) const {
    ComPtr<ID3D11SamplerState> sampler;
    CheckHr(device_->CreateSamplerState(&desc, sampler.GetAddressOf()),
            "ID3D11Device::CreateSamplerState");
    return sampler;
}

ComPtr<ID3D11SamplerState> D3D11Context::CreatePointClampSampler() const {
    D3D11_SAMPLER_DESC desc{};
    desc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    desc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.MinLOD = 0.0f;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    return CreateSampler(desc);
}

ComPtr<ID3D11BlendState> D3D11Context::CreatePremultipliedBlendState() const {
    D3D11_BLEND_DESC desc{};
    desc.AlphaToCoverageEnable = FALSE;
    desc.IndependentBlendEnable = FALSE;
    D3D11_RENDER_TARGET_BLEND_DESC& rt = desc.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_ONE;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

    ComPtr<ID3D11BlendState> state;
    CheckHr(device_->CreateBlendState(&desc, state.GetAddressOf()),
            "ID3D11Device::CreateBlendState");
    return state;
}

ComPtr<ID3D11RasterizerState> D3D11Context::CreateScissorRasterizerState() const {
    D3D11_RASTERIZER_DESC desc{};
    desc.FillMode = D3D11_FILL_SOLID;
    desc.CullMode = D3D11_CULL_NONE;
    desc.FrontCounterClockwise = FALSE;
    desc.DepthBias = 0;
    desc.DepthBiasClamp = 0.0f;
    desc.SlopeScaledDepthBias = 0.0f;
    desc.DepthClipEnable = TRUE;
    desc.ScissorEnable = TRUE;
    desc.MultisampleEnable = FALSE;
    desc.AntialiasedLineEnable = FALSE;

    ComPtr<ID3D11RasterizerState> state;
    CheckHr(device_->CreateRasterizerState(&desc, state.GetAddressOf()),
            "ID3D11Device::CreateRasterizerState");
    return state;
}

ComPtr<ID3D11DepthStencilState> D3D11Context::CreateDepthDisabledState() const {
    D3D11_DEPTH_STENCIL_DESC desc{};
    desc.DepthEnable = FALSE;
    desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = D3D11_COMPARISON_ALWAYS;
    desc.StencilEnable = FALSE;
    ComPtr<ID3D11DepthStencilState> state;
    CheckHr(device_->CreateDepthStencilState(&desc, state.GetAddressOf()),
            "ID3D11Device::CreateDepthStencilState");
    return state;
}

// ---------------------------------------------------------------------------
// Fences
// ---------------------------------------------------------------------------
ComPtr<ID3D11Fence> D3D11Context::CreateFence(UINT64 initial_value) const {
    ComPtr<ID3D11Fence> fence;
    CheckHr(device5_->CreateFence(initial_value, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)),
            "ID3D11Device5::CreateFence");
    return fence;
}

void D3D11Context::SignalFence(ID3D11Fence* fence, UINT64 value) const {
    if (!fence) {
        throw HrError(E_INVALIDARG, "wp: SignalFence got a null fence");
    }
    CheckHr(context4_->Signal(fence, value), "ID3D11DeviceContext4::Signal");
}

bool D3D11Context::IsFenceComplete(ID3D11Fence* fence, UINT64 value) noexcept {
    if (!fence) {
        return true;
    }
    return fence->GetCompletedValue() >= value;
}

bool D3D11Context::WaitForFence(ID3D11Fence* fence, UINT64 value, HANDLE event,
                                DWORD timeout_ms) {
    if (!fence) {
        return true;
    }
    if (fence->GetCompletedValue() >= value) {
        return true;
    }
    if (!context_) {
        return false;
    }

    HANDLE wait_event = event;
    bool owns_event = false;
    if (!wait_event) {
        wait_event = CreateEventExW(nullptr, nullptr, 0, EVENT_ALL_ACCESS);
        if (!wait_event) {
            return false;
        }
        owns_event = true;
    }

    HRESULT hr = fence->SetEventOnCompletion(value, wait_event);
    if (FAILED(hr)) {
        if (owns_event) {
            CloseHandle(wait_event);
        }
        return false;
    }

    // This is the only allowed Flush(): immediately before a blocking wait.
    context_->Flush();
    DWORD wait_result = WaitForSingleObjectEx(wait_event, timeout_ms, FALSE);

    if (owns_event) {
        CloseHandle(wait_event);
    }
    return wait_result == WAIT_OBJECT_0;
}

// ---------------------------------------------------------------------------
// Diagnostics
// ---------------------------------------------------------------------------
HRESULT D3D11Context::GetDeviceRemovedReason() const noexcept {
    if (!device_) {
        return E_FAIL;
    }
    return device_->GetDeviceRemovedReason();
}

bool D3D11Context::IsDeviceLost() const noexcept {
    return FAILED(GetDeviceRemovedReason());
}

bool D3D11Context::QueryVideoMemory(uint64_t& budget_bytes, uint64_t& usage_bytes) const {
    budget_bytes = 0;
    usage_bytes = 0;
    if (!adapter3_) {
        return false;
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (FAILED(adapter3_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
        return false;
    }
    budget_bytes = info.Budget;
    usage_bytes = info.CurrentUsage;
    return true;
}

}  // namespace wp
