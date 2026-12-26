#include "desktop/desktop_host.h"

#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "common/format.h"
#include "common/log.h"
#include "common/win32_util.h"
#include "desktop/compose_target.h"
#include "desktop/host_window.h"

namespace wlp::desktop {

namespace {

constexpr wchar_t kEventSinkClassName[] = L"WlpShellEventSink";

bool SameTiles(const std::vector<RECT>& lhs, const std::vector<RECT>& rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t i = 0; i < lhs.size(); ++i) {
    if (lhs[i].left != rhs[i].left || lhs[i].top != rhs[i].top ||
        lhs[i].right != rhs[i].right || lhs[i].bottom != rhs[i].bottom) {
      return false;
    }
  }
  return true;
}

bool IsEmptyRect(const RECT& rect) {
  return rect.right <= rect.left || rect.bottom <= rect.top;
}

}  // namespace

const wchar_t* ToString(DesktopHostState state) noexcept {
  switch (state) {
    case DesktopHostState::Idle:
      return L"idle";
    case DesktopHostState::Probed:
      return L"probed";
    case DesktopHostState::Attached:
      return L"attached";
    case DesktopHostState::Composing:
      return L"composing";
    case DesktopHostState::Broken:
      return L"broken";
    case DesktopHostState::Stopped:
      return L"stopped";
    default:
      return L"unknown";
  }
}

struct DesktopHost::Impl {
  DesktopHostConfig config{};
  DesktopHostState state = DesktopHostState::Idle;
  bool attached_confirmed = false;

  DesktopObservation observation{};
  bool observation_valid = false;
  HostPlan last_plan{};
  bool plan_valid = false;

  std::unique_ptr<HostWindow> window;
  std::unique_ptr<ComposeTarget> compose;
  RECT bounds_screen_px{};

  std::vector<RECT> tiles;
  bool tiles_region_applied = false;

  std::deque<ULONGLONG> correction_ticks;
  ULONGLONG next_zorder_correction_tick = 0;
  uint32_t zorder_backoff_ms = 1000;

  std::atomic<uint32_t> pending_events{0};
  WallpaperRefresh wallpaper_refresh;
  HWINEVENTHOOK winevent_hook = nullptr;
  HWND event_sink = nullptr;
  DWORD taskbar_created_message = 0;
  bool wts_registered = false;

  // Session/display power state (see SessionPowerState in the header). These
  // are updated from the event sink window procedure, which runs on the same
  // thread as PollShellEvents().
  bool session_locked = false;
  bool display_off = false;
  bool system_suspended = false;
  HPOWERNOTIFY display_notify = nullptr;

  DWORD owner_thread_id = 0;
  bool takeover_wallpaper_active = false;
  DesktopHostStats stats{};

  uint32_t recent_rebind_failures = 0;
  ULONGLONG last_rebind_failure_tick = 0;

  static inline std::atomic<Impl*> s_active_instance{nullptr};

  // ---- helpers ------------------------------------------------------------
  [[nodiscard]] bool owner_thread() const noexcept {
    return owner_thread_id == 0 || ::GetCurrentThreadId() == owner_thread_id;
  }

  void MarkEvent(ShellEventFlags flag) noexcept {
    pending_events.fetch_or(static_cast<uint32_t>(flag), std::memory_order_relaxed);
  }

  void SetError(const Error& error) { stats.last_error = error.ToString(); }

  // ---- shell event sink ---------------------------------------------------
  [[nodiscard]] static Status EnsureEventSinkClass() {
    static std::once_flag once;
    static Status status = Status::Ok();
    std::call_once(once, []() {
      WNDCLASSEXW window_class{};
      window_class.cbSize = sizeof(window_class);
      window_class.style = 0;
      window_class.lpfnWndProc = &Impl::EventSinkProc;
      window_class.hInstance = ::GetModuleHandleW(nullptr);
      window_class.lpszClassName = kEventSinkClassName;
      const ATOM atom = ::RegisterClassExW(&window_class);
      if (atom == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        status = Status(Error::FromLastError(L"RegisterClassExW(WlpShellEventSink)"));
      }
    });
    return status;
  }

