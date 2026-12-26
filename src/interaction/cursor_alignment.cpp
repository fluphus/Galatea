#include "cursor_alignment.h"
#include "pointer_geometry.h"

#include <shellscalingapi.h>

#include <cstdint>
#include <utility>

namespace wlp::interaction::detail {
namespace {

constexpr ULONGLONG kRetireAfter = 110;
constexpr ULONGLONG kQueueLimit = 230;
constexpr ULONGLONG kMoveTimeout = 115;
constexpr ULONGLONG kRecoveryPoll = 65;
constexpr ULONGLONG kMinimumPress = 32;
constexpr ULONGLONG kSettleBeforePress = 16;

bool At(POINT a, POINT b) { return a.x == b.x && a.y == b.y; }

POINT Origin(RECT window) { return {window.left, window.top}; }

bool FitsLong(int64_t value) { return value >= LONG_MIN && value <= LONG_MAX; }

LONG InputPixel(LONG physical, LONG client, LONG input) {
    // The validated scale is at most 1. A doubled LONG pixel center times a
    // positive LONG fits in int64_t, including a drag beyond the frame edge.
    const int64_t numerator = (2 * static_cast<int64_t>(physical) + 1) * input;
    const int64_t denominator = 2 * static_cast<int64_t>(client);
    const int64_t quotient = numerator / denominator;
    return static_cast<LONG>(quotient - (numerator % denominator < 0 ? 1 : 0));
}

std::optional<POINT> RequiredOrigin(const WINDOWINFO& info, POINT cursor, POINT client) {
    const auto x = static_cast<int64_t>(cursor.x) - client.x - info.rcClient.left + info.rcWindow.left;
    const auto y = static_cast<int64_t>(cursor.y) - client.y - info.rcClient.top + info.rcWindow.top;
    if (!FitsLong(x) || !FitsLong(y)) return std::nullopt;
    return POINT{static_cast<LONG>(x), static_cast<LONG>(y)};
}

bool VisiblePopup(HWND popup, HWND owner) {
    return popup && popup != owner && ::IsWindowVisible(popup);
}

WPARAM ButtonMask(UINT message) {
    switch (message) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: return MK_LBUTTON;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: return MK_RBUTTON;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: return MK_MBUTTON;
    default: return 0;
    }
}

bool Press(UINT message) {
    return message == WM_LBUTTONDOWN || message == WM_RBUTTONDOWN || message == WM_MBUTTONDOWN;
}

bool Wheel(UINT message) {
    return message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
}

bool Send(HWND target, UINT message, WPARAM keys, POINT at) {
    const auto point = PackPoint(at);
    return point && ::PostMessageW(target, message, keys, *point);
}

// SendMessageCallback completes on the issuing router thread during its
// message pump. Use a ticket so even a late callback after a rebind or
// cancellation has no pointer to a router or its former window binding.
thread_local DWORD_PTR issued_hover = 0;
thread_local DWORD_PTR delivered_hover = 0;

void CALLBACK CompleteHover(HWND, UINT, DWORD_PTR ticket, LRESULT) {
    if (ticket > delivered_hover) delivered_hover = ticket;
}

thread_local DWORD_PTR issued_probe = 0;
thread_local DWORD_PTR delivered_probe = 0;

void CALLBACK CompleteProbe(HWND, UINT, DWORD_PTR ticket, LRESULT) {
    if (ticket > delivered_probe) delivered_probe = ticket;
}

DWORD Remaining(ULONGLONG now, ULONGLONG deadline) {
    return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
}

}  // namespace

std::optional<POINT> MapCursorInput(POINT physical, SIZE client, SIZE input) {
    if (!Positive(client)) return std::nullopt;
    if ((input.cx == 0 && input.cy == 0) || SameSize(client, input)) return physical;
    if (!Positive(input) || input.cx > client.cx || input.cy > client.cy) return std::nullopt;
    return POINT{InputPixel(physical.x, client.cx, input.cx),
                 InputPixel(physical.y, client.cy, input.cy)};
}

