#include "pointer_router.h"

#include "desktop_hit_test.h"
#include "game_cursor.h"
#include "cursor_alignment.h"
#include "cursor_timeline.h"
#include "game_mouse.h"
#include "pointer_geometry.h"
#include "picture_bounds.h"
#include "touchpad_input.h"

#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace wlp::interaction {
namespace {

using detail::Contains;
using detail::MouseRoute;
using detail::Positive;
using detail::SameRect;
using detail::SameSize;

constexpr UINT kWheelUp = 0x100;
constexpr UINT kWheelDown = 0x101;
constexpr DWORD kWheelSettleMilliseconds = 170;
// GetTickCount64 can advance in alternating 15/16 ms steps. Rounding the
// lower step up to two ticks needlessly skips every other pointer sample.
constexpr DWORD kCursorSampleMs = 15;
constexpr DWORD kCursorCheckMs = 50;
constexpr DWORD kCursorCoveredMs = 130;
constexpr DWORD kCursorAckMs = 3;
constexpr DWORD kIdleParkingCheckMs = 250;
constexpr double kDipsPerZoomNotch = 32;
constexpr UINT kModifiers = MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_WIN;
constexpr WPARAM kGameButtons = MK_LBUTTON | MK_RBUTTON | MK_MBUTTON;

struct Button {
    UINT down;
    UINT up;
    UINT key;
    WPARAM mask;
};

constexpr std::array kButtons{
    Button{WM_LBUTTONDOWN, WM_LBUTTONUP, VK_LBUTTON, MK_LBUTTON},
    Button{WM_RBUTTONDOWN, WM_RBUTTONUP, VK_RBUTTON, MK_RBUTTON},
    Button{WM_MBUTTONDOWN, WM_MBUTTONUP, VK_MBUTTON, MK_MBUTTON},
    Button{WM_XBUTTONDOWN, WM_XBUTTONUP, VK_XBUTTON1, MK_XBUTTON1},
    Button{WM_XBUTTONDOWN, WM_XBUTTONUP, VK_XBUTTON2, MK_XBUTTON2},
};

const Button* ButtonFor(UINT message, DWORD data) {
    for (const Button& button : kButtons) {
        if (message != button.down && message != button.up) continue;
        if (button.key == VK_XBUTTON1 && HIWORD(data) != XBUTTON1) continue;
        if (button.key == VK_XBUTTON2 && HIWORD(data) != XBUTTON2) continue;
        return &button;
    }
    return nullptr;
}

bool Wheel(UINT message) {
    return message == WM_MOUSEWHEEL || message == WM_MOUSEHWHEEL;
}

bool NativeMouseEvent(UINT message, const MSLLHOOKSTRUCT& event) {
    constexpr ULONG_PTR kTabletSignatureMask = 0xFFFFFF00;
    constexpr ULONG_PTR kTabletSignature = 0xFF515700;
    if ((event.flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0 ||
        (event.dwExtraInfo & kTabletSignatureMask) == kTabletSignature) return false;
    if (!Wheel(message)) return true;

    // A compatibility wheel can arrive in fractional steps even without the
    // injected bit. The LL hook cannot identify the wheel device. Reserve
    // tagged, fractional, and otherwise ambiguous wheels for layout only.
    const SHORT delta = static_cast<SHORT>(HIWORD(event.mouseData));
    return event.flags == 0 && event.dwExtraInfo == 0 && LOWORD(event.mouseData) == 0 &&
           delta % WHEEL_DELTA == 0;
}

bool NativeKeyEvent(const KBDLLHOOKSTRUCT& event) {
    return (event.flags & (LLKHF_INJECTED | LLKHF_LOWER_IL_INJECTED)) == 0;
}

bool KeyMessageDown(UINT message) {
    return message == WM_KEYDOWN || message == WM_SYSKEYDOWN;
}

bool KeyMessageUp(UINT message) {
    return message == WM_KEYUP || message == WM_SYSKEYUP;
}

bool IsModifierKey(UINT vk) {
    return vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU;
}

UINT CanonicalModifierKey(UINT vk) {
    if (vk == VK_LSHIFT || vk == VK_RSHIFT) return VK_SHIFT;
    if (vk == VK_LCONTROL || vk == VK_RCONTROL) return VK_CONTROL;
    if (vk == VK_LMENU || vk == VK_RMENU) return VK_MENU;
    return vk;
}

bool IsReservedSystemKey(UINT vk, UINT modifiers) {
    if (vk == VK_LWIN || vk == VK_RWIN || (modifiers & MOD_WIN) != 0) return true;
    if (vk == VK_SNAPSHOT || vk == VK_PROCESSKEY || vk == VK_PACKET || vk == VK_KANA ||
        vk == VK_KANJI || vk == VK_CONVERT || vk == VK_NONCONVERT || vk == VK_MODECHANGE ||
        vk == VK_CAPITAL || vk == VK_NUMLOCK || vk == VK_SCROLL) return true;
    if (vk == VK_SPACE && (modifiers & (MOD_CONTROL | MOD_SHIFT)) != 0) return true;
    if ((modifiers & MOD_ALT) && (vk == VK_TAB || vk == VK_F4 || vk == VK_F6 ||
                                  vk == VK_SPACE || vk == VK_RETURN)) return true;
    if (vk == VK_F10 && modifiers == MOD_SHIFT) return true;
    if (vk == VK_ESCAPE && (modifiers & (MOD_ALT | MOD_CONTROL)) != 0) return true;
    if (vk == VK_DELETE && (modifiers & (MOD_CONTROL | MOD_ALT)) == (MOD_CONTROL | MOD_ALT)) {
        return true;
    }
    return false;
}

LPARAM PackKeyLParam(UINT scan_code, bool extended, bool alt_down, bool previous_down, bool key_up) {
    return 1L |
           (static_cast<LPARAM>(scan_code & 0xFFu) << 16) |
           (extended ? (1L << 24) : 0L) |
           (alt_down ? (1L << 29) : 0L) |
           (previous_down ? (1L << 30) : 0L) |
           (key_up ? (1L << 31) : 0L);
}

constexpr size_t KeyIndex(UINT vk, bool extended) {
    return vk + (extended ? 256u : 0u);
}

struct HeldKey {
    UINT vk = 0;
    UINT scan = 0;
    bool extended = false;
    bool sys = false;
    HWND target = nullptr;
};

bool KeyDown(int key) {
    return (::GetAsyncKeyState(key) & 0x8000) != 0;
}

UINT Modifiers() {
    UINT result = 0;
    if (KeyDown(VK_MENU)) result |= MOD_ALT;
    if (KeyDown(VK_CONTROL)) result |= MOD_CONTROL;
    if (KeyDown(VK_SHIFT)) result |= MOD_SHIFT;
    if (KeyDown(VK_LWIN) || KeyDown(VK_RWIN)) result |= MOD_WIN;
    return result;
}

WPARAM MessageModifiers(UINT modifiers) {
    WPARAM result = 0;
    if ((modifiers & MOD_CONTROL) != 0) result |= MK_CONTROL;
    if ((modifiers & MOD_SHIFT) != 0) result |= MK_SHIFT;
    return result;
}

#if !WLP_POINTER_QA
WPARAM PressedButtons() {
    WPARAM result = 0;
    const bool swapped = ::GetSystemMetrics(SM_SWAPBUTTON) != 0;
    for (const Button& button : kButtons) {
        UINT key = button.key;
        if (swapped && key == VK_LBUTTON) key = VK_RBUTTON;
        else if (swapped && key == VK_RBUTTON) key = VK_LBUTTON;
        if (KeyDown(static_cast<int>(key))) result |= button.mask;
    }
    return result;
}
#endif

struct Geometry {
    std::vector<RECT> tiles;
    std::vector<RECT> drawn;
    SIZE canvas{};
    SIZE source{};
};

enum class GameSurface { Main, Popup };

struct PopupGeometry {
    HWND window = nullptr;
    DWORD pid = 0;
    DWORD thread = 0;
    SIZE source{};
    std::vector<RECT> drawn;
};

bool VisiblePopup(HWND popup, HWND owner) {
    return popup && popup != owner && ::IsWindowVisible(popup);
}

HWND ActivePopup(HWND owner) {
    const HWND last = ::GetLastActivePopup(owner);
    if (VisiblePopup(last, owner)) return last;
    // A no-activate platform overlay may leave the owner's activation record intact.
    const HWND enabled = ::GetWindow(owner, GW_ENABLEDPOPUP);
    return VisiblePopup(enabled, owner) ? enabled : nullptr;
}

bool ContainsRect(RECT outer, RECT inner) {
    return Positive(inner) && inner.left >= outer.left && inner.top >= outer.top &&
           inner.right <= outer.right && inner.bottom <= outer.bottom;
}

bool SamePoint(POINT a, POINT b) {
    return a.x == b.x && a.y == b.y;
}

bool SameRectangles(const std::vector<RECT>& a, const std::vector<RECT>& b) {
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), SameRect);
}

Geometry PrepareGeometry(const std::vector<RECT>& tiles, const std::vector<RECT>& drawn,
                         SIZE canvas, SIZE source) {
    Geometry result;
    if (!Positive(canvas)) return result;
    result.canvas = canvas;
    result.source = source;
    result.tiles.resize(tiles.size());
    result.drawn.resize(tiles.size());
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        if (!detail::FitsPicture(tiles[i], canvas)) continue;
        result.tiles[i] = tiles[i];
        if (i < drawn.size() && Positive(source) && ContainsRect(tiles[i], drawn[i])) {
            result.drawn[i] = drawn[i];
        }
    }
    return result;
}

struct LayoutUpdate {
    RECT rect{};
    bool finished = false;
};

struct LayoutGesture {
    std::size_t index;
    RECT original;
    RECT hit;
    POINT start;
    POINT anchor;
    SIZE canvas;
    detail::ResizeEdges edges;
    WPARAM button;
    UINT dpi;
    RECT current;
    bool changed = false;
};

struct WheelLayout {
    std::size_t index;
    RECT start;
    RECT rounded;
    detail::PreciseRect precise;
    std::optional<RECT> delivered;
    ULONGLONG finish_at = 0;
};

struct Hit {
    std::size_t index;
    POINT local;
    POINT origin;
};

// Active hover belongs only to the verified cursor-reading player. It
// shares its existing input session with a gesture, never its packet queue.
struct CursorWatch {
    bool armed = false;
    bool active = false;
    bool confirmed = false;
    ULONGLONG started = 0;
    detail::CursorTimeline samples;
    std::optional<POINT> last_move;
    uint64_t motion = 0;
    RECT picture{};
    bool inside = false;
    bool awaiting_move = false;
    ULONGLONG due = 0;
    ULONGLONG next_sample = 0;
};

struct GameGesture {
    GameSurface surface;
    Hit hit;
    RECT drawn;
    detail::SourceMapping source;
    detail::MessagePoint last;
    WPARAM buttons;
    WPARAM modifiers;
    bool cancelled = false;
};

}  // namespace