  [[nodiscard]] Status CreateEventSink() {
    if (event_sink != nullptr && ::IsWindow(event_sink) != FALSE) {
      return Status::Ok();
    }
    const Status class_status = EnsureEventSinkClass();
    if (!class_status.ok()) {
      return class_status;
    }
    taskbar_created_message = ::RegisterWindowMessageW(L"TaskbarCreated");
    // Hidden top-level window: message-only windows do not receive broadcasts
    // such as TaskbarCreated, so a real (but invisible) popup is required.
    event_sink = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kEventSinkClassName,
                                   L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                   ::GetModuleHandleW(nullptr), this);
    if (event_sink == nullptr) {
      return Status(Error::FromLastError(L"CreateWindowExW(WlpShellEventSink)"));
    }
    wts_registered =
        ::WTSRegisterSessionNotification(event_sink, NOTIFY_FOR_THIS_SESSION) != FALSE;
    if (!wts_registered) {
      LogWarn(L"WTSRegisterSessionNotification failed (0x{:08X}); locked/unlock events unavailable",
              ::GetLastError());
    }
    // Console display power state: wallpaper rendering must stop when the
    // display turns off (Wallpaper Engine playbacksleep semantics).
    display_notify = ::RegisterPowerSettingNotification(
        event_sink, &GUID_CONSOLE_DISPLAY_STATE, DEVICE_NOTIFY_WINDOW_HANDLE);
    if (display_notify == nullptr) {
      LogWarn(L"RegisterPowerSettingNotification(GUID_CONSOLE_DISPLAY_STATE) failed (0x{:08X}); "
              L"display-off pause unavailable",
              ::GetLastError());
    }
    winevent_hook = ::SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, nullptr,
                                      &Impl::WinEventProc, 0, 0, WINEVENT_OUTOFCONTEXT);
    if (winevent_hook == nullptr) {
      LogWarn(L"SetWinEventHook(EVENT_OBJECT_DESTROY) failed (0x{:08X})", ::GetLastError());
    }
    s_active_instance.store(this, std::memory_order_release);
    LogDebug(L"shell event sink created: hwnd=0x{:X} taskbar_msg=0x{:04X}",
             reinterpret_cast<uintptr_t>(event_sink), taskbar_created_message);
    return Status::Ok();
  }

  void DestroyEventSink() noexcept {
    if (s_active_instance.load(std::memory_order_acquire) == this) {
      s_active_instance.store(nullptr, std::memory_order_release);
    }
    if (winevent_hook != nullptr) {
      ::UnhookWinEvent(winevent_hook);
      winevent_hook = nullptr;
    }
    if (event_sink != nullptr) {
      if (display_notify != nullptr) {
        ::UnregisterPowerSettingNotification(display_notify);
        display_notify = nullptr;
      }
      if (wts_registered) {
        ::WTSUnRegisterSessionNotification(event_sink);
        wts_registered = false;
      }
      if (::IsWindow(event_sink) != FALSE) {
        ::DestroyWindow(event_sink);
      }
      event_sink = nullptr;
    }
  }

  static LRESULT CALLBACK EventSinkProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    Impl* self = nullptr;
    if (message == WM_NCCREATE) {
      auto* create_struct = reinterpret_cast<CREATESTRUCTW*>(lparam);
      self = static_cast<Impl*>(create_struct->lpCreateParams);
      if (self != nullptr) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
      }
    } else {
      self = reinterpret_cast<Impl*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self == nullptr) {
      return ::DefWindowProcW(hwnd, message, wparam, lparam);
    }
    switch (message) {
      case WM_WTSSESSION_CHANGE:
        if (wparam == WTS_SESSION_UNLOCK) {
          self->session_locked = false;
          self->MarkEvent(ShellEventFlags::SessionUnlocked);
          LogInfo(L"session unlocked; will validate desktop layer handles");
        } else if (wparam == WTS_SESSION_LOCK) {
          self->session_locked = true;
          self->MarkEvent(ShellEventFlags::SessionLocked);
          LogInfo(L"session locked; wallpaper rendering should pause");
        }
        return 0;
      case WM_POWERBROADCAST:
        if (wparam == PBT_APMSUSPEND) {
          self->system_suspended = true;
          self->MarkEvent(ShellEventFlags::SystemSuspended);
          LogInfo(L"system suspending; wallpaper rendering should pause");
        } else if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND) {
          self->system_suspended = false;
          self->MarkEvent(ShellEventFlags::SystemResumed);
          LogInfo(L"system resumed; wallpaper rendering may resume");
        } else if (wparam == PBT_POWERSETTINGCHANGE && lparam != 0) {
          const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
          if (IsEqualGUID(setting->PowerSetting, GUID_CONSOLE_DISPLAY_STATE)) {
            DWORD display_state = 0;
            std::memcpy(&display_state, setting->Data, sizeof(display_state));
            const bool off = display_state == 0;
            if (off != self->display_off) {
              self->display_off = off;
              self->MarkEvent(off ? ShellEventFlags::DisplayOff : ShellEventFlags::DisplayOn);
              LogInfo(L"console display {} (state={}); wallpaper rendering {}",
                      off ? L"off" : L"on", display_state,
                      off ? L"should pause" : L"may resume");
            }
          }
        }
        return TRUE;
      case WM_DISPLAYCHANGE:
        self->MarkEvent(ShellEventFlags::DisplayChanged);
        LogInfo(L"WM_DISPLAYCHANGE received");
        return 0;
      case WM_DPICHANGED:
        self->MarkEvent(ShellEventFlags::DisplayChanged);
        LogInfo(L"WM_DPICHANGED received (dpi={})", static_cast<uint32_t>(LOWORD(wparam)));
        return 0;
      case WM_SETTINGCHANGE:
        if (wparam == SPI_SETDESKWALLPAPER) {
          // Raised topology: SPI_SETDESKWALLPAPER can rebuild the shell WorkerW.
          self->MarkEvent(ShellEventFlags::ThemeOrWallpaperChanged);
          self->wallpaper_refresh.Notify(::GetTickCount64());
        } else if (wparam == SPI_SETDESKPATTERN) {
          self->MarkEvent(ShellEventFlags::ThemeOrWallpaperChanged);
        }
        return 0;
      case WM_DWMCOLORIZATIONCOLORCHANGED:
      case WM_THEMECHANGED:
        self->MarkEvent(ShellEventFlags::ThemeOrWallpaperChanged);
        return 0;
      case WM_NCDESTROY:
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        return ::DefWindowProcW(hwnd, message, wparam, lparam);
      default:
        if (message == self->taskbar_created_message && message != 0) {
          self->MarkEvent(ShellEventFlags::ExplorerRestarted);
          self->MarkEvent(ShellEventFlags::TopologyChanged);
          LogWarn(L"TaskbarCreated received: explorer restarted (or DPI change); rebind needed");
          return 0;
        }
        return ::DefWindowProcW(hwnd, message, wparam, lparam);
    }
  }

  static void CALLBACK WinEventProc(HWINEVENTHOOK /*hook*/, DWORD event, HWND hwnd,
                                    LONG id_object, LONG id_child, DWORD /*thread*/,
                                    DWORD /*time*/) {
    if (event != EVENT_OBJECT_DESTROY || hwnd == nullptr ||
        id_object != OBJID_WINDOW || id_child != CHILDID_SELF) {
      return;
    }
    Impl* self = s_active_instance.load(std::memory_order_acquire);
    if (self == nullptr || !self->observation_valid) {
      return;
    }
    if (hwnd == self->observation.workerw) {
      self->wallpaper_refresh.Notify(::GetTickCount64());
    } else if (hwnd == self->observation.progman || hwnd == self->observation.defview) {
      self->MarkEvent(ShellEventFlags::TopologyChanged);
      LogWarn(L"WinEvent: shell desktop window 0x{:X} destroyed; topology change flagged",
              reinterpret_cast<uintptr_t>(hwnd));
    }
  }

  // ---- layer construction -------------------------------------------------
  void TeardownLayer() noexcept {
    if (compose != nullptr) {
      compose->Shutdown();
      compose.reset();
    }
    if (window != nullptr) {
      window->Destroy();
      window.reset();
    }
    DestroyEventSink();
    tiles.clear();
    tiles_region_applied = false;
    wallpaper_refresh = {};
    correction_ticks.clear();
    next_zorder_correction_tick = 0;
    zorder_backoff_ms = 1000;
    if (state == DesktopHostState::Composing || state == DesktopHostState::Attached) {
      ++stats.detach_count;
    }
    state = DesktopHostState::Idle;
  }

  [[nodiscard]] Status AttachInternal() {
    TeardownLayer();
    observation_valid = false;
    plan_valid = false;

    Result<DesktopObservation> probe_result = ProbeDesktopObservation();
    if (!probe_result.ok()) {
      state = DesktopHostState::Broken;
      SetError(probe_result.error());
      return Status(probe_result.error());
    }
    observation = std::move(probe_result).value();
    observation_valid = true;

    last_plan = MakeHostPlan(observation, config.host.force_transparent, config.host.use_dcomp,
                             config.host.swapchain_buffer_count);
    plan_valid = true;
    LogInfo(L"host plan: status={} mode={} {}", ToString(last_plan.status),
            ToString(last_plan.mode), last_plan.summary);
    for (const std::wstring& warning : last_plan.warnings) {
      LogWarn(L"host plan warning: {}", warning);
    }
    if (last_plan.status != PlanStatus::Ready) {
      state = DesktopHostState::Broken;
      const Status status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED)),
                                L"DesktopHost::Attach", last_plan.summary));
      SetError(status.error());
      return status;
    }

    auto fail = [this](const Status& status) -> Status {
      LogError(status.error());
      SetError(status.error());
      TeardownLayer();
      state = DesktopHostState::Broken;
      return status;
    };

    if (last_plan.force_transparent == ForceTransparentAction::SendMessage052C) {
      DWORD_PTR message_result = 0;
      const Status send_status = SendForceRaisedDesktopMessage(
          observation.progman, config.host.send_052c_timeout_ms, &message_result);
      ++stats.force_transparent_sends;
      if (!send_status.ok()) {
        LogWarn(L"0x052C send failed: {}", send_status.error().ToString());
      } else {
        LogInfo(L"0x052C sent to Progman (wParam=0xD lParam=0x1 timeout={}ms result={}); "
                L"existing WorkerW={}",
                config.host.send_052c_timeout_ms, message_result,
                observation.workerw_present ? L"yes" : L"no");
      }
      if (config.host.verify_workerw_after_052c) {
        Result<HWND> worker =
            WaitForVisibleWorkerW(observation.progman, config.host.send_052c_timeout_ms);
        if (worker.ok()) {
          LogInfo(L"0x052C verified: visible WorkerW 0x{:X} appeared",
                  reinterpret_cast<uintptr_t>(worker.value()));
        } else {
          LogWarn(L"0x052C verification failed: {}", worker.error().ToString());
        }
        // Handles may have been recreated by the shell; refresh the observation.
        Result<DesktopObservation> refreshed = ProbeDesktopObservation();
        if (refreshed.ok()) {
          observation = std::move(refreshed).value();
          observation_valid = true;
        } else {
          LogWarn(L"re-probe after 0x052C failed: {}", refreshed.error().ToString());
        }
      }
    }

    bounds_screen_px = config.bounds_screen_px;
    if (IsEmptyRect(bounds_screen_px)) {
      Result<win32::MonitorInfo> monitor = win32::PickMonitor(
          config.host.monitor_index, config.host.monitor_id, /*fallback_to_primary=*/true);
      if (!monitor.ok()) {
        return fail(Status(monitor.error()));
      }
      bounds_screen_px = monitor.value().rect;
      LogInfo(L"canvas monitor: {} device='{}' id='{}' primary={}",
              win32::RectToString(bounds_screen_px), monitor.value().device_name,
              monitor.value().stable_id, monitor.value().primary ? L"yes" : L"no");
    }
    const uint32_t canvas_width =
        static_cast<uint32_t>(bounds_screen_px.right - bounds_screen_px.left);
    const uint32_t canvas_height =
        static_cast<uint32_t>(bounds_screen_px.bottom - bounds_screen_px.top);
    if (canvas_width == 0 || canvas_height == 0) {
      return fail(Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                               L"DesktopHost::Attach", L"empty canvas bounds")));
    }

    {
      const Status sink_status = CreateEventSink();
      if (!sink_status.ok()) {
        return fail(sink_status);
      }
    }

    window = std::make_unique<HostWindow>();
    HostWindowDesc window_desc;
    window_desc.bounds_screen_px = bounds_screen_px;
    window_desc.title = L"Galatea desktop host";
    {
      const Status create_status = window->Create(window_desc);
      if (!create_status.ok()) {
        return fail(create_status);
      }
    }
    window->SetSizeCallback([this](uint32_t width, uint32_t height) {
      LogDebug(L"host window WM_SIZE {}x{}", width, height);
      MarkEvent(ShellEventFlags::DisplayChanged);
    });
    window->SetDpiCallback([this](uint32_t dpi) {
      LogInfo(L"host window WM_DPICHANGED dpi={}", dpi);
      MarkEvent(ShellEventFlags::DisplayChanged);
    });
    {
      const Status attach_status =
          window->AttachToDesktop(observation.progman, observation.defview);
      if (!attach_status.ok()) {
        return fail(attach_status);
      }
    }
    {
      const Status bounds_status = window->SetBoundsScreenPx(bounds_screen_px);
      if (!bounds_status.ok()) {
        return fail(bounds_status);
      }
    }

    compose = std::make_unique<ComposeTarget>();
    ComposeTargetDesc compose_desc;
    compose_desc.hwnd = window->hwnd();
    compose_desc.width_px = canvas_width;
    compose_desc.height_px = canvas_height;
    compose_desc.buffer_count = config.host.swapchain_buffer_count;
    compose_desc.try_frame_latency_waitable = config.host.try_frame_latency_waitable;
    compose_desc.allow_flip_sequential_fallback = config.host.allow_flip_sequential_fallback;
    {
      const Status compose_status = compose->Initialize(compose_desc);
      if (!compose_status.ok()) {
        return fail(compose_status);
      }
    }
    stats.frame_latency_waitable_supported = compose->frame_latency_waitable_supported();

    // The newly created window starts without a region.
    tiles_region_applied = tiles.empty();
    if (config.use_window_region && !tiles.empty()) {
      const Status region_status = window->SetTileRegionPx(tiles);
      if (!region_status.ok()) {
        LogWarn(L"initial SetWindowRgn failed: {}", region_status.error().ToString());
      } else {
        tiles_region_applied = true;
      }
    }

    {
      const Status show_status = window->ShowNoActivate();
      if (!show_status.ok()) {
        return fail(show_status);
      }
    }

    state = DesktopHostState::Composing;
    ++stats.attach_count;
    LogInfo(L"DesktopHost attached: hwnd=0x{:X} canvas={}x{} present_mode={} buffers={} "
            L"waitable={} region={}",
            reinterpret_cast<uintptr_t>(window->hwnd()), canvas_width, canvas_height,
            ToString(compose->present_mode()), compose->actual_buffer_count(),
            compose->frame_latency_waitable_supported() ? L"yes" : L"no",
            config.use_window_region ? L"on" : L"off");
    return Status::Ok();
  }

  void RecordZOrderCorrection(ULONGLONG now) {
    correction_ticks.push_back(now);
    ++stats.zorder_corrections;
    while (!correction_ticks.empty() && now - correction_ticks.front() > 60'000) {
      correction_ticks.pop_front();
    }
    stats.zorder_corrections_last_minute = static_cast<uint32_t>(correction_ticks.size());
    if (correction_ticks.size() > 5) {
      const uint32_t cap_ms =
          std::max<uint32_t>(config.host.zorder_correction_backoff_max_ms, 1000);
      zorder_backoff_ms = std::min(std::max<uint32_t>(zorder_backoff_ms * 2, 2000), cap_ms);
      next_zorder_correction_tick = now + zorder_backoff_ms;
      LogWarn(L"z-order corrections exceeded 5/min ({}); backing off {} ms "
              L"(third-party wallpaper engine conflict?)",
              correction_ticks.size(), zorder_backoff_ms);
    } else {
      zorder_backoff_ms = 1000;
      next_zorder_correction_tick = 0;
    }
  }
};