bool InvisibleCapture(HWND hwnd) {
    const LONG_PTR ex = ::GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((ex & (kInvisibleCaptureBits | WS_EX_TOPMOST)) != kInvisibleCaptureBits) return false;
    BYTE alpha = 255;
    DWORD flags = 0;
    return ::GetLayeredWindowAttributes(hwnd, nullptr, &alpha, &flags) &&
           (flags & LWA_ALPHA) && alpha == 0;
}

void CursorAlignment::Configure(HWND target, CursorPlacement placement) {
    if (enabled()) {
        Cancel(true);
        // A detached router cannot pump an outstanding position. Queue one
        // final return behind our pending move before forgetting the HWND.
        if (return_after_move_) ReturnToParking(true, false);
        if (recovering_) {
            WINDOWINFO info{sizeof(info)};
            if (ReadWindow(&info)) (void)MoveOnMonitor(info.rcWindow, placement_.parking);
        }
    }
    *this = {};
    if (!target || !Positive(placement.client)) return;
    target_ = target;
    thread_ = ::GetWindowThreadProcessId(target, &pid_);
    placement_ = placement;
}

bool CursorAlignment::ReadWindow(WINDOWINFO* info) const {
    DWORD pid = 0;
    if (!thread_ || ::GetWindowThreadProcessId(target_, &pid) != thread_ || pid_ != pid ||
        !InvisibleCapture(target_) ||
        !::IsWindowVisible(target_) || ::IsIconic(target_) || ::IsHungAppWindow(target_) ||
        !::GetWindowInfo(target_, info)) return false;
    if ((info->dwExStyle & WS_EX_LAYOUTRTL) != 0 ||
        ::GetAwarenessFromDpiAwarenessContext(::GetWindowDpiAwarenessContext(target_)) !=
            DPI_AWARENESS_PER_MONITOR_AWARE) return false;
    const RECT client = info->rcClient;
    return static_cast<int64_t>(client.right) - client.left == placement_.client.cx &&
           static_cast<int64_t>(client.bottom) - client.top == placement_.client.cy;
}

bool CursorAlignment::ReadTarget(WINDOWINFO* info) const {
    return ReadWindow(info) && ::IsWindowEnabled(target_) &&
           !VisiblePopup(::GetLastActivePopup(target_), target_) &&
           !VisiblePopup(::GetWindow(target_, GW_ENABLEDPOPUP), target_);
}

bool CursorAlignment::Translate(POINT origin) {
    // No size, order, visibility, activation, or cursor change. Never wait
    // synchronously for the target's message pump from a mouse hook.
    return ::SetWindowPos(target_, nullptr, origin.x, origin.y, 0, 0,
                           SWP_ASYNCWINDOWPOS | SWP_NOSIZE | SWP_NOACTIVATE |
                           SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING) != FALSE;
}

bool SameMonitorDpi(HMONITOR a, HMONITOR b) {
    if (!a || !b) return false;
    if (a == b) return true;
    UINT ax = 0, ay = 0, bx = 0, by = 0;
    return SUCCEEDED(::GetDpiForMonitor(a, MDT_EFFECTIVE_DPI, &ax, &ay)) &&
           SUCCEEDED(::GetDpiForMonitor(b, MDT_EFFECTIVE_DPI, &bx, &by)) &&
           ax != 0 && ay != 0 && ax == bx && ay == by;
}

bool CursorAlignment::MoveOnMonitor(RECT window, POINT origin) {
    const auto right = static_cast<int64_t>(origin.x) + window.right - window.left;
    const auto bottom = static_cast<int64_t>(origin.y) + window.bottom - window.top;
    if (!FitsLong(right) || !FitsLong(bottom) || ::GetForegroundWindow() == target_) return false;
    const RECT next{origin.x, origin.y, static_cast<LONG>(right), static_cast<LONG>(bottom)};
    const HMONITOR monitor = ::MonitorFromRect(&window, MONITOR_DEFAULTTONEAREST);
    const HMONITOR dest = ::MonitorFromRect(&next, MONITOR_DEFAULTTONEAREST);
    return monitor && dest && (dest == monitor || SameMonitorDpi(monitor, dest)) &&
           Translate(origin);
}