class PointerRouter::Impl {
public:
    bool Start(HWND layer, HWND target, DWORD target_pid, InputPolicy policy);
    void Stop();
    void SetMode(bool visible, bool passthrough, bool editing);
    void SetKeyboardPassthrough(bool enabled);
    void SetReservedHotkeys(std::vector<ReservedHotkey> hotkeys);
    void SetCursorAlignment(bool enabled, POINT parking, SIZE physical_client, SIZE input);
    void Publish(const std::vector<RECT>& tiles, const std::vector<RECT>& drawn,
                 SIZE canvas, SIZE source);
    void SetPopup(HWND popup, DWORD pid, SIZE source, const std::vector<RECT>& drawn);
    std::optional<POINT> CursorSample(int64_t frame_stamp, uint64_t* motion);
    std::optional<POINT> ActiveCursor(int64_t frame_stamp) const;
    ULONGLONG CursorHoverStart();
    void ReportCursorPicture(bool seen);
    bool TakeLayout(std::size_t* index, RECT* rect, bool* finished);
    void SetBossHotkey(UINT virtual_key, UINT modifiers);
    bool TakeBossHotkey();

#if WLP_POINTER_QA
    bool DispatchForTest(UINT message, const MSLLHOOKSTRUCT& event, UINT modifiers,
                         Impl* next = nullptr);
    bool DispatchKeyForTest(UINT message, const KBDLLHOOKSTRUCT& event, UINT modifiers,
                            POINT cursor, Impl* next = nullptr);
#endif

private:
    void StopLocked();
    void ThreadMain();
    void SyncHooks();
    void RemoveHooks();
    void Wake() const;

    static LRESULT CALLBACK MouseHook(int code, WPARAM message, LPARAM payload);
    static LRESULT CALLBACK KeyboardHook(int code, WPARAM message, LPARAM payload);
    static void CALLBACK ShellEvent(HWINEVENTHOOK, DWORD event, HWND window, LONG, LONG,
                                    DWORD, DWORD);

    bool TargetAlive() const;
    bool MainBlockedByPopup() const;
    bool PopupAvailable() const;
    bool CanRoute(GameSurface surface) const;
    bool ShouldKeepActive() const;
    void EnsureKeepActive();
    bool IsReservedAppHotkey(UINT vk, UINT modifiers) const;
    bool KeyTargetAlive(HWND dest, bool target_alive) const;
    void ReleaseHeldKeys(bool target_alive);
    void CheckHeldKeysHover(POINT cursor);
    template<class Next>
    LRESULT RouteKey(UINT message, const KBDLLHOOKSTRUCT& event, std::optional<UINT> modifiers,
                     std::optional<POINT> cursor, Next&& next);
    bool DispatchKey(UINT message, const KBDLLHOOKSTRUCT& event, UINT modifiers, POINT cursor,
                     bool may_claim);
    GameSurface Surface() const;
    HWND SurfaceWindow(GameSurface surface) const;
    const std::vector<RECT>& SurfaceDrawn(GameSurface surface) const;
    SIZE SurfaceSize(GameSurface surface) const;
    void Status(MouseRoute route) const;
    MouseRoute ReadyStatus() const;
    void Hover(POINT screen);
    bool CanWatchCursor() const;
    void ScheduleCursor(bool immediate = false);
    void EndCursorHover();
    void RefreshCursor(ULONGLONG now);
    void PumpAligned(ULONGLONG now);
    template<class Next>
    LRESULT Route(UINT message, const MSLLHOOKSTRUCT& event, std::optional<UINT> modifiers,
                  Next&& next);
    bool Dispatch(UINT message, POINT screen, DWORD data, UINT modifiers, bool may_claim,
                  bool game_surface_current);
    bool HandleBoss(UINT message, DWORD data, UINT modifiers, const Button* button);
    std::optional<Hit> HitTest(POINT screen, const std::vector<RECT>& rectangles);
    bool BeginLayout(POINT screen, WPARAM button);
    void MoveLayout(POINT screen, bool finished);
    void CancelLayout();
    bool ZoomLayout(POINT screen, double delta, std::optional<std::size_t> expected = {});
    bool LayoutWheel(POINT screen, DWORD data, UINT modifiers, bool compatibility);
    void FinishWheelLayout();
    std::optional<detail::MessagePoint> CapturedPoint(POINT screen, bool captured) const;
    bool GameDown(const Button& button, POINT screen, UINT modifiers);
    void GameMove(POINT screen, UINT modifiers);
    void GameUp(const Button& button, POINT screen, UINT modifiers);
    bool GameWheel(UINT message, POINT screen, DWORD data, UINT modifiers);
    void CancelGame();
    void ChangeSurface();
    bool Post(GameSurface surface, UINT message, WPARAM wparam, POINT point);

    std::mutex lifetime_;
    std::mutex state_;
    std::condition_variable ready_;
    std::thread thread_;
    HANDLE change_ = nullptr;
    bool initialized_ = false;
    bool available_ = false;
    bool stopping_ = false;
    HHOOK hook_ = nullptr;
    HHOOK key_hook_ = nullptr;
    HWINEVENTHOOK shell_events_ = nullptr;
    static thread_local Impl* receiver_;

    HWND layer_ = nullptr;
    HWND target_ = nullptr;
    DWORD target_pid_ = 0;
    DWORD target_thread_ = 0;
    detail::DesktopHitTest desktop_;
    InputPolicy policy_{};
    detail::GameMouseSession session_;
    detail::CursorAlignment alignment_;
#if !WLP_POINTER_QA
    detail::TouchpadInput touchpad_;
    std::optional<detail::TouchpadState> touchpad_status_;
#endif
#if WLP_POINTER_QA
    POINT fixture_cursor_{};
    UINT fixture_modifiers_ = 0;
#endif
    CursorWatch cursor_watch_{};
    detail::CursorVisibility cursor_visibility_;
    ULONGLONG next_parking_check_ = 0;
    std::optional<POINT> hover_;
    ULONGLONG next_hover_ = 0;
    bool visible_ = false;
    bool passthrough_ = false;
    bool editing_ = false;
    bool keyboard_passthrough_ = false;
    detail::KeyboardRoute keyboard_status_ = detail::KeyboardRoute::Unknown;
    // Pair a physical press with its first recipient, even after the pointer
    // moves. Keep only transient ownership flags, never text or input history.
    std::bitset<512> passed_keys_;
    std::bitset<512> draining_keys_;
    std::vector<ReservedHotkey> reserved_hotkeys_;
    std::vector<HeldKey> held_keys_;
    std::vector<HeldKey> forwarded_modifiers_;
    Geometry geometry_;
    PopupGeometry popup_;
    std::uint64_t game_surface_revision_ = 0;
    std::vector<std::optional<LayoutUpdate>> layouts_;

    WPARAM held_ = 0;
    WPARAM consumed_ = 0;
    std::optional<GameGesture> game_;
    std::optional<LayoutGesture> layout_;
    std::optional<WheelLayout> wheel_layout_;

    UINT boss_key_ = 0;
    UINT boss_modifiers_ = 0;
    WPARAM boss_held_ = 0;
    bool boss_pending_ = false;
};

thread_local PointerRouter::Impl* PointerRouter::Impl::receiver_ = nullptr;

bool PointerRouter::Impl::Start(HWND layer, HWND target, DWORD target_pid, InputPolicy policy) {
    DWORD layer_pid = 0;
    DWORD actual_target_pid = 0;
    const DWORD target_thread = ::GetWindowThreadProcessId(target, &actual_target_pid);
    if (layer == target || !::GetWindowThreadProcessId(layer, &layer_pid) ||
        layer_pid != ::GetCurrentProcessId() || target_thread == 0 ||
        target_pid != actual_target_pid) return false;

    const std::lock_guard lifetime(lifetime_);
    if (thread_.joinable() && layer_ == layer && target_ == target &&
        target_pid_ == target_pid && target_thread_ == target_thread && policy_ == policy) return true;
    StopLocked();

    std::unique_lock state(state_);
    layer_ = layer;
    target_ = target;
    target_pid_ = target_pid;
    target_thread_ = target_thread;
    policy_ = policy;
    session_.Bind(target, policy);
    change_ = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!change_ || !desktop_.Start(layer)) {
        state.unlock();
        StopLocked();
        return false;
    }

    try {
        thread_ = std::thread(&Impl::ThreadMain, this);
    } catch (const std::system_error&) {
        state.unlock();
        StopLocked();
        return false;
    }
    ready_.wait(state, [this] { return initialized_; });
    const bool available = available_;
    state.unlock();
    if (!available) StopLocked();
    return available;
}

void PointerRouter::Impl::Stop() {
    const std::lock_guard lifetime(lifetime_);
    StopLocked();
}

void PointerRouter::Impl::StopLocked() {
    {
        const std::lock_guard state(state_);
        visible_ = false;
        passthrough_ = false;
        editing_ = false;
        desktop_.SetActive(false);
        ReleaseHeldKeys(TargetAlive());
        CancelGame();
        alignment_.Configure(nullptr, {});
        session_.End(TargetAlive());
        hover_.reset();
        next_hover_ = 0;
        cursor_watch_ = {};
        cursor_visibility_ = {};
        CancelLayout();
        stopping_ = true;
        Wake();
    }
    if (thread_.joinable()) thread_.join();
    desktop_.Stop();

    const std::lock_guard state(state_);
    if (change_) ::CloseHandle(change_);
    change_ = nullptr;
    initialized_ = false;
    available_ = false;
    stopping_ = false;
    if (layer_ && ::IsWindow(layer_)) {
        ::RemovePropW(layer_, detail::kMouseRouteProperty);
        ::RemovePropW(layer_, detail::kKeyboardRouteProperty);
        ::RemovePropW(layer_, detail::kTouchpadStateProperty);
    }
#if !WLP_POINTER_QA
    touchpad_status_.reset();
#endif
    layer_ = nullptr;
    target_ = nullptr;
    target_pid_ = 0;
    target_thread_ = 0;
    held_ = 0;
    consumed_ = 0;
    boss_held_ = 0;
    boss_pending_ = false;
    keyboard_passthrough_ = false;
    keyboard_status_ = detail::KeyboardRoute::Unknown;
    draining_keys_.reset();
    passed_keys_.reset();
    reserved_hotkeys_.clear();
    held_keys_.clear();
    forwarded_modifiers_.clear();
    game_.reset();
    layout_.reset();
    wheel_layout_.reset();
    geometry_ = {};
    popup_ = {};
    game_surface_revision_ = 0;
    layouts_.clear();
}

void PointerRouter::Impl::Wake() const {
    if (change_) ::SetEvent(change_);
}

void PointerRouter::Impl::SetCursorAlignment(bool enabled, POINT parking, SIZE physical_client,
                                             SIZE input) {
    const std::lock_guard state(state_);
    if (!available_ || stopping_) return;
    if (!game_ || game_->surface == GameSurface::Main) CancelGame();
    if (!enabled || !ShouldKeepActive()) session_.End(TargetAlive());
    hover_.reset();
    cursor_watch_ = {};
    cursor_visibility_ = {};
    next_parking_check_ = 0;
    alignment_.Configure(enabled ? target_ : nullptr, {parking, physical_client, input});
    Wake();
}

void PointerRouter::Impl::SetKeyboardPassthrough(bool enabled) {
    const std::lock_guard state(state_);
    if (keyboard_passthrough_ == enabled) return;
    keyboard_passthrough_ = enabled;
    if (!enabled) ReleaseHeldKeys(TargetAlive());
    Wake();
}

void PointerRouter::Impl::SetReservedHotkeys(std::vector<ReservedHotkey> hotkeys) {
    const std::lock_guard state(state_);
    reserved_hotkeys_ = std::move(hotkeys);
}