DesktopHost::DesktopHost() : impl_(std::make_unique<Impl>()) {}

DesktopHost::~DesktopHost() { Shutdown(); }

Result<DesktopObservation> DesktopHost::Probe() {
  Result<DesktopObservation> result = ProbeDesktopObservation();
  if (!result.ok()) {
    impl_->SetError(result.error());
    return result.error();
  }
  impl_->observation = std::move(result).value();
  impl_->observation_valid = true;
  if (impl_->state == DesktopHostState::Idle) {
    impl_->state = DesktopHostState::Probed;
  }
  return impl_->observation;
}

const DesktopObservation& DesktopHost::observation() const noexcept {
  return impl_->observation;
}

bool DesktopHost::observation_valid() const noexcept { return impl_->observation_valid; }

HostPlan DesktopHost::BuildPlan(const HostConfig& host_config) const {
  if (!impl_->observation_valid) {
    HostPlan plan;
    plan.status = PlanStatus::Error;
    plan.summary = L"Probe() must succeed before BuildPlan()";
    return plan;
  }
  return MakeHostPlan(impl_->observation, host_config.force_transparent, host_config.use_dcomp,
                      host_config.swapchain_buffer_count);
}

const HostPlan& DesktopHost::last_plan() const noexcept { return impl_->last_plan; }

