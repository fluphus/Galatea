#include "pipeline/wgc_capture.h"

#include "pipeline/detail/wgc_interop.h"

#include <chrono>
#include <utility>

namespace wp {
namespace {

using namespace winrt::Windows::Graphics::Capture;
using winrt::Windows::Graphics::DirectX::DirectXPixelFormat;

DirectXPixelFormat ToDirectXPixelFormat(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
            return DirectXPixelFormat::B8G8R8A8UIntNormalized;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return DirectXPixelFormat::R16G16B16A16Float;
        default:
            throw HrError(E_INVALIDARG, "wp: WGC frame format must be BGRA8 or FP16");
    }
}

// HWND -> GraphicsCaptureItem via the interop activation factory.
GraphicsCaptureItem CreateItemForWindow(HWND window) {
    auto interop =
        winrt::get_activation_factory<GraphicsCaptureItem,
                                      wgc_interop::IGraphicsCaptureItemInterop>();
    winrt::com_ptr<::IUnknown> unknown;
    CheckHr(interop->CreateForWindow(window, winrt::guid_of<GraphicsCaptureItem>(),
                                     unknown.put_void()),
            "IGraphicsCaptureItemInterop::CreateForWindow");
    return unknown.as<GraphicsCaptureItem>();
}

SizeU ToSizeU(winrt::Windows::Graphics::SizeInt32 size) noexcept {
    SizeU result;
    result.width = size.Width > 0 ? static_cast<uint32_t>(size.Width) : 0;
    result.height = size.Height > 0 ? static_cast<uint32_t>(size.Height) : 0;
    return result;
}

void LogWinrtFailure(const char* what, const winrt::hresult_error& error) {
    Log(LogLevel::Warning,
        std::string("wp: ") + what + " failed: " + HresultToString(error.code()));
}

}  // namespace

// ---------------------------------------------------------------------------
// WgcFrame
// ---------------------------------------------------------------------------
void WgcFrame::Close() noexcept {
    view_.Reset();
    texture_.Reset();
    if (frame_) {
        try {
            frame_.Close();  // Direct3D11CaptureFrame implements IClosable.
        } catch (...) {
            // Teardown must never throw; the reference drop below is enough.
        }
        frame_ = nullptr;
    }
    texture_desc_ = D3D11_TEXTURE2D_DESC{};
}

bool WgcFrame::ResolveTexture() {
    if (texture_) {
        return true;
    }
    if (!frame_) {
        return false;
    }
    try {
        auto surface = frame_.Surface();
        auto access = surface.as<wgc_interop::IDirect3DDxgiInterfaceAccess>();
        CheckHr(access->GetInterface(IID_PPV_ARGS(texture_.ReleaseAndGetAddressOf())),
                "IDirect3DDxgiInterfaceAccess::GetInterface");
        texture_->GetDesc(&texture_desc_);
        return true;
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("IDirect3DSurface -> ID3D11Texture2D", error);
        return false;
    }
}

// ---------------------------------------------------------------------------
// WgcCapture
// ---------------------------------------------------------------------------
WgcCapture::~WgcCapture() { Stop(); }

bool WgcCapture::IsSupported() {
    try {
        return GraphicsCaptureSession::IsSupported();
    } catch (...) {
        return false;
    }
}

bool WgcCapture::InitializeApartment() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        return true;
    } catch (const winrt::hresult_error& error) {
        // RPC_E_CHANGED_MODE: the thread already has a (different) apartment;
        // C++/WinRT objects still work, so this is not a failure.
        if (error.code() == RPC_E_CHANGED_MODE) {
            return true;
        }
        Log(LogLevel::Error,
            "wp: winrt::init_apartment failed: " + HresultToString(error.code()));
        return false;
    }
}