void PointerRouter::Impl::SetMode(bool visible, bool passthrough, bool editing) {
    const std::lock_guard state(state_);
    if (!available_ || stopping_ ||
        (visible == visible_ && passthrough == passthrough_ && editing == editing_)) return;
    const bool keep_active_next =
        session_.keeps_active() && visible && !editing && !stopping_ && !MainBlockedByPopup();
    if (!visible || editing) ReleaseHeldKeys(TargetAlive());
    if (!visible || !passthrough || editing) {
        CancelGame();
        if (!keep_active_next && held_keys_.empty()) session_.End(TargetAlive());
        hover_.reset();
        cursor_watch_ = {};
        cursor_visibility_ = {};
    }
    if (!visible || editing != editing_) CancelLayout();
    if (!visible) {
        FinishWheelLayout();
        wheel_layout_.reset();
        held_ = 0;
        consumed_ = 0;
    } else if (!visible_) {
#if !WLP_POINTER_QA
        held_ = PressedButtons() | boss_held_;
#endif
    }
    visible_ = visible;
    passthrough_ = passthrough;
    editing_ = editing;
    Status(ReadyStatus());
    desktop_.SetActive(visible);
#if !WLP_POINTER_QA
    // A restored wallpaper can appear under a stationary physical cursor.
    if (CanWatchCursor()) ScheduleCursor(true);
#endif
    Wake();
}

void PointerRouter::Impl::Publish(const std::vector<RECT>& tiles, const std::vector<RECT>& drawn,
                                  SIZE canvas, SIZE source) {
    Geometry next = PrepareGeometry(tiles, drawn, canvas, source);
    const std::lock_guard state(state_);
    if (!available_ || stopping_) return;
    if (layout_ && (!SameSize(geometry_.canvas, next.canvas) ||
                    layout_->index >= next.tiles.size() || !Positive(next.tiles[layout_->index]))) {
        CancelLayout();
    }
    const bool canvas_changed = !SameSize(geometry_.canvas, next.canvas);
    const bool source_changed = !SameSize(geometry_.source, next.source);
    const bool drawn_changed = !SameRectangles(geometry_.drawn, next.drawn);
    if (canvas_changed || source_changed || drawn_changed) cursor_visibility_ = {};
    if (alignment_.busy() && (canvas_changed || source_changed || drawn_changed)) CancelGame();
    if (game_ && game_->surface == GameSurface::Main &&
        (canvas_changed || source_changed || game_->hit.index >= next.drawn.size() ||
         !SameRect(game_->drawn, next.drawn[game_->hit.index]))) {
        CancelGame();
    }
    if (popup_.window && !popup_.drawn.empty() &&
        (canvas_changed || drawn_changed || !SameRectangles(geometry_.tiles, next.tiles))) {
        ChangeSurface();
        popup_.drawn.clear();
        Status(ReadyStatus());
    }
    if (wheel_layout_) {
        const auto& zoom = *wheel_layout_;
        const auto index = zoom.index;
        // A publication can repeat the old visible tile while a layout
        // sample is pending. Accept the last sample handed to the renderer
        // as its own update. A resized canvas or an unrelated layout starts
        // a new wheel sequence.
        if (!SameSize(geometry_.canvas, next.canvas) || index >= next.tiles.size() ||
            (!SameRect(next.tiles[index], geometry_.tiles[index]) &&
             (!zoom.delivered || !SameRect(next.tiles[index], *zoom.delivered)))) {
            if (layouts_[index] && !layouts_[index]->finished) layouts_[index].reset();
            wheel_layout_.reset();
        }
    }
    if (layouts_.size() != next.tiles.size()) layouts_.resize(next.tiles.size());
    geometry_ = std::move(next);
    if ((canvas_changed || source_changed || drawn_changed) && cursor_watch_.armed) {
        ScheduleCursor(true);
    }
}

void PointerRouter::Impl::SetPopup(HWND window, DWORD pid, SIZE source,
                                  const std::vector<RECT>& drawn) {
    const std::lock_guard state(state_);
    if (!available_ || stopping_) return;
    PopupGeometry next;
    if (window) {
        next.window = window;
        next.pid = pid;
        DWORD actual_pid = 0;
        const DWORD thread = ::GetWindowThreadProcessId(window, &actual_pid);
        if (pid == actual_pid) next.thread = thread;
        next.source = source;
        if (Positive(source) && !drawn.empty()) {
            next.drawn.resize(geometry_.tiles.size());
            const std::size_t count = std::min(geometry_.tiles.size(), drawn.size());
            for (std::size_t i = 0; i < count; ++i) {
                if (Positive(geometry_.drawn[i]) && ContainsRect(geometry_.tiles[i], drawn[i])) {
                    next.drawn[i] = drawn[i];
                }
            }
        }
    }
    if (popup_.window == next.window && popup_.pid == next.pid && popup_.thread == next.thread &&
        SameSize(popup_.source, next.source) && SameRectangles(popup_.drawn, next.drawn)) return;
    ChangeSurface();
    popup_ = std::move(next);
    Status(ReadyStatus());
#if !WLP_POINTER_QA
    if (CanWatchCursor()) ScheduleCursor(true);
#endif
    Wake();
}

bool PointerRouter::Impl::TakeLayout(std::size_t* index, RECT* rect, bool* finished) {
    if (!index || !rect || !finished) return false;
    const std::lock_guard state(state_);
    for (std::size_t i = 0; i < layouts_.size(); ++i) {
        if (!layouts_[i]) continue;
        *index = i;
        *rect = layouts_[i]->rect;
        *finished = layouts_[i]->finished;
        if (wheel_layout_ && wheel_layout_->index == i) wheel_layout_->delivered = *rect;
        layouts_[i].reset();
        return true;
    }
    return false;
}

void PointerRouter::Impl::SetBossHotkey(UINT virtual_key, UINT modifiers) {
    const std::lock_guard state(state_);
    if (virtual_key != kWheelUp && virtual_key != kWheelDown &&
        std::none_of(kButtons.begin(), kButtons.end(), [virtual_key](const Button& button) {
            return button.key == virtual_key;
        })) virtual_key = 0;
    modifiers &= kModifiers;
    if (boss_key_ == virtual_key && boss_modifiers_ == modifiers) return;
    boss_key_ = virtual_key;
    boss_modifiers_ = modifiers;
    boss_pending_ = false;
    Wake();
}

bool PointerRouter::Impl::TakeBossHotkey() {
    const std::lock_guard state(state_);
    return std::exchange(boss_pending_, false);
}

void PointerRouter::Impl::ThreadMain() {
#if WLP_POINTER_QA
    // The test fixture uses an isolated desktop. New worker threads otherwise
    // inherit the process desktop, not their creating thread's desktop.
    const HDESK fixture = ::GetThreadDesktop(::GetWindowThreadProcessId(layer_, nullptr));
    if (!fixture || !::SetThreadDesktop(fixture)) {
        const std::lock_guard state(state_);
        initialized_ = true;
        available_ = false;
        ready_.notify_one();
        return;
    }
#endif
    const detail::DpiContext dpi;
    receiver_ = this;
    bool available = static_cast<bool>(dpi);
#if !WLP_POINTER_QA
    if (available) {
        hook_ = ::SetWindowsHookExW(WH_MOUSE_LL, MouseHook, ::GetModuleHandleW(nullptr), 0);
        available = hook_ != nullptr;
    }
    if (available) {
        // The raw source reports a gesture only. Both acquisition and
        // delivery check the same shell occlusion and drawing as mouse input.
        (void)touchpad_.Start(this,
            [](void* context, POINT screen) -> std::optional<std::size_t> {
                auto& router = *static_cast<Impl*>(context);
                const std::lock_guard state(router.state_);
                if (!router.visible_ || router.stopping_ || router.game_ || router.layout_ ||
                    router.alignment_.pending() || ::GetForegroundWindow() == router.target_ ||
                    router.consumed_ || router.boss_held_ || PressedButtons()) return std::nullopt;
                router.EndCursorHover();  // Alt can be pressed without moving the pointer.
                const auto hit = router.HitTest(screen, router.geometry_.drawn);
                return hit ? std::optional{hit->index} : std::nullopt;
            },
            [](void* context, POINT screen, std::size_t index, double delta) {
                auto& router = *static_cast<Impl*>(context);
                const std::lock_guard state(router.state_);
                if (!router.visible_ || router.stopping_ || router.game_ || router.layout_ ||
                    router.alignment_.pending() || ::GetForegroundWindow() == router.target_ ||
                    router.consumed_ || router.boss_held_ || PressedButtons()) return;
                (void)router.ZoomLayout(screen, delta, index);
            });
    }
#endif
    {
        const std::lock_guard state(state_);
        available_ = available;
        initialized_ = true;
        SyncHooks();
    }
    ready_.notify_one();

    ULONGLONG stop_deadline = 0;
    detail::GameCursor cursor(layer_, desktop_);
    for (;;) {
        DWORD delay = INFINITE;
        bool show_game_cursor = false, tracking = false;
        {
            const std::lock_guard state(state_);
            SyncHooks();
            EnsureKeepActive();
            if (game_ && game_->cancelled) CancelGame();
            const ULONGLONG now = ::GetTickCount64();
            if (stopping_) {
                if (!game_) break;
                if (stop_deadline == 0) stop_deadline = now + 150;
                if (now >= stop_deadline) break;
            }
            if (wheel_layout_ && wheel_layout_->finish_at != 0) {
                if (now >= wheel_layout_->finish_at) FinishWheelLayout();
                else delay = static_cast<DWORD>(wheel_layout_->finish_at - now);
            }
            if (alignment_.Timeout(now) == 0) PumpAligned(now);
            if ((cursor_watch_.armed || cursor_watch_.active) && !game_ && !alignment_.pending()) {
                if (now >= cursor_watch_.due) RefreshCursor(now);
                if (cursor_watch_.armed || cursor_watch_.active) {
                    const auto due = cursor_watch_.due;
                    delay = std::min(delay, due > now ? static_cast<DWORD>(due - now) : 0UL);
                }
            }
            // A late SWP_ASYNCWINDOWPOS can arrive even after cancellation
            // with the cursor outside the drawing. Check only idle managed
            // sources, under the same lock that protects active gestures.
            if (visible_ && alignment_.enabled() && !popup_.window && !alignment_.busy()) {
                if (now >= next_parking_check_) {
                    next_parking_check_ = now + kIdleParkingCheckMs;
                    alignment_.CheckParking();
                }
                delay = std::min(delay, static_cast<DWORD>(next_parking_check_ - now));
            }
            if (ShouldKeepActive()) {
                delay = std::min(delay, kIdleParkingCheckMs);
            }
            if (!held_keys_.empty() || !forwarded_modifiers_.empty()) {
                POINT at{};
#if WLP_POINTER_QA
                at = fixture_cursor_;
                CheckHeldKeysHover(at);
#else
                if (::GetCursorPos(&at)) CheckHeldKeysHover(at);
                else ReleaseHeldKeys(TargetAlive());
#endif
                if (!held_keys_.empty() || !forwarded_modifiers_.empty()) {
                    delay = std::min(delay, kCursorCheckMs);
                }
            }
            // RefreshCursor and the idle check can initiate a return.
            delay = std::min(delay, alignment_.Timeout(now));
            // A mouse-up deadline can expire during a long key hold. Wait for
            // the key release instead of polling an expired timer in a tight loop.
            if (held_keys_.empty() && !ShouldKeepActive()) {
                const DWORD timeout = session_.Timeout(now);
                if (timeout == 0) session_.End(TargetAlive());
                else delay = std::min(delay, timeout);
            }
            if (hover_) {
                if (now >= next_hover_) {
                    const POINT at = *hover_;
                    hover_.reset();
                    next_hover_ = now + 33;
                    Hover(at);
                } else {
                    delay = std::min(delay, static_cast<DWORD>(next_hover_ - now));
                }
            }
            if (game_ && game_->cancelled) delay = std::min<DWORD>(delay, 20);
            show_game_cursor = CanWatchCursor() && !layout_ && cursor_visibility_.Visible(now);
            tracking = cursor_watch_.active || ActiveCursor(0).has_value();
            if (show_game_cursor) delay = std::min(delay, kCursorCheckMs);
        }
        // Window creation and hit testing must not occur in the low-level
        // hook or with the state lock held. The same thread owns the cursor.
        cursor.Sync(show_game_cursor, tracking);
        if (::MsgWaitForMultipleObjectsEx(1, &change_, delay, QS_ALLINPUT,
                                           MWMO_INPUTAVAILABLE) == WAIT_FAILED) break;
        MSG message{};
        while (::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
            ::TranslateMessage(&message);
            ::DispatchMessageW(&message);
        }
    }
#if !WLP_POINTER_QA
    touchpad_.Stop();
#endif
    RemoveHooks();
    receiver_ = nullptr;
}