Status DesktopHost::Attach(const DesktopHostConfig& config, bool confirm_desktop_mutation) {
  if (!confirm_desktop_mutation) {
    return Status(Error(static_cast<HRESULT>(E_ACCESSDENIED), L"DesktopHost::Attach",
                        L"desktop mutation requires explicit confirmation "
                        L"(--apply --confirm-desktop-mutation)"));
  }
  if (impl_->owner_thread_id != 0 && impl_->owner_thread_id != ::GetCurrentThreadId()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::Attach",
                        L"DesktopHost must be attached from the thread that will present"));
  }
  impl_->owner_thread_id = ::GetCurrentThreadId();
  impl_->config = config;
  impl_->attached_confirmed = true;
  const Status status = impl_->AttachInternal();
  if (!status.ok()) {
    LogError(status.error());
  }
  return status;
}

Status DesktopHost::Rebind() {
  if (!impl_->attached_confirmed) {
    return Status(Error(static_cast<HRESULT>(E_ACCESSDENIED), L"DesktopHost::Rebind",
                        L"host was never confirmed for desktop mutation"));
  }
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::Rebind", L"called from a non-owner thread"));
  }
  ++impl_->stats.rebind_count;
  LogInfo(L"DesktopHost::Rebind requested (explorer restart / topology change)");
  const Status status = impl_->AttachInternal();
  if (!status.ok()) {
    ++impl_->stats.rebind_failures;
    ++impl_->recent_rebind_failures;
    const ULONGLONG now = ::GetTickCount64();
    if (impl_->recent_rebind_failures >= 8 &&
        now - impl_->last_rebind_failure_tick < 30'000) {
      impl_->state = DesktopHostState::Broken;
      return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_RETRY)),
                          L"DesktopHost::Rebind",
                          L"rebind failed 8 times in 30s; giving up and keeping the shell "
                          L"wallpaper (no crash)"));
    }
    impl_->last_rebind_failure_tick = now;
  } else {
    impl_->recent_rebind_failures = 0;
  }
  return status;
}