void WgcCapture::Initialize(D3D11Context& context, HWND target_window,
                            const WgcOptions& options) {
    Stop();

    if (!context.initialized()) {
        throw HrError(E_INVALIDARG, "wp: WgcCapture needs an initialized D3D11Context");
    }
    if (!target_window) {
        throw HrError(E_INVALIDARG, "wp: WgcCapture needs a target HWND");
    }
    if (options.frame_pool_buffers < 2) {
        throw HrError(E_INVALIDARG, "wp: WGC frame pool needs at least 2 buffers");
    }
    ToDirectXPixelFormat(options.frame_format);  // validate early

    context_ = &context;
    target_ = target_window;
    options_ = options;
    item_closed_.store(false, std::memory_order_release);
    pending_resize_.store(false, std::memory_order_release);
    next_sequence_ = 0;
    deferred_.reserve(8);

    close_fence_ = context.CreateFence(0);

    try {
        TryCreateDeviceAndItem();
    } catch (...) {
        Stop();
        throw;
    }

    Log(LogLevel::Info, "wp: WGC capture initialized for HWND " +
                            std::to_string(reinterpret_cast<uintptr_t>(target_window)));
}

bool WgcCapture::TryCreateDeviceAndItem() {
    // IDXGIDevice -> WinRT IDirect3DDevice (required by WGC). No copy: WGC
    // samples the same D3D11 device the canvas uses.
    winrt::com_ptr<::IInspectable> graphics_device;
    CheckHr(::CreateDirect3D11DeviceFromDXGIDevice(context_->dxgi_device(),
                                                   graphics_device.put()),
            "CreateDirect3D11DeviceFromDXGIDevice");
    d3d_device_ = winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice{
        graphics_device.detach(), winrt::take_ownership_from_abi};

    item_ = CreateItemForWindow(target_);
    if (!item_) {
        throw HrError(E_FAIL, "wp: GraphicsCaptureItem creation returned null");
    }
    const SizeU item_size = ToSizeU(item_.Size());
    if (Empty(item_size)) {
        throw HrError(E_FAIL, "wp: capture item reports a zero size (minimized window?)");
    }
    pool_width_.store(item_size.width, std::memory_order_relaxed);
    pool_height_.store(item_size.height, std::memory_order_relaxed);
    content_width_.store(item_size.width, std::memory_order_relaxed);
    content_height_.store(item_size.height, std::memory_order_relaxed);
    return true;
}

void WgcCapture::SubscribeFrames() {
    frames_ = std::make_shared<Callbacks>();
    frames_->target = this;
    frame_arrived_token_ = frame_pool_.FrameArrived(
        [state = frames_](Direct3D11CaptureFramePool const&,
                          winrt::Windows::Foundation::IInspectable const&) noexcept {
            const std::lock_guard lock(state->mutex);
            if (state->target) state->target->OnFrameArrived();
        });
}

void WgcCapture::DetachFrames() noexcept {
    if (frames_) {
        const std::lock_guard lock(frames_->mutex);
        frames_->target = nullptr;
    }
    frames_.reset();
    try {
        if (frame_pool_ && frame_arrived_token_) frame_pool_.FrameArrived(frame_arrived_token_);
    } catch (...) {
    }
    frame_arrived_token_ = {};
}

