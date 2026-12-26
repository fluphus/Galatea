#pragma once

#include <optional>
#include <utility>

#include "app/game_adapters.h"
#include "common/log.h"
#include "interaction/pointer_router.h"

namespace wlp::app {

inline ResolvedAdapter AdapterForTarget(const CaptureWindowIdentity& target,
                                        InputProfile requested = InputProfile::Automatic) {
  if (!target.Matches()) return ResolveAdapter({}, {});
  win32::UniqueHandle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target.pid));
  wchar_t cls[256]{};
  const auto image = ProcessImage(process.get());
  if (image.empty() || !::GetClassNameW(target.hwnd, cls, static_cast<int>(std::size(cls))) ||
      !target.Matches())
    return ResolveAdapter({}, {});
  return ResolveAdapter(image.native(), cls, requested);
}

// A session survives replacement of the wallpaper HWND and capture device.
// Target identity, native behavior, mode transitions and pointer state stay
// together. The outer host retains ownership of the crash guard and journal.
class GameSession {
 public:
  GameSession(GameWindow& window, ResolvedAdapter resolved)
      : window_(window),
        target_(window.identity()),
        resolved_(std::move(resolved)),
        align_(window.parked() && policy().align_cursor),
        input_ready_(!align_) {
    if (!window.parked()) resolved_.overlay = {};
    LogInfo(L"game adapter={} desktop_cursor={} platform_overlays={}", resolved_.name, align_,
            resolved_.overlay.enabled());
  }
  ~GameSession() { Stop(); }

  bool wallpaper() const { return mode_ == Mode::Wallpaper; }
  bool prefer_left() const { return policy().prefer_left; }
  std::optional<bool> DrawsCursor() const {
    if (!align_ || !policy().input.hover || !presented_) return false;
    return resolved_.driver->DrawsCursor();
  }
  const OverlayRule& overlay() const { return resolved_.overlay; }
  interaction::PointerRouter& pointer() { return pointer_; }
  bool bound() const { return bound_; }

  bool Bind(HWND layer) {
    if (bound_) Stop();
    if (!target_.Matches()) return false;
    auto input = policy().input;
    if (!overlay().enabled()) input.popup_class = nullptr;
    if (!align_) input.window_activation = false;
    bound_ = pointer_.Start(layer, target_.hwnd, target_.pid, input);
    if (!bound_) LogWarn(L"wallpaper pointer routing unavailable");
    return bound_;
  }

  void Stop() {
    Suspend();
    pointer_.Stop();
    bound_ = false;
  }

  void Suspend() {
    pointer_.SetMode(false, false, false);
    if (!presented_) return;
    pointer_.SetPopup(nullptr, 0, {}, {});
    presented_ = false;
    input_ready_ = !align_;
    resolved_.driver->Suspend();
  }

  void FirstFrame() {
    if (presented_ || !wallpaper()) return;
    presented_ = true;
    resolved_.driver->Presented(window_);
    retry_at_ = 0;
    setup_failures_ = 0;
  }

  // Called independently of redraws. If the first frame preceded safe
  // parking, resume once the same target has settled without requiring the
  // user to toggle native mode. Never route a partially aligned gesture.
  void SetInteraction(bool passthrough, bool editing, ULONGLONG now = ::GetTickCount64()) {
    const bool visible = presented_ && wallpaper();
    if (visible && bound_ && align_ && !input_ready_ && now >= retry_at_) TryAlignment(now);
    pointer_.SetMode(visible, passthrough && input_ready_, editing);
  }

  void SetKeyboardPassthrough(bool enabled) { pointer_.SetKeyboardPassthrough(enabled); }

  bool PeerForeground() const {
    const HWND window = ::GetAncestor(::GetForegroundWindow(), GA_ROOT);
    if (!window || window == target_.hwnd) return false;
    DWORD pid = 0;
    return ::GetWindowThreadProcessId(window, &pid) != 0 && pid == target_.pid;
  }

  bool OpenNative() {
    if (!wallpaper()) return false;
    startup_.Cancel();
    Suspend();
    // Retire queued hover translations before posting native placement.
    if (align_ && bound_) pointer_.SetCursorAlignment(false, {}, {});
    if (!target_.Matches() || !resolved_.driver->EnterNative(window_, false)) {
      capture_pending_ = true;
      return false;
    }
    mode_ = Mode::OpeningNative;
    const auto requested = ::GetTickCount64();
    retried_ = false;
    size_check_ = requested + 300;
    deadline_ = requested + 900;
    return true;
  }

  void ReturnToWallpaper() {
    startup_.Cancel();
    mode_ = Mode::Wallpaper;
    capture_pending_ = true;
  }

  void CancelFocus() {
    if (mode_ == Mode::OpeningNative) mode_ = Mode::Native;
  }