Status DesktopHost::RecoverDevice() {
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::RecoverDevice", L"called from a non-owner thread"));
  }
  if (impl_->window == nullptr || !impl_->window->valid() || impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::RecoverDevice", L"host is not attached"));
  }
  const uint32_t width =
      static_cast<uint32_t>(impl_->bounds_screen_px.right - impl_->bounds_screen_px.left);
  const uint32_t height =
      static_cast<uint32_t>(impl_->bounds_screen_px.bottom - impl_->bounds_screen_px.top);
  LogWarn(L"DesktopHost::RecoverDevice: recreating D3D11/DComp composition target ({}x{})", width,
          height);
  const Status status = impl_->compose->Recreate(width, height);
  if (!status.ok()) {
    impl_->state = DesktopHostState::Broken;
    impl_->SetError(status.error());
    return status;
  }
  impl_->stats.frame_latency_waitable_supported = impl_->compose->frame_latency_waitable_supported();
  ++impl_->stats.device_recoveries;
  impl_->state = DesktopHostState::Composing;
  if (impl_->config.use_window_region && !impl_->tiles.empty()) {
    const Status region_status = impl_->window->SetTileRegionPx(impl_->tiles);
    impl_->tiles_region_applied = region_status.ok();
    if (!region_status.ok()) {
      LogWarn(L"SetWindowRgn after device recovery failed: {}", region_status.error().ToString());
    }
  }
  LogInfo(L"DesktopHost::RecoverDevice succeeded (total recoveries={})",
          impl_->stats.device_recoveries);
  return Status::Ok();
}