void WgcCapture::Start() {
    if (running_) {
        return;
    }
    if (!context_ || !target_) {
        throw HrError(E_INVALIDARG, "wp: WgcCapture::Initialize must be called first");
    }
    if (!IsSupported()) {
        throw HrError(E_NOTIMPL, "wp: Windows.Graphics.Capture is not supported");
    }

    try {
        const SizeU pool_extent = pool_size();
        winrt::Windows::Graphics::SizeInt32 pool_size_winrt{
            static_cast<int32_t>(pool_extent.width), static_cast<int32_t>(pool_extent.height)};

        // CreateFreeThreaded: no DispatcherQueue / message pump dependency
        // 3 buffers = 1 in flight + 2 queued.
        frame_pool_ = Direct3D11CaptureFramePool::CreateFreeThreaded(
            d3d_device_, ToDirectXPixelFormat(options_.frame_format),
            options_.frame_pool_buffers, pool_size_winrt);
        if (!frame_pool_) {
            throw HrError(E_FAIL, "wp: CreateFreeThreaded returned a null frame pool");
        }

        session_ = frame_pool_.CreateCaptureSession(item_);
        if (!session_) {
            throw HrError(E_FAIL, "wp: CreateCaptureSession returned a null session");
        }
        ConfigureSession();

        // Subscribe before StartCapture so no early frame is missed.
        arrival_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
        SubscribeFrames();
        closed_ = std::make_shared<Callbacks>();
        closed_->target = this;
        item_closed_token_ = item_.Closed(
            [state = closed_](GraphicsCaptureItem const&,
                              winrt::Windows::Foundation::IInspectable const&) noexcept {
                const std::lock_guard lock(state->mutex);
                if (state->target) {
                    state->target->item_closed_.store(true, std::memory_order_release);
                    if (state->target->arrival_) ::SetEvent(state->target->arrival_);
                }
            });

        session_.StartCapture();
        running_ = true;
        Log(LogLevel::Info, "wp: WGC capture started (" + std::to_string(pool_extent.width) + "x" +
                                std::to_string(pool_extent.height) + ", " +
                                std::to_string(options_.frame_pool_buffers) + " pool buffers)");
    } catch (const winrt::hresult_error& error) {
        Stop();
        throw HrError(error.code(), "wp: WgcCapture::Start");
    } catch (...) {
        Stop();
        throw;
    }
}

void WgcCapture::Stop() noexcept {
    DetachFrames();
    if (closed_) {
        const std::lock_guard lock(closed_->mutex);
        closed_->target = nullptr;
    }
    closed_.reset();
    // Both sets of callbacks are quiesced before releasing the event.
    if (arrival_) ::CloseHandle(std::exchange(arrival_, nullptr));
    running_ = false;
    pending_resize_.store(false, std::memory_order_release);

    try {
        if (session_) {
            session_.Close();
        }
    } catch (...) {
    }
    session_ = nullptr;

    try {
        if (frame_pool_) {
            frame_pool_.Close();
        }
    } catch (...) {
    }
    frame_pool_ = nullptr;

    try {
        if (item_ && item_closed_token_) {
            item_.Closed(item_closed_token_);
        }
    } catch (...) {
    }
    item_closed_token_ = {};
    item_ = nullptr;
    d3d_device_ = nullptr;

    queue_.Clear();
    deferred_.clear();
    deferred_count_.store(0, std::memory_order_release);
    close_fence_.Reset();
    context_ = nullptr;
    target_ = nullptr;
}

void WgcCapture::ConfigureSession() {
    if (!session_) {
        return;
    }
    try {
        session_.IsCursorCaptureEnabled(options_.capture_cursor);
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("IsCursorCaptureEnabled", error);
    }
    try {
        // Border hiding needs capability approval for packaged apps; on
        // non-packaged Win32 this usually works, and failure is harmless
        session_.IsBorderRequired(options_.border_required);
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("IsBorderRequired", error);
    }
    if (options_.enforce_min_update_interval) {
        try {
            session_.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{
                std::chrono::milliseconds(options_.min_update_interval_ms)});
        } catch (const winrt::hresult_error& error) {
            // MinUpdateInterval is Windows 11 24H2+; older OS falls back to the
            // default interval.
            LogWinrtFailure("MinUpdateInterval", error);
        }
    }
}

void WgcCapture::SetMinUpdateInterval(uint32_t milliseconds) {
    options_.min_update_interval_ms = milliseconds;
    options_.enforce_min_update_interval = true;
    if (!session_) {
        return;
    }
    try {
        session_.MinUpdateInterval(
            winrt::Windows::Foundation::TimeSpan{std::chrono::milliseconds(milliseconds)});
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("MinUpdateInterval(update)", error);
    }
}

