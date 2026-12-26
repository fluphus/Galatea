// Windows.Graphics.Capture (WGC) window-capture wrapper for the wallpaper
// pipeline.
//
// Design:
//   * per-window capture via IGraphicsCaptureItemInterop::CreateForWindow
//   * Direct3D11CaptureFramePool::CreateFreeThreaded (no DispatcherQueue, no
//     message pump on the capture side)
//   * frame pool buffers = 3 (1 in flight + 2 queued)
//   * MinUpdateInterval(1ms) on 24H2+ (attempted, ignored when unsupported)
//   * IsBorderRequired(false), cursor capture disabled (attempted, ignored)
//   * FrameArrived callback does only TryGetNextFrame + bounded SPSC push;
//     it never touches D3D and never blocks (bounded SPSC enqueue).
//   * the host copies into an owned texture. Direct texture sampling in the
//     standalone renderer uses DeferClose() through a D3D11 fence.
//   * when the compose thread falls behind, the oldest queued frame is dropped
//     (drop-oldest back pressure) so latency never accumulates.
//
// THREADING CONTRACT
//   Initialize()/Start()/Stop()   - host lifecycle thread (never concurrent
//                                   with the calls below).
//   FrameArrived                  - WGC thread-pool thread (callback).
//   Maintain()/TryPopLatest()/
//   DeferClose()/GetOrCreateFrameSrv() - the single compose (GPU) thread, and
//                                   only after Start().
//
// All C++/WinRT projections are confined to this module's .cpp; the public
// types keep the WinRT frame opaque so the rest of the pipeline stays classic
// COM/D3D11.
#pragma once