Status DesktopHost::ReconfigureDisplay() {
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::ReconfigureDisplay", L"called from a non-owner thread"));
  }
  if (impl_->window == nullptr || impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::ReconfigureDisplay", L"host is not attached"));
  }
  Result<DesktopObservation> refreshed = ProbeDesktopObservation();
  if (refreshed.ok()) {
    impl_->observation = std::move(refreshed).value();
    impl_->observation_valid = true;
  }
  Result<win32::MonitorInfo> monitor = win32::PickMonitor(
      impl_->config.host.monitor_index, impl_->config.host.monitor_id,
      /*fallback_to_primary=*/true);
  if (!monitor.ok()) {
    return Status(monitor.error());
  }
  impl_->bounds_screen_px = monitor.value().rect;
  const uint32_t width =
      static_cast<uint32_t>(impl_->bounds_screen_px.right - impl_->bounds_screen_px.left);
  const uint32_t height =
      static_cast<uint32_t>(impl_->bounds_screen_px.bottom - impl_->bounds_screen_px.top);
  Status status = impl_->window->SetBoundsScreenPx(impl_->bounds_screen_px);
  if (!status.ok()) {
    return status;
  }
  status = impl_->compose->Resize(width, height);
  if (!status.ok()) {
    LogWarn(L"canvas ResizeBuffers failed ({}); recreating composition target",
            status.error().ToString());
    const Status recreate_status = impl_->compose->Recreate(width, height);
    if (!recreate_status.ok()) {
      return recreate_status;
    }
    impl_->stats.frame_latency_waitable_supported =
        impl_->compose->frame_latency_waitable_supported();
  }
  if (impl_->config.use_window_region && !impl_->tiles.empty()) {
    const Status region_status = impl_->window->SetTileRegionPx(impl_->tiles);
    impl_->tiles_region_applied = region_status.ok();
    if (!region_status.ok()) {
      LogWarn(L"SetWindowRgn after display change failed: {}", region_status.error().ToString());
    }
  }
  LogInfo(L"display reconfigured: {}x{}", width, height);
  return Status::Ok();
}