bool CursorAlignment::Align(ULONGLONG now, RECT window, POINT origin) {
    if (!MoveOnMonitor(window, origin)) return false;
    previous_origin_ = Origin(window);
    request_ = origin;
    displaced_ = true;
    awaiting_position_ = true;
    position_at_ = now;
    return true;
}

CursorAlignment::Confirmation CursorAlignment::ConfirmPosition(ULONGLONG now, POINT origin) {
    if (parking_) {
        if (At(origin, placement_.parking)) {
            parking_ = false;
            parking_started_at_.reset();
        } else {
            if (!parking_started_at_) parking_started_at_ = now;
            return At(origin, previous_origin_) && now - *parking_started_at_ < kMoveTimeout
                ? Confirmation::Waiting : Confirmation::Lost;
        }
    }
    if (!displaced_) return At(origin, placement_.parking) ? Confirmation::Ready : Confirmation::Lost;
    if (At(origin, request_)) {
        awaiting_position_ = false;
        return Confirmation::Ready;
    }
    return awaiting_position_ && At(origin, previous_origin_) && now - position_at_ < kMoveTimeout
        ? Confirmation::Waiting : Confirmation::Lost;
}

void CursorAlignment::ForgetPlacement() {
    last_pointer_.reset();
    hover_request_.reset();
    parking_started_at_.reset();
    awaiting_position_ = false;
    displaced_ = false;
    return_after_move_ = false;
    parking_ = false;
    recovering_ = false;
    recovery_probe_ = 0;
    retire_at_ = 0;
    retry_at_ = 0;
    position_at_ = 0;
    release_after_ = 0;
}

void CursorAlignment::BeginRecovery() {
    // The mouse packet expired. SWP_ASYNCWINDOWPOS did not: it can still
    // execute when the player returns from loading, even if we see home now.
    // Queue one return on the same worker behind an unconfirmed move. The
    // binding might be retired before the target next pumps its queue.
    if (awaiting_position_) {
        WINDOWINFO info{sizeof(info)};
        if (ReadWindow(&info)) (void)MoveOnMonitor(info.rcWindow, placement_.parking);
    }
    ForgetPlacement();
    recovering_ = true;
}

void CursorAlignment::CheckParking() {
    if (!enabled() || busy()) return;
    RECT rect{};
    if (!::GetWindowRect(target_, &rect) || At(Origin(rect), placement_.parking)) return;
    WINDOWINFO info{sizeof(info)};
    if (::GetForegroundWindow() != target_ && ReadTarget(&info) &&
        !At(Origin(info.rcWindow), placement_.parking)) BeginRecovery();
}

void CursorAlignment::RecoverParking(ULONGLONG now, HWND foreground) {
    // The callback runs on this worker. A reply signals liveness, not a
    // particular order of Win32 messages. Always re-read the real origin.
    const bool replied = recovery_probe_ && recovery_probe_ <= delivered_probe;
    if (!replied && now < retry_at_) return;
    retry_at_ = now + kRecoveryPoll;
    if (replied) recovery_probe_ = 0;
    WINDOWINFO info{sizeof(info)};
    if (foreground == target_ || !ReadWindow(&info)) return;

    // Wait for the target to pump again. Keep just one probe outstanding.
    // Never post a train of positions or activations during a long load.
    if (!replied) {
        if (recovery_probe_) return;
        const auto ticket = ++issued_probe;
        if (::SendMessageCallbackW(target_, WM_NULL, 0, 0, CompleteProbe, ticket)) {
            recovery_probe_ = ticket;
        }
        return;
    }
    if (At(Origin(info.rcWindow), placement_.parking)) {
        ForgetPlacement();
        return;
    }
    // Reuse the normal position confirmation before accepting input.
    if (MoveOnMonitor(info.rcWindow, placement_.parking)) {
        previous_origin_ = Origin(info.rcWindow);
        parking_ = true;
        parking_started_at_ = now;
        retry_at_ = now + 2;
    }
}