void PointerRouter::Impl::SyncHooks() {
#if !WLP_POINTER_QA
    touchpad_.SetEnabled(available_ && !stopping_ && visible_);
    const auto status = touchpad_.State();
    if (status != touchpad_status_) {
        touchpad_status_ = status;
        (void)::SetPropW(layer_, detail::kTouchpadStateProperty,
                         reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(status)));
    }
    const bool needed = available_ && !stopping_ && (visible_ || boss_key_ != 0);
    if (needed && !hook_) {
        hook_ = ::SetWindowsHookExW(WH_MOUSE_LL, MouseHook, ::GetModuleHandleW(nullptr), 0);
    } else if (!needed && hook_) {
        ::UnhookWindowsHookEx(hook_);
        hook_ = nullptr;
        boss_held_ = 0;
    }
    const bool need_keyboard = available_ && !stopping_ && visible_ && keyboard_passthrough_ && !editing_;
    const bool keep_hook = need_keyboard || (!stopping_ && draining_keys_.any());
    if (keep_hook && !key_hook_) {
        key_hook_ = ::SetWindowsHookExW(WH_KEYBOARD_LL, KeyboardHook, ::GetModuleHandleW(nullptr), 0);
    } else if (!keep_hook && key_hook_) {
        passed_keys_.reset();
        ::UnhookWindowsHookEx(key_hook_);
        key_hook_ = nullptr;
        ReleaseHeldKeys(TargetAlive());
    }
    const bool need_events = needed && visible_;
    if (need_events && !shell_events_) {
        DWORD shell_pid = 0;
        ::GetWindowThreadProcessId(::GetShellWindow(), &shell_pid);
        if (shell_pid != 0) {
            shell_events_ = ::SetWinEventHook(EVENT_OBJECT_CREATE, EVENT_OBJECT_PARENTCHANGE,
                                              nullptr, ShellEvent, shell_pid, 0,
                                              WINEVENT_OUTOFCONTEXT);
        }
    } else if (!need_events && shell_events_) {
        ::UnhookWinEvent(shell_events_);
        shell_events_ = nullptr;
    }
#endif
    using detail::KeyboardRoute;
    auto keyboard_route = !keyboard_passthrough_ ? KeyboardRoute::Disabled
                        : !visible_ || editing_ ? KeyboardRoute::Suspended
                                                : KeyboardRoute::Enabled;
#if !WLP_POINTER_QA
    if (keyboard_route == KeyboardRoute::Enabled && !key_hook_) keyboard_route = KeyboardRoute::Failed;
#endif
    if (keyboard_route != keyboard_status_ && layer_ &&
        ::SetPropW(layer_, detail::kKeyboardRouteProperty,
                   reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(keyboard_route)))) {
        keyboard_status_ = keyboard_route;
    }
}

void PointerRouter::Impl::RemoveHooks() {
    if (shell_events_) ::UnhookWinEvent(shell_events_);
    if (key_hook_) ::UnhookWindowsHookEx(key_hook_);
    if (hook_) ::UnhookWindowsHookEx(hook_);
    shell_events_ = nullptr;
    key_hook_ = nullptr;
    hook_ = nullptr;
}

LRESULT CALLBACK PointerRouter::Impl::MouseHook(int code, WPARAM message, LPARAM payload) {
    const auto next = [code, message, payload] {
        return ::CallNextHookEx(nullptr, code, message, payload);
    };
    if (code != HC_ACTION || !receiver_ || !payload) return next();
    const auto event = *reinterpret_cast<const MSLLHOOKSTRUCT*>(payload);
    return receiver_->Route(static_cast<UINT>(message), event, std::nullopt, next);
}

LRESULT CALLBACK PointerRouter::Impl::KeyboardHook(int code, WPARAM message, LPARAM payload) {
    const auto next = [code, message, payload] {
        return ::CallNextHookEx(nullptr, code, message, payload);
    };
    if (code != HC_ACTION || !receiver_ || !payload) return next();
    const auto event = *reinterpret_cast<const KBDLLHOOKSTRUCT*>(payload);
    return receiver_->RouteKey(static_cast<UINT>(message), event, std::nullopt, std::nullopt, next);
}

void CALLBACK PointerRouter::Impl::ShellEvent(HWINEVENTHOOK, DWORD event, HWND window, LONG object,
                                              LONG, DWORD, DWORD) {
    if (receiver_ && window && (object == OBJID_WINDOW || object == OBJID_CLIENT)) {
        receiver_->desktop_.OnShellEvent(window, event);
    }
}

#if WLP_POINTER_QA
bool PointerRouter::Impl::DispatchForTest(UINT message, const MSLLHOOKSTRUCT& event, UINT modifiers,
                                         Impl* next) {
    const detail::DpiContext dpi;
    return dpi && Route(message, event, modifiers, [&]() -> LRESULT {
        return next && next->DispatchForTest(message, event, modifiers) ? 1 : 0;
    }) != 0;
}

bool PointerRouter::Impl::DispatchKeyForTest(UINT message, const KBDLLHOOKSTRUCT& event,
                                             UINT modifiers, POINT cursor, Impl* next) {
    const detail::DpiContext dpi;
    return dpi && RouteKey(message, event, modifiers, cursor, [&]() -> LRESULT {
        return next && next->DispatchKeyForTest(message, event, modifiers, cursor) ? 1 : 0;
    }) != 0;
}
#endif

bool PointerRouter::Impl::ShouldKeepActive() const {
    return session_.keeps_active() && visible_ && !editing_ && !stopping_ && !MainBlockedByPopup();
}

void PointerRouter::Impl::EnsureKeepActive() {
    if (!session_.keeps_active()) return;
    const bool alive = TargetAlive();
    if (!ShouldKeepActive() || !alive) {
        session_.End(alive);
        return;
    }
    if (::GetForegroundWindow() == target_) {
        session_.ObserveRealForeground();
        return;
    }
    if (!session_.active()) {
        (void)session_.Begin();
    }
}

bool PointerRouter::Impl::IsReservedAppHotkey(UINT vk, UINT modifiers) const {
    const UINT normalized = modifiers & kModifiers;
    return std::any_of(reserved_hotkeys_.begin(), reserved_hotkeys_.end(),
                       [vk, normalized](const ReservedHotkey& item) {
                           return item.virtual_key == vk &&
                                  (item.modifiers & kModifiers) == normalized;
                       });
}

bool PointerRouter::Impl::KeyTargetAlive(HWND dest, bool target_alive) const {
    if (!dest) return false;
    if (dest == target_) return target_alive;
    DWORD pid = 0;
    return dest == popup_.window && popup_.thread &&
           ::GetWindowThreadProcessId(dest, &pid) == popup_.thread && pid == popup_.pid;
}

void PointerRouter::Impl::ReleaseHeldKeys(bool target_alive) {
    const bool had_keys = !held_keys_.empty() || !forwarded_modifiers_.empty();
    const auto release_list = [&](std::vector<HeldKey>& list) {
        for (const HeldKey& key : list) {
            const HWND dest = key.target;
            // Only modifiers also travel through the native input queue. A key
            // owned by the wallpaper still needs its release after a focus change.
            if (!KeyTargetAlive(dest, target_alive)) continue;
            if (IsModifierKey(key.vk) && ::GetForegroundWindow() == dest) continue;
            const LPARAM lp = PackKeyLParam(key.scan, key.extended, key.sys, true, true);
            (void)::PostMessageW(dest, key.sys ? WM_SYSKEYUP : WM_KEYUP,
                                 static_cast<WPARAM>(key.vk), lp);
        }
        list.clear();
    };
    for (const auto& key : held_keys_) draining_keys_.set(KeyIndex(key.vk, key.extended));
    release_list(held_keys_);
    release_list(forwarded_modifiers_);
    if (had_keys && !game_ && !cursor_watch_.active && !ShouldKeepActive()) {
        session_.Released(::GetTickCount64());
        Wake();
    }
}

void PointerRouter::Impl::CheckHeldKeysHover(POINT cursor) {
    if (held_keys_.empty() && forwarded_modifiers_.empty()) return;
    if (!visible_ || !keyboard_passthrough_ || editing_ || layout_ || stopping_ ||
        !::IsWindowVisible(layer_)) {
        ReleaseHeldKeys(TargetAlive());
        return;
    }
    const GameSurface surface = Surface();
    if (!CanRoute(surface) || !HitTest(cursor, SurfaceDrawn(surface))) {
        ReleaseHeldKeys(TargetAlive());
    }
}

template<class Next>
LRESULT PointerRouter::Impl::RouteKey(UINT message, const KBDLLHOOKSTRUCT& event,
                                      std::optional<UINT> test_modifiers,
                                      std::optional<POINT> test_cursor, Next&& next) {
    if ((!KeyMessageDown(message) && !KeyMessageUp(message)) || !NativeKeyEvent(event)) {
        return next();
    }
    const LRESULT downstream = next();
    const std::lock_guard state(state_);
    if (!available_ || stopping_ || event.vkCode >= 256) return downstream;

    const bool down = KeyMessageDown(message);
    const bool extended = (event.flags & LLKHF_EXTENDED) != 0;
    const size_t index = KeyIndex(event.vkCode, extended);
    if (draining_keys_[index]) {
        if (!down) {
            draining_keys_.reset(index);
            if (draining_keys_.none()) Wake();
        }
        return 1;
    }
    if (passed_keys_[index]) {
        if (!down) passed_keys_.reset(index);
        return downstream;
    }
    const bool modifier = IsModifierKey(event.vkCode);
    const bool owned = !modifier && std::any_of(held_keys_.begin(), held_keys_.end(),
        [&](const HeldKey& key) { return key.vk == event.vkCode && key.extended == extended; });
    // A key can already be held when a newly enabled hook sees its first repeat.
    if (!test_modifiers && down && !owned && !modifier && KeyDown(static_cast<int>(event.vkCode))) {
        passed_keys_.set(index);
        return downstream;
    }

    UINT modifiers = 0;
    if (test_modifiers) {
        modifiers = *test_modifiers;
    } else {
        modifiers = Modifiers();
        if ((event.flags & LLKHF_ALTDOWN) != 0) modifiers |= MOD_ALT;
    }

    POINT cursor{};
    if (test_cursor) {
        cursor = *test_cursor;
#if WLP_POINTER_QA
        fixture_cursor_ = cursor;
        fixture_modifiers_ = modifiers;
#endif
    } else if (down && !::GetCursorPos(&cursor)) {
        ReleaseHeldKeys(TargetAlive());
        if (owned) return 1;
        if (!modifier) passed_keys_.set(index);
        return downstream;
    }

    const bool claimed = DispatchKey(message, event, modifiers, cursor, downstream == 0);
    if (claimed || owned) return 1;
    if (down && !modifier) passed_keys_.set(index);
    return downstream;
}