Status DesktopHost::EnsureZOrder(bool* corrected, bool* backed_off) {
  if (corrected != nullptr) {
    *corrected = false;
  }
  if (backed_off != nullptr) {
    *backed_off = false;
  }
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::EnsureZOrder", L"called from a non-owner thread"));
  }
  if (impl_->window == nullptr || !impl_->window->valid() ||
      (impl_->state != DesktopHostState::Composing && impl_->state != DesktopHostState::Attached)) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::EnsureZOrder", L"host is not attached"));
  }
  if (!impl_->observation_valid || impl_->observation.progman == nullptr ||
      ::IsWindow(impl_->observation.progman) == FALSE) {
    impl_->MarkEvent(ShellEventFlags::TopologyChanged);
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"DesktopHost::EnsureZOrder", L"Progman is gone"));
  }
  const ULONGLONG now = ::GetTickCount64();
  if (now < impl_->next_zorder_correction_tick) {
    if (backed_off != nullptr) {
      *backed_off = true;
    }
    return Status::Ok();
  }

  std::vector<ZChild> children;
  const HWND ours = impl_->window->hwnd();
  for (HWND child : win32::GetDirectChildrenTopToBottom(impl_->observation.progman)) {
    const std::wstring class_name = [&child]() {
      wchar_t buffer[256] = {};
      const int length = ::GetClassNameW(child, buffer, 256);
      return length > 0 ? std::wstring(buffer, static_cast<size_t>(length)) : std::wstring();
    }();
    ZChild entry;
    entry.id = reinterpret_cast<uintptr_t>(child);
    if (child == ours) {
      entry.kind = ZChildKind::Ours;
    } else if (class_name == L"SHELLDLL_DefView") {
      entry.kind = ZChildKind::DefView;
    } else if (class_name == L"WorkerW") {
      entry.kind = ZChildKind::WorkerW;
    } else if (class_name == L"WlpDesktopHostWindow" && ::IsWindowVisible(child) &&
               !::IsHungAppWindow(child)) {
      entry.kind = ZChildKind::Peer;
    }
    children.push_back(entry);
  }

  const ZOrderDecision decision = DecideZOrder(children);
  if (decision.action == ZOrderAction::Reattach) {
    impl_->MarkEvent(ShellEventFlags::TopologyChanged);
    LogWarn(L"z-order check: {}", decision.note);
    return Status::Ok();
  }
  if (decision.action == ZOrderAction::InsertIntoHostStack) {
    const HWND insert_after = reinterpret_cast<HWND>(decision.insert_after);
    if (insert_after == nullptr || ::GetParent(insert_after) != impl_->observation.progman ||
        ::GetParent(ours) != impl_->observation.progman) {
      impl_->MarkEvent(ShellEventFlags::TopologyChanged);
      return Status::Ok();
    }
    if (::SetWindowPos(ours, insert_after, 0, 0, 0, 0,
                       SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
      return Status(Error::FromLastError(L"SetWindowPos(host, wallpaper stack)"));
    }
    impl_->RecordZOrderCorrection(now);
    if (corrected != nullptr) {
      *corrected = true;
    }
    LogDebug(L"z-order corrected: host re-inserted into wallpaper stack ({})", decision.note);
    return Status::Ok();
  }
  return Status::Ok();
}

Status DesktopHost::SetTiles(const std::vector<RECT>& tiles_window_px) {
  if (impl_->window == nullptr || impl_->state != DesktopHostState::Composing) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::SetTiles", L"host is not composing"));
  }
  if (!impl_->config.use_window_region) {
    if (!SameTiles(impl_->tiles, tiles_window_px)) impl_->tiles = tiles_window_px;
    return Status::Ok();
  }
  if (impl_->tiles_region_applied && SameTiles(impl_->tiles, tiles_window_px)) {
    return Status::Ok();
  }
  const Status status = impl_->window->SetTileRegionPx(tiles_window_px);
  if (status.ok()) {
    impl_->tiles = tiles_window_px;
    impl_->tiles_region_applied = true;
  }
  return status;
}

Status DesktopHost::ClearCanvas(float r, float g, float b, float a) {
  if (impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::ClearCanvas", L"compose target is not initialized"));
  }
  return impl_->compose->ClearCanvas(r, g, b, a);
}

