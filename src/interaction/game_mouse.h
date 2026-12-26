#pragma once

#include <windows.h>

#include "cursor_alignment.h"
#include "input_policy.h"

namespace wlp::interaction::detail {

// Status belongs to the drawing window, never to the game. It holds no
// coordinates, button values, timestamps, counters or event history.
inline constexpr wchar_t kMouseRouteProperty[] = L"WlpMouseRouteV2";
inline constexpr wchar_t kKeyboardRouteProperty[] = L"WlpKeyboardRouteV1";
enum class KeyboardRoute : ULONG_PTR { Unknown, Disabled, Enabled, Suspended, Failed };

enum class MouseRoute : ULONG_PTR {
    Off = 1,
    Ready,
    ReadyUnity,
    ReadyAligned,
    Aligning,
    AlignmentRejected,
    AlignedPressQueued,
    AlignedReleaseQueued,
    Layout,
    Disabled,
    TargetBusy,
    FrameMismatch,
    OutsideClient,
    QueueRejected,
    PressQueued,
    ReleaseQueued,
    Cancelled,
    PopupReady,
    PopupUnavailable,
    PopupPressQueued,
    PopupReleaseQueued,
    CursorHovering
};

inline const char* MouseRouteName(MouseRoute value) {
    switch (value) {
    case MouseRoute::Off: return "off";
    case MouseRoute::Ready: return "ready";
    case MouseRoute::ReadyUnity: return "ready-unity";
    case MouseRoute::ReadyAligned: return "ready-cursor";
    case MouseRoute::Aligning: return "aligning";
    case MouseRoute::AlignmentRejected: return "alignment-rejected";
    case MouseRoute::AlignedPressQueued: return "aligned-press-queued";
    case MouseRoute::AlignedReleaseQueued: return "aligned-release-queued";
    case MouseRoute::Layout: return "editing";
    case MouseRoute::Disabled: return "paused";
    case MouseRoute::TargetBusy: return "target-unavailable";
    case MouseRoute::FrameMismatch: return "size-mismatch";
    case MouseRoute::OutsideClient: return "non-client";
    case MouseRoute::QueueRejected: return "queue-rejected";
    case MouseRoute::PressQueued: return "press-queued";
    case MouseRoute::ReleaseQueued: return "release-queued";
    case MouseRoute::Cancelled: return "cancelled";
    case MouseRoute::PopupReady: return "popup-ready";
    case MouseRoute::PopupUnavailable: return "popup-unavailable";
    case MouseRoute::PopupPressQueued: return "popup-press-queued";
    case MouseRoute::PopupReleaseQueued: return "popup-release-queued";
    case MouseRoute::CursorHovering: return "ready-cursor-hover";
    }
    return "unknown";
}

// Some Unity players gate their mouse queue on the application's input
// notifications. Use one pair per gesture or continuous exposed hover on
// an aligned player. DefWindowProc may act on WM_ACTIVATE, so reserve it for
// verified invisible, no-activate captures that explicitly need this message.
// Never attach input queues, request foreground focus or repeat activations.
class GameMouseSession {
public:
    void Bind(HWND target, InputPolicy policy) {
        target_ = target;
        notify_ = policy.focus_notifications;
        activate_ = policy.window_activation;
        keep_active_ = policy.focus_notifications && policy.keep_active;
        pending_ = false;
        release_ = 0;
    }

    bool notifies_focus() const { return notify_; }
    bool keeps_active() const { return keep_active_; }
    bool active() const { return pending_; }

    // Called when the OS itself made target_ the real foreground window.
    // Windows will send real deactivation messages when foreground leaves,
    // so clear our synthetic flag and re-assert once target_ is backgrounded.
    void ObserveRealForeground() {
        pending_ = false;
        release_ = 0;
    }

    bool Begin() {
        if (!notify_) return true;
        if (!::IsWindowEnabled(target_) || !::IsWindowVisible(target_) || ::IsIconic(target_) ||
            ::GetForegroundWindow() == target_) return false;
        const HWND popup = ::GetLastActivePopup(target_);
        if (popup && popup != target_ && ::IsWindowVisible(popup)) return false;
        if (activate_ && !InvisibleCapture(target_)) return false;
        release_ = 0;
        if (pending_) return true;
        if (!::PostMessageW(target_, WM_ACTIVATEAPP, TRUE, 0)) return false;
        if (activate_ && !::PostMessageW(target_, WM_ACTIVATE, WA_ACTIVE, 0)) {
            (void)::PostMessageW(target_, WM_ACTIVATEAPP, FALSE, 0);
            return false;
        }
        if (!::PostMessageW(target_, WM_SETFOCUS, 0, 0)) {
            if (activate_) (void)::PostMessageW(target_, WM_ACTIVATE, WA_INACTIVE, 0);
            (void)::PostMessageW(target_, WM_ACTIVATEAPP, FALSE, 0);
            return false;
        }
        pending_ = true;
        return true;
    }

    void Released(ULONGLONG now) {
        // When keep_active_ is enabled, hold the synthetic active state until
        // an explicit suspend/edit/popup/stop calls End().
        if (keep_active_) return;
        // Let the engine poll the frame containing the up event before a
        // deactivation. Another down in the same burst reuses this session.
        if (pending_) release_ = now + 240;
    }

    void End(bool target_alive) {
        if (pending_ && target_alive && ::GetForegroundWindow() != target_) {
            if (activate_) (void)::PostMessageW(target_, WM_ACTIVATE, WA_INACTIVE, 0);
            (void)::PostMessageW(target_, WM_KILLFOCUS, 0, 0);
            (void)::PostMessageW(target_, WM_ACTIVATEAPP, FALSE, 0);
        }
        pending_ = false;
        release_ = 0;
    }

    DWORD Timeout(ULONGLONG now) const {
        if (!release_) return INFINITE;
        return now >= release_ ? 0 : static_cast<DWORD>(release_ - now);
    }

private:
    HWND target_ = nullptr;
    bool notify_ = false;
    bool activate_ = false;
    bool keep_active_ = false;
    bool pending_ = false;
    ULONGLONG release_ = 0;
};

}  // namespace wlp::interaction::detail
