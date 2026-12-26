#pragma once

#include "desktop_hit_test.h"
#include "presentation.h"

#include <windowsx.h>

namespace wlp::interaction::detail {

// A live cursor policy belongs to one game, not one hover. Only fresh
// frames can maintain it. A stalled capture always releases the OS arrow.
class CursorVisibility {
public:
    void Observe(bool drawn, ULONGLONG now) { visible_until_ = drawn ? now + 200 : 0; }
    bool Visible(ULONGLONG now) const { return now < visible_until_; }

private:
    ULONGLONG visible_until_ = 0;
};

// A wallpaper behind Explorer does not own WM_SETCURSOR. While a verified
// software pointer is tracking, lend just its local hit area a cursor owner.
// This window has no pixels, never activates and stays immediately above the
// desktop, below all application windows. It does not forward input.
class GameCursor final {
public:
    GameCursor(HWND layer, DesktopHitTest& desktop) : layer_(layer), desktop_(desktop) {}
    GameCursor(const GameCursor&) = delete;
    GameCursor& operator=(const GameCursor&) = delete;

    ~GameCursor() {
        Clear();
        if (window_) {
            ::RemovePropW(window_, kHoverSurface);
            if (::GetPropW(layer_, kHoverSurface) == window_) ::RemovePropW(layer_, kHoverSurface);
            ::DestroyWindow(window_);
        }
    }

    void Sync(bool drawn, bool tracking = false) {
        if (!drawn || CursorModifier() || NativePointerBusy()) {
            Clear();
            return;
        }
        // A pinned client owns WM_SETCURSOR. Have its answer ready before
        // the first move arrives, even if Unity hasn't acknowledged it yet.
        // Only Windows can select this cursor, inside this HWND's region.
        if (const auto floating = FloatingSurface(layer_)) {
            ArmPinned(floating, tracking);
            return;
        }
        POINT at{};
        if (!tracking || !::GetCursorPos(&at) || !desktop_.Exposed(at)) {
            Clear();
            return;
        }
        PresentDesktop(at);
    }

#if WLP_POINTER_QA
    // Isolated desktops have no physical pointer. Tests pass their own point
    // after the same visibility checks, without moving the user's pointer.
    void PresentFixture(POINT at) {
        if (!desktop_.Exposed(at)) Clear();
        else if (const auto floating = FloatingSurface(layer_)) ArmPinned(floating, true);
        else PresentDesktop(at);
    }
#endif

private:
    bool Owns(POINT at) const {
        // The OS has already tested all top-level windows above this one.
        return shown_ && !CursorModifier() && !NativePointerBusy() && !FloatingSurface(layer_) &&
               desktop_.Classify(at, false) == LayerExposure::Exposed;
    }

    static LRESULT CALLBACK Proc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
        if (msg == WM_NCCREATE) {
            const auto create = reinterpret_cast<const CREATESTRUCTW*>(lp);
            ::SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
        }
        auto* self = reinterpret_cast<GameCursor*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (msg) {
        case WM_NCHITTEST:
            return self && self->Owns({GET_X_LPARAM(lp), GET_Y_LPARAM(lp)}) ? HTCLIENT : HTTRANSPARENT;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_SETCURSOR: {
            POINT at{};
            if (self && LOWORD(lp) == HTCLIENT && ::GetCursorPos(&at) && self->Owns(at)) {
                ::SetCursor(nullptr);
                return TRUE;
            }
            return FALSE;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            ::ValidateRect(window, nullptr);
            return 0;
        case WM_CLOSE:
            if (self) self->Clear();
            return 0;
        }
        return ::DefWindowProcW(window, msg, wp, lp);
    }

    bool Create() {
        if (window_) return true;
        const auto instance = ::GetModuleHandleW(nullptr);
        WNDCLASSEXW cls{};
        cls.cbSize = sizeof(cls);
        cls.hInstance = instance;
        cls.lpszClassName = kHoverClass;
        cls.lpfnWndProc = Proc;
        if (!::RegisterClassExW(&cls) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        const auto handle = ::CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            kHoverClass, L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, this);
        if (!handle) return false;
        if (!::SetPropW(handle, kHoverSurface, layer_) || !::SetPropW(layer_, kHoverSurface, handle)) {
            ::DestroyWindow(handle);
            return false;
        }
        window_ = handle;
        return true;
    }

    void Clear() {
        if (shown_) {
            shown_ = false;
            if (!::GetCursor()) ::SetCursor(::LoadCursorW(nullptr, IDC_ARROW));
            ::ShowWindow(window_, SW_HIDE);
        }
        if (pinned_) {
            if (FloatingSurface(layer_) == pinned_) {
                ::RemovePropW(pinned_, kGameCursor);
                ::PostMessageW(pinned_, kRefreshGameCursor, 0, 0);
            }
            pinned_ = nullptr;
        }
    }

    void ArmPinned(HWND floating, bool tracking) {
        const bool changed = pinned_ != floating;
        if (changed) {
            Clear();
            if (!::SetPropW(floating, kGameCursor, reinterpret_cast<HANDLE>(1))) return;
            pinned_ = floating;
        }
        // On re-entry Windows can still have the other window's cursor.
        // Refresh once on the owning thread. It verifies the live hit first.
        if (changed || (tracking && !tracking_))
            ::PostMessageW(floating, kRefreshGameCursor, 0, 0);
        tracking_ = tracking;
    }

    void PresentDesktop(POINT at) {
        if (pinned_) Clear();
        if (shown_ && ::PtInRect(&inner_, at)) return;
        const HWND root = ::GetAncestor(layer_, GA_ROOT);
        if (!root || !::IsWindowVisible(root) || !Create()) {
            Clear();
            return;
        }
        const HWND above = ::GetWindow(root, GW_HWNDPREV);
        // Never cross an ordinary window or promote this surface into the
        // topmost band. If no safe position exists, preserve the OS pointer.
        if (above && above != window_ && (::GetWindowLongPtrW(above, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
            Clear();
            return;
        }
        constexpr int radius = 128, padding = 48;
        RECT client{}, patch{at.x - radius, at.y - radius, at.x + radius, at.y + radius};
        if (!::GetWindowRect(layer_, &client) || !::IntersectRect(&patch, &patch, &client)) {
            Clear();
            return;
        }
        inner_ = {at.x - padding, at.y - padding, at.x + padding, at.y + padding};
        shown_ = true;
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOOWNERZORDER;
        if (above == window_) flags |= SWP_NOZORDER;
        if (!::SetWindowPos(window_, above, patch.left, patch.top, patch.right - patch.left,
                patch.bottom - patch.top, flags) || (::GetWindowLongPtrW(window_, GWL_EXSTYLE) & WS_EX_TOPMOST)) {
            Clear();
            return;
        }
#if !WLP_POINTER_QA
        // A stationary pointer may acquire the patch without a new move.
        if (::WindowFromPoint(at) == window_ && Owns(at)) ::SetCursor(nullptr);
#endif
    }

    const HWND layer_;
    DesktopHitTest& desktop_;
    HWND window_ = nullptr;
    HWND pinned_ = nullptr;
    RECT inner_{};
    bool shown_ = false, tracking_ = false;
};

}  // namespace wlp::interaction::detail