void CursorAlignment::ReturnToParking(bool target_alive, bool defer) {
    if (recovering_ && target_alive) return;
    last_pointer_.reset();
    hover_request_.reset();
    hover_delivery_ = 0;
    retire_at_ = retry_at_ = release_after_ = 0;
    WINDOWINFO info{sizeof(info)};
    if (!target_alive || (!displaced_ && !parking_)) {
        ForgetPlacement();
        return;
    }
    if (::GetForegroundWindow() == target_ || !ReadWindow(&info)) {
        BeginRecovery();
        return;
    }
    if (parking_) return;
    const POINT origin = Origin(info.rcWindow);
    const bool in_flight = awaiting_position_ && !At(origin, request_) && At(origin, previous_origin_);
    if (defer && in_flight) {
        // Finish the positioning request before enqueuing the parking move.
        return_after_move_ = true;
        return;
    }
    if (!in_flight && At(origin, placement_.parking)) {
        ForgetPlacement();
        return;
    }
    if ((!in_flight && !At(origin, request_)) || !MoveOnMonitor(info.rcWindow, placement_.parking)) {
        BeginRecovery();
        return;
    }
    ForgetPlacement();
    RECT after{};
    if (!::GetWindowRect(target_, &after) || !At(Origin(after), placement_.parking)) {
        parking_ = true;
        previous_origin_ = origin;
    }
}

void CursorAlignment::PumpParking(ULONGLONG now, HWND foreground) {
    if (recovering_ && !parking_) {
        RecoverParking(now, foreground);
        return;
    }
    if (!return_after_move_ && !parking_) {
        if (retire_at_ && now >= retire_at_) ReturnToParking(foreground != target_);
        return;
    }
    if (now < retry_at_) return;
    WINDOWINFO info{sizeof(info)};
    if (foreground == target_ || !ReadWindow(&info)) {
        BeginRecovery();
        return;
    }
    const auto confirmation = ConfirmPosition(now, Origin(info.rcWindow));
    if (confirmation == Confirmation::Waiting) retry_at_ = now + 2;
    else if (confirmation == Confirmation::Lost) BeginRecovery();
    else if (recovering_) ForgetPlacement();
    else if (return_after_move_) ReturnToParking(true);
}

AlignmentStep CursorAlignment::TrackHover(ULONGLONG now, POINT cursor, POINT physical, HWND foreground,
                                           POINT& frame) {
    if (recovering_) return AlignmentStep::Rejected;
    if (pending() || pressed_) return AlignmentStep::Waiting;
    const auto client = MapCursorInput(physical, placement_.client, placement_.input);
    WINDOWINFO info{sizeof(info)};
    if (foreground == target_ || !client || !PackPoint(*client) || physical.x < 0 || physical.y < 0 ||
        physical.x >= placement_.client.cx || physical.y >= placement_.client.cy || !ReadTarget(&info)) {
        EndHover(foreground != target_);
        return AlignmentStep::Rejected;
    }
    const auto required = RequiredOrigin(info, cursor, *client);
    if (!required) {
        EndHover(true);
        return AlignmentStep::Rejected;
    }
    // A second asynchronous window translation can overtake a posted
    // mouse move. Let the destination finish using the current origin
    // before advancing it. No waiting inside the low-level mouse hook.
    if (hover_delivery_ > delivered_hover) {
        if (now - hover_sent_at_ < kMoveTimeout) return AlignmentStep::Waiting;
        EndHover(true);
        BeginRecovery();
        return AlignmentStep::Rejected;
    }
    if (!hovering_ && (!retire_at_ || now >= retire_at_)) last_pointer_.reset();
    hovering_ = true;
    return_after_move_ = false;
    retire_at_ = retry_at_ = 0;

    const POINT origin = Origin(info.rcWindow);
    const auto confirmation = ConfirmPosition(now, origin);
    if (confirmation == Confirmation::Waiting) return AlignmentStep::Waiting;
    if (confirmation == Confirmation::Lost) {
        EndHover(true);
        BeginRecovery();
        return AlignmentStep::Rejected;
    }

    PointerPosition sample{cursor, *client, frame};
    const auto confirmed = std::exchange(hover_request_, std::nullopt);
    if (!At(origin, *required)) {
        if (confirmed) {
            // Publish the confirmed sample even while newer points arrive.
            sample = *confirmed;
        } else {
            if (!Align(now, info.rcWindow, *required)) {
                EndHover(true);
                return AlignmentStep::Rejected;
            }
            hover_request_ = sample;
            return AlignmentStep::Waiting;
        }
    }
    frame = sample.frame;
    if (last_pointer_ && At(last_pointer_->screen, sample.screen) &&
        At(last_pointer_->client, sample.client)) return AlignmentStep::Idle;
    const bool native = ::GetForegroundWindow() == target_;
    const auto packed = PackPoint(sample.client);
    const DWORD_PTR ticket = ++issued_hover;
    if (native || !packed ||
        !::SendMessageCallbackW(target_, WM_MOUSEMOVE, 0, *packed, CompleteHover, ticket)) {
        EndHover(!native);
        return AlignmentStep::Rejected;
    }
    hover_delivery_ = ticket;
    hover_sent_at_ = now;
    last_client_ = sample.client;
    last_pointer_ = sample;
    return AlignmentStep::Move;
}