bool PointerRouter::Impl::DispatchKey(UINT message, const KBDLLHOOKSTRUCT& event, UINT modifiers,
                                      POINT cursor, bool may_claim) {
    const UINT raw_vk = static_cast<UINT>(event.vkCode);
    const bool down = KeyMessageDown(message);
    const bool up = KeyMessageUp(message);
    const bool extended = (event.flags & LLKHF_EXTENDED) != 0;
    const bool alt_down = (event.flags & LLKHF_ALTDOWN) != 0 || (modifiers & MOD_ALT) != 0;
    const bool sys = message == WM_SYSKEYDOWN || message == WM_SYSKEYUP || alt_down;

    if (down && (IsReservedSystemKey(raw_vk, modifiers) || IsReservedAppHotkey(raw_vk, modifiers))) {
        ReleaseHeldKeys(TargetAlive());
        return false;
    }

    // Forward modifier edges to the game while hovering, but never swallow them
    // so OS modifier state, Alt+Tab, Alt+drag layout editing, and RegisterHotKey
    // continue to work reliably.
    if (IsModifierKey(raw_vk)) {
        const UINT canonical = CanonicalModifierKey(raw_vk);
        auto it = std::find_if(forwarded_modifiers_.begin(), forwarded_modifiers_.end(),
                               [canonical](const HeldKey& item) { return item.vk == canonical; });
        if (up) {
            if (it != forwarded_modifiers_.end()) {
                const HWND dest = it->target;
                if (KeyTargetAlive(dest, TargetAlive()) && ::GetForegroundWindow() != dest) {
                    const LPARAM lp = PackKeyLParam(event.scanCode, extended, alt_down, true, true);
                    (void)::PostMessageW(dest, sys ? WM_SYSKEYUP : WM_KEYUP,
                                         static_cast<WPARAM>(canonical), lp);
                }
                forwarded_modifiers_.erase(it);
            }
            return false;
        }
        if (may_claim && visible_ && keyboard_passthrough_ && !editing_ && !layout_ &&
            ::IsWindowVisible(layer_)) {
            const GameSurface surface = Surface();
            if (CanRoute(surface) && HitTest(cursor, SurfaceDrawn(surface))) {
                const HWND dest = SurfaceWindow(surface);
                const bool repeat = it != forwarded_modifiers_.end();
                const LPARAM lp = PackKeyLParam(event.scanCode, extended, alt_down, repeat, false);
                if (::PostMessageW(dest, sys ? WM_SYSKEYDOWN : WM_KEYDOWN,
                                   static_cast<WPARAM>(canonical), lp)) {
                    if (!repeat && forwarded_modifiers_.size() < 8) {
                        forwarded_modifiers_.push_back(
                            HeldKey{canonical, event.scanCode, extended, sys, dest});
                        Wake();
                    }
                }
            }
        }
        return false;
    }

    auto held_it = std::find_if(held_keys_.begin(), held_keys_.end(),
                                [raw_vk, extended](const HeldKey& item) {
                                    return item.vk == raw_vk && item.extended == extended;
                                });
    if (up) {
        if (held_it == held_keys_.end()) return false;
        const HeldKey entry = *held_it;
        held_keys_.erase(held_it);
        if (KeyTargetAlive(entry.target, TargetAlive())) {
            const LPARAM lp = PackKeyLParam(event.scanCode, extended, alt_down, true, true);
            (void)::PostMessageW(entry.target, sys ? WM_SYSKEYUP : WM_KEYUP,
                                 static_cast<WPARAM>(entry.vk), lp);
        }
        if (held_keys_.empty() && !game_ && !cursor_watch_.active && !ShouldKeepActive()) {
            session_.Released(::GetTickCount64());
            Wake();
        }
        return true;
    }

    if (!down || !may_claim || !visible_ || !keyboard_passthrough_ || editing_ || layout_ ||
        !::IsWindowVisible(layer_)) {
        if (!held_keys_.empty()) ReleaseHeldKeys(TargetAlive());
        return false;
    }

    const GameSurface surface = Surface();
    const bool popup = surface == GameSurface::Popup;
    if (!CanRoute(surface) || !HitTest(cursor, SurfaceDrawn(surface))) {
        if (!held_keys_.empty()) ReleaseHeldKeys(TargetAlive());
        return false;
    }

    if (held_it == held_keys_.end() && held_keys_.size() >= 32) return false;
    if (!popup && !session_.Begin()) {
        ReleaseHeldKeys(TargetAlive());
        return false;
    }
    const HWND dest = SurfaceWindow(surface);
    const bool repeat = held_it != held_keys_.end();
    const LPARAM lp = PackKeyLParam(event.scanCode, extended, alt_down, repeat, false);
    if (!::PostMessageW(dest, sys ? WM_SYSKEYDOWN : WM_KEYDOWN,
                        static_cast<WPARAM>(raw_vk), lp)) {
        ReleaseHeldKeys(TargetAlive());
        if (!popup && !game_ && !cursor_watch_.active && !ShouldKeepActive()) session_.End(TargetAlive());
        return false;
    }
    // The receiving message loop translates this key. Posting WM_CHAR here would type twice.
    if (!repeat) {
        held_keys_.push_back(HeldKey{raw_vk, event.scanCode, extended, sys, dest});
        Wake();
    }
    return true;
}

template<class Next>
LRESULT PointerRouter::Impl::Route(UINT message, const MSLLHOOKSTRUCT& event,
                                   std::optional<UINT> test_modifiers, Next&& next) {
    const bool native = NativeMouseEvent(message, event);
    if (!native && !Wheel(message)) {
        if (message == WM_MOUSEMOVE) {
            // Do not let the stationary-position check turn a filtered
            // pointer move into a game input notification.
            const std::lock_guard state(state_);
            if (cursor_watch_.armed) {
                cursor_watch_.armed = false;
                cursor_watch_.due = 0;
                Wake();
            }
        }
        return next();
    }
    const DWORD data = event.mouseData;
    UINT modifiers = 0;
    bool observe = false;
    std::uint64_t game_surface_revision = 0;
    {
        const std::lock_guard state(state_);
        const bool moving = message == WM_MOUSEMOVE;
        const bool check_boss = native && !moving && (boss_key_ != 0 || boss_held_ != 0);
        const bool hover = (popup_.window || policy_.hover) &&
                           passthrough_ && !editing_ && !held_ && !consumed_;
        const bool track_keys = !held_keys_.empty() || !forwarded_modifiers_.empty();
        observe = available_ && !stopping_ &&
                  ((visible_ && (!moving || game_ || layout_ || hover || track_keys)) || check_boss);
        if (observe) {
            game_surface_revision = game_surface_revision_;
            if (test_modifiers) modifiers = *test_modifiers;
            else if (!moving || game_ || hover) modifiers = Modifiers();
            // An explicitly bound mouse boss key has priority over later
            // hooks. Earlier wallpaper hooks check this result before routing.
            if (check_boss && HandleBoss(message, data, modifiers, ButtonFor(message, data))) return 1;
        }
    }
    // Other wallpaper hooks still see a recorded gesture's ordinary events.
    // The HWND stack selects the layer independently of this callback order.
    const LRESULT downstream = next();
    if (!observe) return downstream;
    const std::lock_guard state(state_);
    if (!available_ || stopping_ || !visible_) return downstream;
    if (!native) {
        // Ambiguous wheel input cannot enter game or boss processing. Only an
        // eligible gesture over our exposed drawing can use it for layout.
        return downstream == 0 && LayoutWheel(event.pt, data, modifiers, true) ? 1 : downstream;
    }
    // Geometry can change while another hook is running. An earlier event
    // can still finish an owned pair or edit, but cannot acquire a new game route.
    if (Dispatch(message, event.pt, data, modifiers, downstream == 0,
                 game_surface_revision == game_surface_revision_)) return 1;
    return downstream;
}

bool PointerRouter::Impl::HandleBoss(UINT message, DWORD data, UINT modifiers, const Button* button) {
    if (button && message == button->up && (boss_held_ & button->mask) != 0) {
        boss_held_ &= ~button->mask;
        held_ &= ~button->mask;
        return true;
    }
    if (boss_key_ == 0 || boss_modifiers_ != modifiers) return false;
    if (button && message == button->down && button->key == boss_key_) {
        if ((boss_held_ & button->mask) != 0) return true;
        if ((consumed_ & button->mask) != 0) return false;
        boss_held_ |= button->mask;
        if (visible_) held_ |= button->mask;
    } else if (message == WM_MOUSEWHEEL) {
        const SHORT delta = static_cast<SHORT>(HIWORD(data));
        if (delta == 0 || boss_key_ != (delta > 0 ? kWheelUp : kWheelDown)) return false;
    } else {
        return false;
    }
    ReleaseHeldKeys(TargetAlive());
    CancelGame();
    CancelLayout();
    FinishWheelLayout();
    boss_pending_ = true;
    return true;
}