  // A blocking peer, power event or boss mode must never be followed by an
  // unsolicited focus request when the native window eventually settles.
  void PollNative(ULONGLONG now, bool blocked) {
    if (blocked) CancelFocus();
    if (mode_ != Mode::OpeningNative) return;
    if (window_.NativeReady()) {
      if (::SetForegroundWindow(target_.hwnd)) {
        LogInfo(L"native game window focused");
      } else {
        LogInfo(L"native game window available from the taskbar");
      }
      CancelFocus();
    } else if (now >= deadline_) {
      LogWarn(L"the native game window did not settle at its configured size");
      CancelFocus();
    } else if (!retried_ && now >= size_check_ && ::GetForegroundWindow() != target_.hwnd &&
               window_.NativeNeedsSizeCorrection()) {
      retried_ = true;
      if (!target_.Matches() || !resolved_.driver->EnterNative(window_, true)) {
        LogWarn(L"could not correct the native window size after placement");
        CancelFocus();
      }
    }
  }

  void ResumeHiddenTarget(bool blocked) {
    if (wallpaper() && window_.parked()) {
      capture_pending_ = true;
      if (!blocked) return;
    }
    ShowWithoutWaiting(target_.hwnd, SW_SHOWNOACTIVATE);
  }

  void DisplayChanged() {
    guard_.Reset();
    const bool changed = window_.RefreshCapturePlacement();
    if (changed && wallpaper() && window_.parked()) {
      capture_pending_ = true;
    }
  }

  CapturePlacement placement() const { return window_.ReadCapturePlacement(presented_); }

  // Failure to apply placement is fatal. A temporary lack of a drawable
  // window, including minimize/restore, is a normal recoverable state.
  template <class HideLayer>
  std::optional<CapturePlacement> PollCapture(ULONGLONG now, bool allowed, HideLayer hide) {
    allowed = allowed && wallpaper();
    if (allowed && capture_pending_) {
      hide();
      if (!target_.Matches() || !resolved_.driver->EnterCapture(window_)) return std::nullopt;
      capture_pending_ = false;
      startup_.Begin(now);
      guard_.Reset();
    }
    // A visible router may be holding a translated source under the cursor.
    // Every new binding must first see the actual parking rectangle.
    const auto current = allowed ? placement() : CapturePlacement::Unavailable;
    if (current == CapturePlacement::Displaced || current == CapturePlacement::Minimized) hide();
    const bool foreground = ::GetForegroundWindow() == target_.hwnd;
    const bool settling = foreground && current == CapturePlacement::Displaced && startup_.Allows(now) &&
                          window_.SafeToFinishTakeover();
    const auto correction =
        guard_.Observe(foreground && !settling ? CapturePlacement::Unavailable : current, now);
    if (correction == PlacementAction::Repair) {
      if (settling) startup_.Cancel();
      if (!target_.Matches() || !resolved_.driver->EnterCapture(window_)) return std::nullopt;
    }
    if (correction == PlacementAction::ReportMismatch) {
      LogWarn(
          L"game window rejected the configured placement or size; "
          L"wallpaper paused until the placement is restored");
    }
    return current;
  }

 private:
  void TryAlignment(ULONGLONG now) {
    const auto setup = window_.EnableCursorAlignment();
    if (setup != CursorSetup::Ready) {
      if (setup == CursorSetup::Unsupported || (setup == CursorSetup::Failed && ++setup_failures_ >= 3)) {
        retry_at_ = ~ULONGLONG{0};
        LogWarn(L"cursor alignment unavailable ({}). Source kept parked.",
                setup == CursorSetup::Unsupported ? L"unsupported window" : L"transparency check failed");
      } else {
        if (!retry_at_) LogInfo(L"cursor alignment waiting for safe capture");
        retry_at_ = now + (setup == CursorSetup::Waiting ? 250 : 500);
      }
      return;
    }
    const SIZE input = resolved_.driver->InputViewport(window_);
    pointer_.SetCursorAlignment(true, window_.parking_origin(), window_.capture_client(), input);
    input_ready_ = true;
    if (retry_at_) LogInfo(L"cursor alignment restored after startup");
    if (HasSize(input))
      LogInfo(L"player input viewport={}x{} capture client={}x{}", input.cx, input.cy,
              window_.capture_client().cx, window_.capture_client().cy);
  }

  enum class Mode { Wallpaper, OpeningNative, Native };
  const AdapterPolicy& policy() const { return resolved_.driver->policy; }
  GameWindow& window_;
  const CaptureWindowIdentity target_;
  ResolvedAdapter resolved_;
  const bool align_;
  bool input_ready_;
  ULONGLONG retry_at_ = 0;
  unsigned setup_failures_ = 0;
  bool bound_ = false;
  bool presented_ = false;
  bool capture_pending_ = true;
  bool retried_ = false;
  Mode mode_ = Mode::Wallpaper;
  ULONGLONG size_check_ = 0;
  ULONGLONG deadline_ = 0;
  PlacementGuard guard_;
  StartupPlacement startup_;
  interaction::PointerRouter pointer_;
};

}  // namespace wlp::app