void CursorAlignment::EndHover(bool target_alive) {
    if (!std::exchange(hovering_, false)) return;
    if (pending() || pressed_) return;
    ReturnToParking(target_alive);
}

bool CursorAlignment::Enqueue(UINT message, WPARAM keys, POINT physical, ULONGLONG now) {
    if (!enabled() || recovering_ ||
        (!ButtonMask(message) && message != WM_MOUSEMOVE && !Wheel(message))) return false;
    const auto client = MapCursorInput(physical, placement_.client, placement_.input);
    if (!client || !PackPoint(*client)) return false;
    const Pending event{{message, keys, *client}, now};
    if (count_ && message == WM_MOUSEMOVE) {
        auto& last = queue_[(first_ + count_ - 1) % queue_.size()];
        // Once a translation is in flight, its client point is immutable.
        // Retain at most one newer move. Replacing the front packet here
        // would invalidate every acknowledgment throughout a steady drag.
        if (last.packet.message == WM_MOUSEMOVE && !(count_ == 1 && awaiting_position_)) {
            last = event;
            return true;
        }
    }
    if (count_ >= queue_.size()) return false;
    if (!count_) {
        hovering_ = false;
        hover_request_.reset();
        hover_delivery_ = 0;
        return_after_move_ = false;
        retry_at_ = 0;
    }
    queue_[(first_ + count_) % queue_.size()] = event;
    ++count_;
    retire_at_ = 0;
    return true;
}

void CursorAlignment::Pop() {
    queue_[first_] = {};
    first_ = (first_ + 1) % queue_.size();
    --count_;
}

AlignmentStep CursorAlignment::Reject() {
    Cancel(true);
    return AlignmentStep::Rejected;
}

void CursorAlignment::Cancel(bool target_alive) {
    while (count_) Pop();
    hovering_ = false;
    DWORD pid = 0;
    if (target_alive && thread_ && ::GetWindowThreadProcessId(target_, &pid) == thread_ &&
        pid == pid_) {
        if (pressed_) {
            (void)::PostMessageW(target_, WM_CANCELMODE, 0, 0);
            for (const UINT up : {WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP}) {
                const WPARAM mask = ButtonMask(up);
                if ((pressed_ & mask) != 0) {
                    pressed_ &= ~mask;
                    (void)Send(target_, up, pressed_, last_client_);
                }
            }
        }
    }
    ReturnToParking(target_alive);
    pressed_ = 0;
}

DWORD CursorAlignment::Timeout(ULONGLONG now) const {
    if (count_) return Remaining(now, retry_at_);
    if (hovering_) return INFINITE;
    if (recovery_probe_ && recovery_probe_ <= delivered_probe) return 0;
    if (return_after_move_ || parking_ || recovering_) return Remaining(now, retry_at_);
    if (retire_at_) return Remaining(now, retire_at_);
    return INFINITE;
}