bool PointerRouter::Impl::Dispatch(UINT message, POINT screen, DWORD data, UINT modifiers,
                                   bool may_claim, bool game_surface_current) {
#if WLP_POINTER_QA
    fixture_cursor_ = screen;
    fixture_modifiers_ = modifiers;
#endif
    const Button* button = ButtonFor(message, data);
    if (message != WM_MOUSEMOVE) hover_.reset();
    if (button && message == button->down) {
        const WPARAM owned = consumed_ | boss_held_;
        // A missed native up (for example if a different hook handled it)
        // cannot make a later down on the same button look like a repeat.
        // Keep our own pairing and consult the OS for unrelated native holds.
#if !WLP_POINTER_QA
        held_ = PressedButtons() | owned;
#endif
        held_ &= ~(button->mask & ~owned);
    }
    const WPARAM before = held_;
    if (button) {
        if (message == button->down) held_ |= button->mask;
        else held_ &= ~button->mask;
    }
    if (message == WM_MOUSEMOVE && may_claim && game_surface_current &&
        (cursor_watch_.active || game_) && CanWatchCursor()) {
        const auto& last = cursor_watch_.last_move;
        if (!last || last->x != screen.x || last->y != screen.y) {
            cursor_watch_.last_move = screen;
            ++cursor_watch_.motion;
        }
    }
    if (CanWatchCursor() && !game_) {
        // The low-level hook only signals the router. It never waits for a
        // hover translation, suppresses free movement, or takes mouse capture.
        if (may_claim && game_surface_current) {
            // Crossing the visible border ends the hover immediately,
            // including while a previous translation is awaiting its reply.
            const bool inside = Contains(cursor_watch_.picture, screen);
            const bool crossing = inside != cursor_watch_.inside;
            cursor_watch_.inside = inside;
            ScheduleCursor(message != WM_MOUSEMOVE || modifiers != 0 || crossing);
        } else if (cursor_watch_.armed) {
            cursor_watch_.armed = false;
            cursor_watch_.due = 0;
            Wake();
        }
    }
    if (message == WM_MOUSEMOVE) {
        if (!held_keys_.empty() || !forwarded_modifiers_.empty()) CheckHeldKeysHover(screen);
        if (!::IsWindowVisible(layer_)) {
            CancelGame();
            CancelLayout();
            return false;
        }
        if (layout_) MoveLayout(screen, false);
        else if (game_ && !game_->cancelled) GameMove(screen, modifiers);
        else if (may_claim && game_surface_current && !game_ &&
                 (popup_.window || (policy_.hover && !alignment_.enabled())) &&
                 passthrough_ && !editing_ && !held_ && !consumed_ && !modifiers) {
            const bool wake = !hover_;
            hover_ = screen;
            if (wake) Wake();
        } else {
            hover_.reset();
        }
        return false;
    }

    if (button && message == button->up) {
        if ((consumed_ & button->mask) == 0) return false;
        consumed_ &= ~button->mask;
        if (layout_ && button->mask == layout_->button) MoveLayout(screen, true);
        else if (game_ && (game_->buttons & button->mask) != 0 && !game_->cancelled) {
            GameUp(*button, screen, modifiers);
        }
        return true;
    }

    if (!may_claim) return false;

    if (button && message == button->down) {
        if ((before & button->mask) != 0 || (kGameButtons & button->mask) == 0 || layout_) return false;
        if (game_) {
            if (game_->cancelled || (before & ~game_->buttons) != 0) return false;
        } else if (before || consumed_) {
            return false;
        }

        bool claimed = false;
        const bool layout_button = (button->mask == MK_LBUTTON && (editing_ || modifiers == MOD_ALT)) ||
                                   (button->mask == MK_RBUTTON && modifiers == MOD_ALT);
        if (!game_ && layout_button) {
            claimed = BeginLayout(screen, button->mask);
        } else if (game_surface_current && passthrough_ && !editing_ &&
                   (modifiers & (MOD_ALT | MOD_WIN)) == 0) {
            claimed = GameDown(*button, screen, modifiers);
        }
        if (claimed) consumed_ |= button->mask;
        return claimed;
    }

    if (Wheel(message) && LayoutWheel(screen, data, modifiers, false)) return true;
    if (Wheel(message) && game_surface_current && passthrough_ && !editing_ && !layout_ &&
        (modifiers & (MOD_ALT | MOD_WIN)) == 0 &&
        ((held_ | consumed_) & ~(game_ ? game_->buttons : 0)) == 0) {
        return GameWheel(message, screen, data, modifiers);
    }
    return false;
}

std::optional<Hit> PointerRouter::Impl::HitTest(POINT screen, const std::vector<RECT>& rectangles) {
    if (rectangles.empty() || !Positive(geometry_.canvas)) return std::nullopt;
    const auto client = detail::ReadWindowClient(layer_);
    if (!client || !Contains(client->physical, screen)) return std::nullopt;
    const POINT origin{client->physical.left, client->physical.top};
    if (!SameSize(geometry_.canvas, {client->physical.right - origin.x,
                                     client->physical.bottom - origin.y})) return std::nullopt;

    const POINT local{screen.x - origin.x, screen.y - origin.y};
    const auto tile = detail::HitTile(rectangles, local);
    if (!tile || detail::NativePointerBusy() || !desktop_.Exposed(screen)) return std::nullopt;
    return Hit{*tile, local, origin};
}

bool PointerRouter::Impl::BeginLayout(POINT screen, WPARAM button) {
    // Legacy layouts can contain a very wide or tall letterbox. Keeping
    // its invisible margins would prevent the picture reaching either edge.
    const auto& rectangles = geometry_.drawn;
    const auto hit = HitTest(screen, rectangles);
    if (!hit) return false;
    if (alignment_.busy()) CancelGame();
    FinishWheelLayout();
    const RECT tile = wheel_layout_ && wheel_layout_->index == hit->index
                          ? wheel_layout_->rounded : geometry_.drawn[hit->index];
    wheel_layout_.reset();
    const RECT active = rectangles[hit->index];
    UINT dpi = ::GetDpiForWindow(layer_);
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
    layout_ = LayoutGesture{hit->index, tile, active, screen, hit->local, geometry_.canvas,
                             detail::HitEdges(active, hit->local, dpi), button, dpi, tile};
    return true;
}

void PointerRouter::Impl::MoveLayout(POINT screen, bool finished) {
    const auto& drag = *layout_;
    RECT rect{};
    if (drag.button == MK_RBUTTON) {
        const double dy = static_cast<double>(drag.start.y) - screen.y;
        const double delta = dy * WHEEL_DELTA * USER_DEFAULT_SCREEN_DPI / (kDipsPerZoomNotch * drag.dpi);
        const auto precise = detail::ZoomTile(detail::PreciseTile(drag.original), drag.original,
                                               drag.anchor, delta, drag.canvas, drag.dpi);
        rect = detail::RoundTile(precise, drag.canvas);
    } else {
        rect = detail::DragTile(drag.original, drag.hit, drag.start, screen,
                                drag.edges, drag.canvas, drag.dpi);
    }
    const bool changed = !SameRect(rect, drag.current);
    if (changed || (finished && drag.changed)) {
        layouts_[drag.index] = LayoutUpdate{rect, finished};
    }
    if (finished) layout_.reset();
    else {
        layout_->current = rect;
        layout_->changed |= changed;
    }
}

void PointerRouter::Impl::CancelLayout() {
    if (!layout_) return;
    auto& update = layouts_[layout_->index];
    if (update && !update->finished) update.reset();
    layout_.reset();
}

bool PointerRouter::Impl::LayoutWheel(POINT screen, DWORD data, UINT modifiers, bool compatibility) {
#if !WLP_POINTER_QA
    if (!layout_ && !game_ && !consumed_) held_ = PressedButtons() | boss_held_;
#endif
    if (layout_ || game_ || held_ != 0 || consumed_ != 0) return false;
    // Older touch-to-wheel translation can expose a synthetic Ctrl modifier.
    // Preserve exact chord matching for ordinary mouse wheels.
    if (compatibility) modifiers &= ~static_cast<UINT>(MOD_CONTROL);
    if (modifiers != MOD_ALT && !(editing_ && modifiers == 0)) return false;
#if !WLP_POINTER_QA
    // Windows can synthesize a wheel for the same physical two-finger
    // gesture. Do not multiply its scale a second time.
    if (touchpad_.ActiveGesture() && modifiers == MOD_ALT) {
        return HitTest(screen, geometry_.drawn).has_value();
    }
#endif
    return ZoomLayout(screen, static_cast<SHORT>(HIWORD(data)));
}

bool PointerRouter::Impl::ZoomLayout(POINT screen, double delta,
                                     std::optional<std::size_t> expected) {
    if (delta == 0 || !std::isfinite(delta)) return false;
    const auto hit = HitTest(screen, geometry_.drawn);
    if (!hit || (expected && hit->index != *expected)) return false;
    if (alignment_.busy()) CancelGame();
    if (!wheel_layout_ || wheel_layout_->index != hit->index) {
        FinishWheelLayout();
        const RECT shown = geometry_.drawn[hit->index];
        const RECT start = layouts_[hit->index] ? layouts_[hit->index]->rect : shown;
        wheel_layout_ = WheelLayout{hit->index, start, start, detail::PreciseTile(start),
                                    std::nullopt};
    }
    auto& zoom = *wheel_layout_;
    UINT dpi = ::GetDpiForWindow(layer_);
    if (dpi == 0) dpi = USER_DEFAULT_SCREEN_DPI;
    zoom.precise = detail::ZoomTile(zoom.precise, zoom.start, hit->local, delta,
                                    geometry_.canvas, dpi);
    const RECT rect = detail::RoundTile(zoom.precise, geometry_.canvas);
    if (!SameRect(rect, zoom.rounded)) {
        zoom.rounded = rect;
        layouts_[zoom.index] = LayoutUpdate{rect, false};
        zoom.finish_at = ::GetTickCount64() + kWheelSettleMilliseconds;
        Wake();
    }
    return true;
}

void PointerRouter::Impl::FinishWheelLayout() {
    if (!wheel_layout_ || wheel_layout_->finish_at == 0) return;
    auto& zoom = *wheel_layout_;
    layouts_[zoom.index] = LayoutUpdate{zoom.rounded, true};
    zoom.finish_at = 0;
}

bool PointerRouter::Impl::TargetAlive() const {
    DWORD pid = 0;
    return target_thread_ != 0 && ::GetWindowThreadProcessId(target_, &pid) == target_thread_ &&
           pid == target_pid_;
}

bool PointerRouter::Impl::MainBlockedByPopup() const {
    return popup_.window != nullptr || ActivePopup(target_) != nullptr;
}

bool PointerRouter::Impl::PopupAvailable() const {
    const HWND window = popup_.window;
    DWORD pid = 0;
    if (!popup_.thread || ::GetWindowThreadProcessId(window, &pid) != popup_.thread ||
        popup_.pid != pid || window == layer_ || window == target_ ||
        ::GetWindow(window, GW_OWNER) != target_ || ::GetAncestor(window, GA_ROOT) != window ||
        !::IsWindowVisible(window) || !::IsWindowEnabled(window) || ::IsIconic(window) ||
        ActivePopup(target_) != window || ::GetForegroundWindow() == window) return false;
    const LONG_PTR style = ::GetWindowLongPtrW(window, GWL_STYLE);
    if ((style & (WS_POPUP | WS_CHILD)) != WS_POPUP) return false;
    wchar_t name[96]{};
    const int length = ::GetClassNameW(window, name, static_cast<int>(std::size(name)));
    if (!length || !policy_.popup_class || !policy_.popup_class({name, static_cast<std::size_t>(length)})) return false;
    DWORD cloaked = 0;
    return FAILED(::DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) ||
           cloaked == 0;
}

bool PointerRouter::Impl::CanRoute(GameSurface surface) const {
    if (!TargetAlive() || ::GetForegroundWindow() == target_) return false;
    if (surface == GameSurface::Popup) return PopupAvailable();
    if (alignment_.enabled() && (alignment_.recovering() || ::IsHungAppWindow(target_))) return false;
    return !MainBlockedByPopup() && ::IsWindowEnabled(target_);
}

GameSurface PointerRouter::Impl::Surface() const {
    return popup_.window ? GameSurface::Popup : GameSurface::Main;
}

HWND PointerRouter::Impl::SurfaceWindow(GameSurface surface) const {
    return surface == GameSurface::Popup ? popup_.window : target_;
}

const std::vector<RECT>& PointerRouter::Impl::SurfaceDrawn(GameSurface surface) const {
    return surface == GameSurface::Popup ? popup_.drawn : geometry_.drawn;
}

SIZE PointerRouter::Impl::SurfaceSize(GameSurface surface) const {
    return surface == GameSurface::Popup ? popup_.source : geometry_.source;
}

void PointerRouter::Impl::Status(MouseRoute route) const {
    if (layer_) (void)::SetPropW(layer_, detail::kMouseRouteProperty,
                                reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(route)));
}