void WgcCapture::SetCursorCaptureEnabled(bool enabled) {
    options_.capture_cursor = enabled;
    if (!session_) {
        return;
    }
    try {
        session_.IsCursorCaptureEnabled(enabled);
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("IsCursorCaptureEnabled(update)", error);
    }
}

void WgcCapture::SetBorderRequired(bool required) {
    options_.border_required = required;
    if (!session_) {
        return;
    }
    try {
        session_.IsBorderRequired(required);
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("IsBorderRequired(update)", error);
    }
}

// ---------------------------------------------------------------------------
// Producer: FrameArrived (WGC thread)
// ---------------------------------------------------------------------------
void WgcCapture::OnFrameArrived() noexcept {
    try {
        WgcFrame frame;
        auto capture_frame = frame_pool_.TryGetNextFrame();
        if (!capture_frame) {
            return;
        }

        frame.frame_ = capture_frame;
        frame.received_100ns_ = QpcNow100ns();
        frame.content_size_ = ToSizeU(capture_frame.ContentSize());
        frame.surface_size_ = pool_size();
        frame.system_relative_time_100ns_ =
            capture_frame.SystemRelativeTime().count();
        frame.sequence_ = ++next_sequence_;

        const bool content_larger =
            frame.content_size_.width > frame.surface_size_.width ||
            frame.content_size_.height > frame.surface_size_.height;
        if (content_larger) {
            pending_resize_.store(true, std::memory_order_release);
        }

        // Drop-oldest happens inside the bounded SPSC queue; the dropped frame's
        // destructor closes it on this thread (GPU never saw it, so it is safe).
        queue_.Push(std::move(frame));
        if (arrival_) ::SetEvent(arrival_);
    } catch (...) {
        // Never let an exception cross the WinRT event boundary.
        callback_errors_.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------
// Consumer: compose thread
// ---------------------------------------------------------------------------
void WgcCapture::Maintain() {
    if (!running_) {
        return;
    }
    ProcessDeferredCloses();

    if (item_closed_.load(std::memory_order_acquire)) {
        return;
    }

    // Detect window/item size changes. Size changes are rare (VDD resolution is
    // fixed during capture), so a full quiesce+recreate is the simplest correct
    // policy and costs at most one frame gap.
    try {
        const SizeU item_size = ToSizeU(item_.Size());
        if (!Empty(item_size) && item_size != pool_size()) {
            pending_resize_.store(true, std::memory_order_release);
        }
    } catch (...) {
    }

    if (!pending_resize_.load(std::memory_order_acquire)) {
        return;
    }
    // Only rebuild when no frame is queued or waiting on the GPU: WGC frame
    // pool recreation invalidates the old pool's frames.
    if (queue_.Pending() != 0 || deferred_count_.load(std::memory_order_acquire) != 0) {
        return;
    }

    SizeU new_size;
    try {
        new_size = ToSizeU(item_.Size());
    } catch (...) {
        pending_resize_.store(false, std::memory_order_release);
        return;
    }
    if (Empty(new_size)) {
        return;  // minimized; retry once the window is visible again
    }
    pending_resize_.store(false, std::memory_order_release);
    RecreatePoolForSize(new_size);
}

void WgcCapture::RecreatePoolForSize(SizeU size) {
    if (!frame_pool_ || !d3d_device_ || !item_) {
        return;
    }
    DetachFrames();
    try {
        if (session_) {
            session_.Close();
            session_ = nullptr;
        }
        queue_.Clear();
        winrt::Windows::Graphics::SizeInt32 winrt_size{static_cast<int32_t>(size.width),
                                                       static_cast<int32_t>(size.height)};
        frame_pool_.Recreate(d3d_device_, ToDirectXPixelFormat(options_.frame_format),
                             options_.frame_pool_buffers, winrt_size);
        pool_width_.store(size.width, std::memory_order_relaxed);
        pool_height_.store(size.height, std::memory_order_relaxed);
        session_ = frame_pool_.CreateCaptureSession(item_);
        if (session_) {
            ConfigureSession();
            SubscribeFrames();
            session_.StartCapture();
        }
        recreate_count_.fetch_add(1, std::memory_order_relaxed);
        Log(LogLevel::Info, "wp: WGC frame pool recreated (" + std::to_string(size.width) + "x" +
                                std::to_string(size.height) + ")");
    } catch (const winrt::hresult_error& error) {
        LogWinrtFailure("frame pool recreate", error);
        pending_resize_.store(true, std::memory_order_release);
    }
}

bool WgcCapture::TryPopLatest(WgcFrame& out) {
    if (!queue_.Pop(out)) {
        return false;
    }
    content_width_.store(out.content_size().width, std::memory_order_relaxed);
    content_height_.store(out.content_size().height, std::memory_order_relaxed);
    return true;
}

void WgcCapture::DeferClose(WgcFrame&& frame, uint64_t fence_value) {
    deferred_.push_back(DeferredClose{std::move(frame), fence_value});
    deferred_count_.fetch_add(1, std::memory_order_release);
}

void WgcCapture::ProcessDeferredCloses() {
    if (!close_fence_) {
        return;
    }
    // Fence values were signaled in submission (monotonic) order, so a front
    // scan is enough and stops at the first incomplete frame.
    size_t complete = 0;
    while (complete < deferred_.size() &&
           D3D11Context::IsFenceComplete(close_fence_.Get(), deferred_[complete].fence_value)) {
        deferred_[complete].frame.Close();
        ++complete;
    }
    if (complete == 0) {
        return;
    }
    deferred_.erase(deferred_.begin(), deferred_.begin() + static_cast<ptrdiff_t>(complete));
    deferred_count_.fetch_sub(complete, std::memory_order_release);
    deferred_closed_.fetch_add(complete, std::memory_order_relaxed);
}

ID3D11ShaderResourceView* WgcCapture::GetOrCreateFrameSrv(WgcFrame& frame) {
    if (!context_) {
        throw HrError(E_FAIL, "wp: GetOrCreateFrameSrv before Initialize");
    }
    if (!frame.texture() && !frame.ResolveTexture()) {
        throw HrError(E_FAIL, "wp: could not access the WGC frame texture");
    }
    ID3D11Texture2D* texture = frame.texture();
    if (!texture) {
        throw HrError(E_FAIL, "wp: WGC frame has no texture");
    }

    if (!frame.view_) {
        frame.view_ = context_->CreateShaderResourceView(texture, frame.texture_desc().Format);
    }
    return frame.view_.Get();
}

// ---------------------------------------------------------------------------
// Info
// ---------------------------------------------------------------------------
SizeU WgcCapture::pool_size() const noexcept {
    SizeU size;
    size.width = pool_width_.load(std::memory_order_relaxed);
    size.height = pool_height_.load(std::memory_order_relaxed);
    return size;
}

SizeU WgcCapture::content_size() const noexcept {
    SizeU size;
    size.width = content_width_.load(std::memory_order_relaxed);
    size.height = content_height_.load(std::memory_order_relaxed);
    return size;
}

bool WgcCapture::minimized() const noexcept {
    return target_ != nullptr && IsIconic(target_) != FALSE;
}

WgcCapture::Stats WgcCapture::stats() const {
    Stats result;
    result.delivered = queue_.popped();
    result.dropped = queue_.dropped();
    result.deferred = deferred_count_.load(std::memory_order_acquire);
    result.deferred_closed = deferred_closed_.load(std::memory_order_relaxed);
    result.callback_errors = callback_errors_.load(std::memory_order_relaxed);
    result.recreates = recreate_count_.load(std::memory_order_relaxed);
    result.queue_depth = queue_.Pending();
    return result;
}

}  // namespace wp