AlignmentStep CursorAlignment::Pump(ULONGLONG now, POINT cursor, HWND foreground) {
    if (count_ == 0) {
        if (!hovering_) PumpParking(now, foreground);
        return AlignmentStep::Idle;
    }
    if (now < retry_at_) return AlignmentStep::Waiting;
    retry_at_ = 0;
    WINDOWINFO info{};
    info.cbSize = sizeof(info);
    if (foreground == target_) {
        ForgetPlacement();
        return Reject();
    }
    if (!ReadTarget(&info)) return Reject();

    auto& pending = queue_[first_];
    if (now - pending.queued > kQueueLimit) return Reject();
    const auto packet = pending.packet;
    const bool move = packet.message == WM_MOUSEMOVE;
    const bool press = Press(packet.message);
    const WPARAM mask = ButtonMask(packet.message);
    const bool up = mask && !press;
    if (up && (pressed_ & mask) == 0) return Reject();

    const auto& w = info.rcWindow;
    const POINT origin = Origin(w);
    // When the pointer has advanced, deliver a confirmed drag sample at its
    // original point. For a moving press, align once more after the initial
    // settle interval but never restart that interval on each new sample.
    // A click, a release, a wheel and the final move still require the live cursor.
    const auto& next_packet = queue_[(first_ + 1) % queue_.size()].packet;
    const bool followed_by_drag = count_ > 1 && next_packet.message == WM_MOUSEMOVE;
    const bool starting_drag = press && followed_by_drag && (next_packet.keys & mask) != 0;
    const bool drag_sample = awaiting_position_ && followed_by_drag &&
        ((move && pressed_) || (starting_drag && pending.press_ready_at &&
                                position_at_ >= pending.press_ready_at));
    const auto required = RequiredOrigin(info, cursor, packet.client);
    if (!required) return Reject();
    const auto confirmation = ConfirmPosition(now, origin);
    if (confirmation == Confirmation::Lost) {
        Cancel(true);
        BeginRecovery();
        return AlignmentStep::Rejected;
    }
    if (confirmation == Confirmation::Waiting) {
        retry_at_ = now + 2;
        return AlignmentStep::Waiting;
    }
    if (!At(origin, *required) && !drag_sample) {
        // Ignore stale hover positions when a button has already superseded
        // them. The button synchronizes its own move at the confirmed point.
        if (move && count_ > 1 && !pressed_) {
            Pop();
            return AlignmentStep::Waiting;
        }
        if (!Align(now, w, *required)) return Reject();
        if (press && !pending.press_ready_at) pending.press_ready_at = now + kSettleBeforePress;
        retry_at_ = now + 2;
        return AlignmentStep::Waiting;
    }
    const auto settled = pending.press_ready_at ? pending.press_ready_at : position_at_ + kSettleBeforePress;
    if (press && displaced_ && now < settled) {
        retry_at_ = settled;
        return AlignmentStep::Waiting;
    }
    if (up && now < release_after_) {
        retry_at_ = release_after_;
        return AlignmentStep::Waiting;
    }

    if (mask && (press || !At(last_client_, packet.client))) {
        const WPARAM keys = pressed_ | (packet.keys & (MK_CONTROL | MK_SHIFT));
        if (!Send(target_, WM_MOUSEMOVE, keys, packet.client)) return Reject();
    }
    if (!Send(target_, packet.message, packet.keys, Wheel(packet.message) ? cursor : packet.client)) {
        return Reject();
    }
    last_client_ = packet.client;
    if (press) {
        pressed_ |= mask;
        release_after_ = now + kMinimumPress;
    } else if (up) {
        pressed_ &= ~mask;
    }
    if (!pressed_ && (move || up)) last_pointer_ = PointerPosition{cursor, packet.client};
    Pop();
    if (!count_ && !pressed_) retire_at_ = now + kRetireAfter;
    if (move) return AlignmentStep::Move;
    if (press) return AlignmentStep::Press;
    if (up) return AlignmentStep::Release;
    return AlignmentStep::Wheel;
}

}  // namespace wlp::interaction::detail