Status DesktopHost::PresentCanvas() {
  if (impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::PresentCanvas", L"compose target is not initialized"));
  }
  if (!impl_->owner_thread()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_THREAD_ID)),
                        L"DesktopHost::PresentCanvas", L"called from a non-owner thread"));
  }
  const Status status = impl_->compose->Present(0, 0);
  if (!status.ok()) {
    LogError(status.error());
    impl_->SetError(status.error());
    if (impl_->compose->device_lost()) {
      impl_->state = DesktopHostState::Broken;
      LogCritical(L"device lost during Present; rebind/recreate required");
    }
  }
  return status;
}

Status DesktopHost::CommitVisuals() {
  if (impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::CommitVisuals", L"compose target is not initialized"));
  }
  return impl_->compose->CommitDcomp();
}

Status DesktopHost::ResizeCanvas(uint32_t width_px, uint32_t height_px) {
  if (impl_->compose == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_STATE)),
                        L"DesktopHost::ResizeCanvas", L"compose target is not initialized"));
  }
  return impl_->compose->Resize(width_px, height_px);
}

ComposeTarget* DesktopHost::compose_target() noexcept { return impl_->compose.get(); }

HostWindow* DesktopHost::host_window() noexcept { return impl_->window.get(); }

HWND DesktopHost::host_hwnd() const noexcept {
  return impl_->window != nullptr ? impl_->window->hwnd() : nullptr;
}

RECT DesktopHost::bounds_screen_px() const noexcept { return impl_->bounds_screen_px; }

ShellEventFlags DesktopHost::PollShellEvents() {
  auto events = static_cast<ShellEventFlags>(
      impl_->pending_events.exchange(0, std::memory_order_acq_rel));
  if (!impl_->wallpaper_refresh.pending() ||
      !impl_->wallpaper_refresh.Consume(::GetTickCount64()) ||
      HasFlag(events, ShellEventFlags::ExplorerRestarted) ||
      HasFlag(events, ShellEventFlags::TopologyChanged)) return events;

  auto live = ProbeDesktopObservation();
  const HWND layer = host_hwnd();
  if (live.ok() && layer && CanRetainLayer(impl_->observation, live.value(), ::GetParent(layer),
                                           impl_->config.host.force_transparent)) {
    impl_->observation = std::move(live).value();
    LogDebug(L"wallpaper changed: retained desktop layer and capture devices");
  } else {
    events |= ShellEventFlags::TopologyChanged;
  }
  return events;
}

SessionPowerState DesktopHost::session_power_state() const noexcept {
  SessionPowerState state{};
  state.session_locked = impl_->session_locked;
  state.display_off = impl_->display_off;
  state.system_suspended = impl_->system_suspended;
  return state;
}

DesktopHostState DesktopHost::state() const noexcept { return impl_->state; }

const DesktopHostStats& DesktopHost::stats() const noexcept { return impl_->stats; }

uint32_t DesktopHost::suggested_zorder_timer_ms() const noexcept {
  return impl_->config.host.zorder_check_interval_ms == 0
             ? 1000
             : impl_->config.host.zorder_check_interval_ms;
}

Status DesktopHost::RestoreWallpaperOnExit() {
  if (impl_->config.host.restore_wallpaper == RestoreWallpaperPolicy::Never) {
    LogInfo(L"wallpaper restore disabled by config (restore_wallpaper=never)");
    return Status::Ok();
  }
  // SPI_SETDESKWALLPAPER rebuilds the shell WorkerW on raised desktops, so this
  // path is only ever reached from the exit sequence. It is a no-op until a
  // future takeover-mode module marks the wallpaper as modified.
  if (!impl_->takeover_wallpaper_active) {
    LogInfo(L"wallpaper restore skipped: takeover mode never changed the wallpaper");
    return Status::Ok();
  }
  if (::SystemParametersInfoW(SPI_SETDESKWALLPAPER, 0, nullptr,
                              SPIF_UPDATEINIFILE | SPIF_SENDCHANGE) == FALSE) {
    return Status(Error::FromLastError(L"SystemParametersInfoW(SPI_SETDESKWALLPAPER)"));
  }
  LogInfo(L"wallpaper restore requested at exit");
  return Status::Ok();
}

void DesktopHost::MarkTakeoverWallpaperActive(bool active) noexcept {
  impl_->takeover_wallpaper_active = active;
}

void DesktopHost::Shutdown() noexcept {
  if (impl_ == nullptr) {
    return;
  }
  impl_->TeardownLayer();
  impl_->state = DesktopHostState::Stopped;
  impl_->owner_thread_id = 0;
  impl_->attached_confirmed = false;
}

}  // namespace wlp::desktop