#include "pipeline/common.h"
#include "pipeline/d3d11_context.h"
#include "pipeline/detail/latest_queue.h"

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace wp {

struct WgcOptions {
    // WGC frame surface format. B8G8R8A8_UNORM is the only real choice for SDR
    // desktop content; FP16 is accepted by WGC but not used
    // by the pipeline.
    DXGI_FORMAT frame_format = DXGI_FORMAT_B8G8R8A8_UNORM;

    // Frame pool buffers. 3 = 1 in flight + 2 queued.
    int frame_pool_buffers = 3;

    bool capture_cursor = false;   // we draw our own software cursor
    bool border_required = false;  // hide the yellow capture border when allowed

    // 24H2+ needs MinUpdateInterval(1ms) to exceed the 60fps cap. Setting is
    // capability-probed and silently skipped where unsupported.
    bool enforce_min_update_interval = true;
    uint32_t min_update_interval_ms = 1;
};

// A captured frame handed to the compose thread. Move-only: the underlying
// Direct3D11CaptureFrame (and therefore the GPU texture) stays alive until the
// frame is closed. Texture views stay local to the lifetime of this checkout.
class WgcFrame {
public:
    WgcFrame() = default;
    WgcFrame(WgcFrame&&) noexcept = default;
    WgcFrame& operator=(WgcFrame&&) noexcept = default;
    WgcFrame(const WgcFrame&) = delete;
    WgcFrame& operator=(const WgcFrame&) = delete;
    ~WgcFrame() { Close(); }

    explicit operator bool() const noexcept { return static_cast<bool>(frame_); }

    // Closes the WGC frame (IClosable::Close) and drops the cached texture ref.
    // Safe to call multiple times.
    void Close() noexcept;

    // Metadata captured at FrameArrived time (valid after Close too).
    uint64_t sequence() const noexcept { return sequence_; }
    int64_t system_relative_time_100ns() const noexcept { return system_relative_time_100ns_; }
    int64_t received_100ns() const noexcept { return received_100ns_; }
    SizeU surface_size() const noexcept { return surface_size_; }
    SizeU content_size() const noexcept { return content_size_; }

    // Resolve lazily on the compose thread (no copy, no shader view needed).
    bool ResolveTexture();
    ID3D11Texture2D* texture() const noexcept { return texture_.Get(); }
    const D3D11_TEXTURE2D_DESC& texture_desc() const noexcept { return texture_desc_; }

private:
    friend class WgcCapture;
    // Declaration order matters: texture_ is released before frame_.
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame frame_{nullptr};
    ComPtr<ID3D11Texture2D> texture_;
    ComPtr<ID3D11ShaderResourceView> view_;
    D3D11_TEXTURE2D_DESC texture_desc_{};
    uint64_t sequence_ = 0;
    int64_t system_relative_time_100ns_ = 0;
    int64_t received_100ns_ = 0;
    SizeU surface_size_{};
    SizeU content_size_{};
};

class WgcCapture {
public:
    struct Stats {
        uint64_t delivered = 0;         // frames popped by the compose thread
        uint64_t dropped = 0;           // frames dropped by back pressure
        uint64_t deferred = 0;          // frames waiting for the GPU fence
        uint64_t deferred_closed = 0;   // frames closed after the fence completed
        uint64_t callback_errors = 0;   // exceptions swallowed in FrameArrived
        uint64_t recreates = 0;         // frame-pool recreates on size change
        uint64_t queue_depth = 0;       // ready frames in the SPSC queue
    };

    WgcCapture() = default;
    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;
    ~WgcCapture();

    // Creates the WGC item/frame pool/session but does not start delivering
    // frames yet. Throws wp::HrError on failure.
    void Initialize(D3D11Context& context, HWND target_window, const WgcOptions& options = {});

    // StartCapture(). Must be called with the WinRT apartment the caller wants
    // (free-threaded pools deliver on the thread pool either way).
    void Start();

    // Closes the session, the frame pool, all queued/deferred frames and the
    // SRV cache. Idempotent and noexcept (safe from teardown paths).
    void Stop() noexcept;

    bool running() const noexcept { return running_; }

    // --- Compose-thread API ---------------------------------------------
    // Called once per compose tick, before TryPopLatest():
    //   * closes frames whose fence completed
    //   * if the capture item changed size and no frame is in flight, recreates
    //     the frame pool at the new size and restarts the session
    void Maintain();

    // Moves the oldest queued frame into `out`. Returns false when no new frame
    // arrived. Never blocks.
    bool TryPopLatest(WgcFrame& out);

    // Optional auto-reset wakeup for the single consumer. The borrowed
    // handle is valid only between Start and Stop. Frame delivery can
    // coalesce; the queue, never the event, determines the available data.
    HANDLE arrival_event() const noexcept { return arrival_; }

    // Registers a frame for deferred Close once `fence_value` (previously
    // signaled on the same fence) completes. Takes ownership of the frame.
    void DeferClose(WgcFrame&& frame, uint64_t fence_value);

    // The fence whose completed value gates DeferClose(). The compose thread
    // must signal this exact fence (ID3D11DeviceContext4::Signal) after it has
    // submitted the GPU work that sampled the frame. Null before Initialize().
    ID3D11Fence* frame_close_fence() const noexcept { return close_fence_.Get(); }

    // A borrowed view for direct rendering, valid only for this checkout.
    // A copy-only consumer can use ResolveTexture() to skip view creation.
    // Must be called before DeferClose()/Close() (needs the frame alive).
    ID3D11ShaderResourceView* GetOrCreateFrameSrv(WgcFrame& frame);

    // --- Info ------------------------------------------------------------
    HWND target_window() const noexcept { return target_; }
    SizeU pool_size() const noexcept;
    SizeU content_size() const noexcept;
    bool item_closed() const noexcept { return item_closed_.load(std::memory_order_acquire); }
    bool minimized() const noexcept;
    Stats stats() const;

    // Dynamic session properties (best effort; failures are logged once).
    void SetMinUpdateInterval(uint32_t milliseconds);
    void SetCursorCaptureEnabled(bool enabled);
    void SetBorderRequired(bool required);

    // True when Windows.Graphics.Capture is supported on this OS/session.
    static bool IsSupported();

    // Ensures a multi-threaded WinRT apartment on the calling thread. Returns
    // true when the apartment is usable (also when another apartment mode is
    // already active). Call once from the host's startup path and from any
    // thread that will create/control the capture session.
    static bool InitializeApartment();

private:
    void OnFrameArrived() noexcept;
    void SubscribeFrames();
    void DetachFrames() noexcept;
    void ConfigureSession();
    bool TryCreateDeviceAndItem();
    void RecreatePoolForSize(SizeU size);
    void ProcessDeferredCloses();

    struct DeferredClose {
        WgcFrame frame;
        uint64_t fence_value = 0;
    };

    D3D11Context* context_ = nullptr;
    HWND target_ = nullptr;
    WgcOptions options_{};

    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice d3d_device_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item_{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool_{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession session_{nullptr};
    winrt::event_token frame_arrived_token_{};
    winrt::event_token item_closed_token_{};

    // Event removal cannot revoke a WinRT callback already dispatched. A
    // distinct lifetime per pool prevents a late frame (or a late Closed)
    // from writing into the next popup that reuses this capture object.
    struct Callbacks {
        std::mutex mutex;
        WgcCapture* target = nullptr;
    };
    std::shared_ptr<Callbacks> frames_;
    std::shared_ptr<Callbacks> closed_;

    ComPtr<ID3D11Fence> close_fence_;
    HANDLE arrival_ = nullptr;

    LatestQueue<WgcFrame, 3> queue_;
    std::vector<DeferredClose> deferred_;

    bool running_ = false;
    uint64_t next_sequence_ = 0;
    std::atomic<bool> item_closed_{false};
    std::atomic<bool> pending_resize_{false};
    std::atomic<uint32_t> pool_width_{0};
    std::atomic<uint32_t> pool_height_{0};
    std::atomic<uint32_t> content_width_{0};
    std::atomic<uint32_t> content_height_{0};
    std::atomic<uint64_t> deferred_count_{0};
    std::atomic<uint64_t> deferred_closed_{0};
    std::atomic<uint64_t> callback_errors_{0};
    std::atomic<uint64_t> recreate_count_{0};
};

}  // namespace wp