MouseRoute PointerRouter::Impl::ReadyStatus() const {
    if (!visible_) return MouseRoute::Off;
    if (editing_) return MouseRoute::Layout;
    if (!passthrough_) return MouseRoute::Disabled;
    if (popup_.window) {
        return std::any_of(popup_.drawn.begin(), popup_.drawn.end(), [](RECT rect) {
            return Positive(rect);
        }) && CanRoute(GameSurface::Popup) ? MouseRoute::PopupReady : MouseRoute::PopupUnavailable;
    }
    if (MainBlockedByPopup()) return MouseRoute::PopupUnavailable;
    if (alignment_.enabled()) {
        return cursor_watch_.confirmed ? MouseRoute::CursorHovering : MouseRoute::ReadyAligned;
    }
    return session_.notifies_focus() ? MouseRoute::ReadyUnity : MouseRoute::Ready;
}

void PointerRouter::Impl::Hover(POINT screen) {
    if (!visible_ || !passthrough_ || editing_ || layout_ || game_ || held_ || consumed_) return;
    const GameSurface surface = Surface();
    const auto& drawn = SurfaceDrawn(surface);
    const auto hit = HitTest(screen, drawn);
    if (!hit || !CanRoute(surface)) return;
    const auto source = detail::ReadSourceMapping(SurfaceWindow(surface), SurfaceSize(surface));
    if (!source) return;
    const auto point = detail::MapPoint(hit->local, drawn[hit->index], *source, false);
    // Popups and ordinary Unity windows use passive messages only.
    if (point && (surface == GameSurface::Popup || !alignment_.busy())) {
        (void)Post(surface, WM_MOUSEMOVE, 0, point->client);
    }
}

std::optional<POINT> PointerRouter::Impl::CursorSample(int64_t frame_stamp, uint64_t* motion) {
    const std::lock_guard state(state_);
    if (motion) *motion = cursor_watch_.motion;
    return ActiveCursor(frame_stamp);
}

std::optional<POINT> PointerRouter::Impl::ActiveCursor(int64_t frame_stamp) const {
    if (!CanWatchCursor() || layout_) return std::nullopt;
    if (game_ && !game_->cancelled && game_->surface == GameSurface::Main)
        return game_->last.frame;
    if (cursor_watch_.confirmed) return cursor_watch_.samples.At(frame_stamp);
    return std::nullopt;
}

ULONGLONG PointerRouter::Impl::CursorHoverStart() {
    const std::lock_guard state(state_);
    if (!policy_.cursor_appears_on_hover || !CanWatchCursor() || !cursor_watch_.active ||
        game_ || layout_ || held_ || consumed_ || boss_held_) return 0;
    return cursor_watch_.started;
}

void PointerRouter::Impl::ReportCursorPicture(bool seen) {
    const std::lock_guard state(state_);
    const auto now = ::GetTickCount64();
    const bool previous = cursor_visibility_.Visible(now);
    cursor_visibility_.Observe(seen && CanWatchCursor() && !layout_, now);
    if (previous != cursor_visibility_.Visible(now)) Wake();
}

bool PointerRouter::Impl::CanWatchCursor() const {
    return visible_ && passthrough_ && !stopping_ && !editing_ && !popup_.window &&
           alignment_.enabled() && policy_.hover;
}

void PointerRouter::Impl::ScheduleCursor(bool immediate) {
    if (!CanWatchCursor()) return;
    if (!immediate && cursor_watch_.armed && cursor_watch_.awaiting_move) return;
    const auto due = immediate ? 0ULL : cursor_watch_.next_sample;
    if (!cursor_watch_.armed || due < cursor_watch_.due) {
        cursor_watch_.armed = true;
        cursor_watch_.due = due;
        Wake();
    }
}

void PointerRouter::Impl::EndCursorHover() {
    if (!cursor_watch_.active) return;
    cursor_watch_.active = cursor_watch_.confirmed = cursor_watch_.awaiting_move = false;
    cursor_watch_.samples = {};
    cursor_watch_.last_move.reset();
    const bool alive = TargetAlive();
    if (alive && ::GetForegroundWindow() != target_) {
        (void)::PostMessageW(target_, WM_MOUSELEAVE, 0, 0);
    }
    alignment_.EndHover(alive);
    if (!ShouldKeepActive() && held_keys_.empty()) session_.End(alive);
    Status(ReadyStatus());
    Wake();
}

void PointerRouter::Impl::RefreshCursor(ULONGLONG now) {
    auto& watch = cursor_watch_;
    if (!watch.armed || !CanWatchCursor()) {
        EndCursorHover();
        watch = {};
        return;
    }
    watch.due = now + kCursorCoveredMs;
    // Count the asynchronous positioning time as part of the sample period.
    // An acknowledgment should never add another full period of latency.
    if (!watch.awaiting_move) watch.next_sample = now + kCursorSampleMs;
    POINT at{};
#if WLP_POINTER_QA
    at = fixture_cursor_;
    const bool free = !fixture_modifiers_ && !held_;
#else
    const bool free = !Modifiers() && !PressedButtons() && ::GetCursorPos(&at);
#endif
    if (!free || layout_ || consumed_ || boss_held_ ||
        (wheel_layout_ && wheel_layout_->finish_at) || !::IsWindowVisible(layer_)) {
        EndCursorHover();
        watch.due = now + kCursorCheckMs;
        return;
    }
    // Check exposure again even if no mouse event arrived. An application,
    // a desktop icon or another hosted game may have moved over this point.
    const auto hit = HitTest(at, geometry_.drawn);
    DWORD cloaked = 0;
    if (!hit || !CanRoute(GameSurface::Main) || !detail::InvisibleCapture(target_) ||
        (SUCCEEDED(::DwmGetWindowAttribute(target_, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
         cloaked != 0)) {
        EndCursorHover();
        return;
    }
    const auto source = detail::ReadSourceMapping(target_, geometry_.source);
    if (!source) {
        EndCursorHover();
        return;
    }
    const auto point = detail::MapPoint(hit->local, geometry_.drawn[hit->index], *source, false);
    if (!point || !detail::PackPoint(point->client)) {
        EndCursorHover();
        return;
    }
    if (!watch.active) {
        if (!session_.Begin()) return;
        watch.started = now;
        watch.active = true;
    }
    watch.picture = detail::VisiblePart(geometry_.drawn[hit->index], geometry_.canvas);
    ::OffsetRect(&watch.picture, hit->origin.x, hit->origin.y);
    watch.inside = true;
    POINT frame = point->frame;
    const auto step = alignment_.TrackHover(now, at, point->client, ::GetForegroundWindow(), frame);
    watch.awaiting_move = step == detail::AlignmentStep::Waiting;
    if (watch.awaiting_move) {
        watch.due = now + kCursorAckMs;
    } else if (step == detail::AlignmentStep::Move || step == detail::AlignmentStep::Idle) {
        if (step == detail::AlignmentStep::Move || !watch.confirmed)
            watch.samples.Record(frame, detail::CursorTimeline::Stamp());
        if (!watch.confirmed) {
            watch.confirmed = true;
            Status(MouseRoute::CursorHovering);
        }
        watch.due = step == detail::AlignmentStep::Move ? watch.next_sample : now + kCursorCheckMs;
    } else {
        EndCursorHover();
        // The platform overlay may have appeared between the exposure
        // check and the final position check on the Unity window.
        if (MainBlockedByPopup()) {
            Status(MouseRoute::PopupUnavailable);
            return;
        }
        // Recovery re-samples the live cursor, including a stationary one.
        // Other refusals still require a new physical event.
        watch.armed = alignment_.recovering();
        Status(MouseRoute::AlignmentRejected);
    }
}

void PointerRouter::Impl::PumpAligned(ULONGLONG now) {
    // A popup blocks new input to its owner, but must not block confirmation
    // of the owner's outstanding return to its transparent parking position.
    if (!alignment_.pending()) {
        const bool recovering = alignment_.recovering();
        (void)alignment_.Pump(now, {}, ::GetForegroundWindow());
        if (recovering && !alignment_.recovering() && CanWatchCursor() && !game_) {
            Status(ReadyStatus());
            ScheduleCursor(true);
        }
        return;
    }
    POINT cursor{};
#if WLP_POINTER_QA
    cursor = fixture_cursor_;
    const bool have_position = true;
#else
    const bool have_position = ::GetCursorPos(&cursor);
#endif
    const bool popup = MainBlockedByPopup();
    if (!TargetAlive() || !have_position || popup) {
        CancelGame();
        Status(popup ? MouseRoute::PopupUnavailable : MouseRoute::AlignmentRejected);
        return;
    }
    const auto step = alignment_.Pump(now, cursor, ::GetForegroundWindow());
    using detail::AlignmentStep;
    switch (step) {
    case AlignmentStep::Rejected:
        CancelGame();
        session_.End(TargetAlive());
        Status(MouseRoute::AlignmentRejected);
        break;
    case AlignmentStep::Press:
        Status(MouseRoute::AlignedPressQueued);
        break;
    case AlignmentStep::Release:
        if (!game_ && !alignment_.pending()) {
            session_.Released(now);
            ScheduleCursor(true);
        }
        Status(MouseRoute::AlignedReleaseQueued);
        break;
    case AlignmentStep::Wheel:
        if (!game_ && !alignment_.pending()) {
            session_.Released(now);
            ScheduleCursor(true);
        }
        break;
    default: break;
    }
}

namespace {

bool PostMouse(HWND window, UINT message, WPARAM wparam, POINT point) {
    const auto packed = detail::PackPoint(point);
    if (!packed) {
        ::SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    const auto awareness = ::GetWindowDpiAwarenessContext(window);
    if (!awareness) {
        ::SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    // USER32 virtualizes mouse lParams when sender and receiver DPI contexts
    // differ. The point we packed is already expressed in the recipient units.
    DWORD error = ERROR_SUCCESS;
    {
        const detail::DpiContext dpi(awareness);
        if (!dpi) {
            ::SetLastError(ERROR_INVALID_PARAMETER);
            return false;
        }
        if (::PostMessageW(window, message, wparam, *packed)) return true;
        error = ::GetLastError();
    }
    ::SetLastError(error);
    return false;
}

}  // namespace

bool PointerRouter::Impl::Post(GameSurface surface, UINT message, WPARAM wparam, POINT point) {
    if (!CanRoute(surface)) {
        ::SetLastError(ERROR_INVALID_WINDOW_HANDLE);
        return false;
    }
    if (surface == GameSurface::Main && alignment_.enabled() &&
        (message != WM_MOUSEMOVE || game_ || (wparam & kGameButtons))) {
        if (!alignment_.Enqueue(message, wparam, point, ::GetTickCount64())) return false;
        // The input session and current origin now belong to the gesture.
        // Re-evaluate hover after its last queued packet is delivered.
        cursor_watch_ = {};
        Wake();
        return true;
    }
    return PostMouse(SurfaceWindow(surface), message, wparam, point);
}

std::optional<detail::MessagePoint> PointerRouter::Impl::CapturedPoint(POINT screen, bool captured) const {
    if (!game_) return std::nullopt;
    const POINT local{screen.x - game_->hit.origin.x, screen.y - game_->hit.origin.y};
    if (game_->surface == GameSurface::Popup) {
        const auto source = detail::ReadSourceMapping(popup_.window, popup_.source);
        if (!source) return std::nullopt;
        return detail::MapPoint(local, game_->drawn, *source, captured);
    }
    return detail::MapPoint(local, game_->drawn, game_->source, captured);
}

bool PointerRouter::Impl::GameDown(const Button& button, POINT screen, UINT modifiers) {
    const GameSurface surface = Surface();
    const bool popup = surface == GameSurface::Popup;
    const bool aligned = !popup && alignment_.enabled();
    const auto& rectangles = SurfaceDrawn(surface);
    const auto hit = HitTest(screen, rectangles);
    if (!hit) return false;
    if (!CanRoute(surface)) {
        if (game_) CancelGame();
        Status(popup || MainBlockedByPopup() ? MouseRoute::PopupUnavailable : MouseRoute::TargetBusy);
        return false;
    }
    const WPARAM keys = MessageModifiers(modifiers);
    if (game_) {
        if (hit->index != game_->hit.index) return false;
        const auto point = CapturedPoint(screen, false);
        if (!point || (!SamePoint(point->client, game_->last.client) &&
                       !Post(surface, WM_MOUSEMOVE, game_->buttons | keys, point->client))) return false;
        if (!Post(surface, button.down, game_->buttons | button.mask | keys, point->client)) return false;
        game_->buttons |= button.mask;
        game_->last = *point;
        game_->modifiers = keys;
        return true;
    }

    const RECT drawn = rectangles[hit->index];
    const auto source = detail::ReadSourceMapping(SurfaceWindow(surface), SurfaceSize(surface));
    if (!source) {
        Status(MouseRoute::FrameMismatch);
        return false;
    }
    const auto point = detail::MapPoint(hit->local, drawn, *source, false);
    if (!point || !detail::PackPoint(point->client)) {
        Status(MouseRoute::OutsideClient);
        return false;
    }
    if (!popup && !session_.Begin()) {
        Status(MouseRoute::TargetBusy);
        return false;
    }
    // A target can use mouse moves to update its hit state before reading a
    // click. Synchronize the local position only when a real click was routed.
    if ((!aligned && !Post(surface, WM_MOUSEMOVE, keys, point->client)) ||
        !Post(surface, button.down, button.mask | keys, point->client)) {
        if (!popup) {
            alignment_.Cancel(TargetAlive());
            session_.End(TargetAlive());
        }
        Status(MouseRoute::QueueRejected);
        return false;
    }
    Status(popup ? MouseRoute::PopupPressQueued :
           aligned ? MouseRoute::Aligning : MouseRoute::PressQueued);
    game_ = GameGesture{surface, *hit, drawn, *source, *point, button.mask, keys};
    return true;
}

void PointerRouter::Impl::GameMove(POINT screen, UINT modifiers) {
    const GameSurface surface = game_->surface;
    if (!CanRoute(surface)) {
        CancelGame();
        return;
    }
    const auto point = CapturedPoint(screen, true);
    if (!point && surface == GameSurface::Popup) {
        CancelGame();
        return;
    }
    const WPARAM keys = MessageModifiers(modifiers);
    if (point && SamePoint(point->client, game_->last.client) && keys == game_->modifiers) return;
    if (point && Post(surface, WM_MOUSEMOVE, game_->buttons | keys, point->client)) {
        game_->last = *point;
        game_->modifiers = keys;
    }
}

void PointerRouter::Impl::GameUp(const Button& button, POINT screen, UINT modifiers) {
    const GameSurface surface = game_->surface;
    auto point = CapturedPoint(screen, true);
    if (!point && surface == GameSurface::Popup) {
        CancelGame();
        return;
    }
    if (!point || !detail::PackPoint(point->client)) {
        point = game_->last;
    }
    game_->modifiers = MessageModifiers(modifiers);
    if (!SamePoint(point->client, game_->last.client)) {
        (void)Post(surface, WM_MOUSEMOVE, game_->buttons | game_->modifiers, point->client);
        game_->last = *point;
    }
    const WPARAM remaining = game_->buttons & ~button.mask;
    if (!Post(surface, button.up, remaining | game_->modifiers, point->client)) {
        CancelGame();
        return;
    }
    game_->buttons = remaining;
    if (!remaining) {
        game_.reset();
        if (surface == GameSurface::Popup) Status(MouseRoute::PopupReleaseQueued);
        else if (!alignment_.enabled()) {
            session_.Released(::GetTickCount64());
            Status(MouseRoute::ReleaseQueued);
        }
        Wake();
    }
}

bool PointerRouter::Impl::GameWheel(UINT message, POINT screen, DWORD data, UINT modifiers) {
    if (game_ && game_->cancelled) return false;
    const GameSurface surface = Surface();
    const bool popup = surface == GameSurface::Popup;
    const bool aligned = !popup && alignment_.enabled();
    const auto& drawn = SurfaceDrawn(surface);
    const auto hit = HitTest(screen, drawn);
    if (!hit || (game_ && game_->hit.index != hit->index)) return false;
    if (!CanRoute(surface)) {
        if (game_) CancelGame();
        return false;
    }
    std::optional<detail::MessagePoint> point;
    WPARAM keys = MessageModifiers(modifiers);
    if (game_) {
        point = CapturedPoint(screen, false);
        keys |= game_->buttons;
    } else if (const auto source = detail::ReadSourceMapping(SurfaceWindow(surface), SurfaceSize(surface))) {
        point = detail::MapPoint(hit->local, drawn[hit->index], *source, false);
    }
    if (!point || HIWORD(data) == 0) return false;
    if (!game_ && !popup && !session_.Begin()) return false;
    const bool queued = Post(surface, message, MAKEWPARAM(static_cast<WORD>(keys), HIWORD(data)),
                             aligned ? point->client : point->screen);
    if (!game_ && !popup && session_.notifies_focus() && (!queued || !aligned)) {
        session_.Released(::GetTickCount64());
        Wake();
    }
    return queued;
}

void PointerRouter::Impl::CancelGame() {
    if (cursor_watch_.active) {
        EndCursorHover();
        return;
    }
    // Parking and popup input may overlap. A captured popup has its own
    // cancellation path and must still receive its matching release.
    if (game_ ? game_->surface == GameSurface::Main && alignment_.enabled() : alignment_.busy()) {
        alignment_.Cancel(TargetAlive());
        game_.reset();
        if (!ShouldKeepActive() && held_keys_.empty()) session_.End(TargetAlive());
        Status(MouseRoute::Cancelled);
        Wake();
        return;
    }
    if (!game_) return;
    const GameSurface surface = game_->surface;
    const bool popup = surface == GameSurface::Popup;
    if (!game_->cancelled) {
        Status(MouseRoute::Cancelled);
        if (!popup) session_.Released(::GetTickCount64());
        Wake();
    }
    if (popup ? !CanRoute(surface) : !TargetAlive()) {
        game_.reset();
        return;
    }
    const bool wake_for_retry = !std::exchange(game_->cancelled, true);
    // A popup press that was already delivered must end without clicking a
    // control when the drawing changes during the physical hold.
    const POINT release = popup ? POINT{-1, -1} : game_->last.client;
    for (const Button& button : kButtons) {
        if ((game_->buttons & button.mask) == 0) continue;
        const WPARAM remaining = game_->buttons & ~button.mask;
        const WPARAM keys = remaining | game_->modifiers;
        const bool queued = popup ? Post(surface, button.up, keys, release)
                                  : PostMouse(target_, button.up, keys, release);
        if (!queued) {
            if (::GetLastError() == ERROR_NOT_ENOUGH_QUOTA) {
                if (wake_for_retry) Wake();
                return;
            }
            game_.reset();
            return;
        }
        game_->buttons = remaining;
    }
    game_.reset();
}

void PointerRouter::Impl::ChangeSurface() {
    cursor_visibility_ = {};
    ++game_surface_revision_;
    ReleaseHeldKeys(TargetAlive());
    CancelGame();
    // A retry tied to the former drawing must never reach its replacement.
    game_.reset();
    session_.End(TargetAlive());
    hover_.reset();
    cursor_watch_ = {};
}

PointerRouter::PointerRouter() : impl_(std::make_unique<Impl>()) {}
PointerRouter::~PointerRouter() { impl_->Stop(); }

bool PointerRouter::Start(HWND layer, HWND target, DWORD target_pid, InputPolicy policy) {
    return impl_->Start(layer, target, target_pid, policy);
}
void PointerRouter::Stop() { impl_->Stop(); }
std::optional<POINT> PointerRouter::CursorSample(int64_t frame_stamp, uint64_t* motion) {
    return impl_->CursorSample(frame_stamp, motion);
}
ULONGLONG PointerRouter::CursorHoverStart() { return impl_->CursorHoverStart(); }
void PointerRouter::ReportCursorPicture(bool seen) { impl_->ReportCursorPicture(seen); }
void PointerRouter::SetMode(bool visible, bool passthrough, bool editing) {
    impl_->SetMode(visible, passthrough, editing);
}
void PointerRouter::SetKeyboardPassthrough(bool enabled) {
    impl_->SetKeyboardPassthrough(enabled);
}
void PointerRouter::SetReservedHotkeys(std::vector<ReservedHotkey> hotkeys) {
    impl_->SetReservedHotkeys(std::move(hotkeys));
}
void PointerRouter::SetCursorAlignment(bool enabled, POINT parking, SIZE physical_client, SIZE input) {
    impl_->SetCursorAlignment(enabled, parking, physical_client, input);
}
void PointerRouter::Publish(const std::vector<RECT>& tiles, const std::vector<RECT>& drawn,
                            SIZE canvas, SIZE source) {
    impl_->Publish(tiles, drawn, canvas, source);
}
void PointerRouter::SetPopup(HWND popup, DWORD pid, SIZE source, const std::vector<RECT>& drawn) {
    impl_->SetPopup(popup, pid, source, drawn);
}
bool PointerRouter::TakeLayout(std::size_t* index, RECT* rect, bool* finished) {
    return impl_->TakeLayout(index, rect, finished);
}
void PointerRouter::SetBossHotkey(UINT virtual_key, UINT modifiers) {
    impl_->SetBossHotkey(virtual_key, modifiers);
}
bool PointerRouter::TakeBossHotkey() { return impl_->TakeBossHotkey(); }

#if WLP_POINTER_QA
bool PointerRouter::DispatchForTest(UINT message, POINT screen, DWORD mouse_data, bool alt) {
    return impl_->DispatchForTest(message, MSLLHOOKSTRUCT{screen, mouse_data, 0, 0, 0}, alt ? MOD_ALT : 0U);
}
bool PointerRouter::DispatchInputForTest(UINT message, const MSLLHOOKSTRUCT& event, UINT modifiers) {
    return impl_->DispatchForTest(message, event, modifiers);
}
bool PointerRouter::DispatchThroughForTest(PointerRouter& next, UINT message, POINT screen,
                                           DWORD mouse_data, bool alt) {
    return impl_->DispatchForTest(message, MSLLHOOKSTRUCT{screen, mouse_data, 0, 0, 0},
                                  alt ? MOD_ALT : 0U, next.impl_.get());
}
bool PointerRouter::DispatchKeyForTest(UINT message, const KBDLLHOOKSTRUCT& event, UINT modifiers,
                                       POINT cursor) {
    return impl_->DispatchKeyForTest(message, event, modifiers, cursor);
}
bool PointerRouter::DispatchKeyThroughForTest(PointerRouter& next, UINT message,
                                              const KBDLLHOOKSTRUCT& event, UINT modifiers,
                                              POINT cursor) {
    return impl_->DispatchKeyForTest(message, event, modifiers, cursor, next.impl_.get());
}
#endif

}  // namespace wlp::interaction
