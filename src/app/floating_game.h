#pragma once

#include <windows.h>
#include <dcomp.h>
#include <wrl/client.h>

#include "app/panel_payload.h"
#include "desktop/compose_target.h"
#include "interaction/presentation.h"

namespace wlp::app {

// Topmost is a presentation mode of one session. Its original child remains
// under Progman for peer discovery, IPC, saved layout and coordinate mapping.
// Only the DComp root changes parent. No game window is moved above other apps.
class FloatingGame {
 public:
  FloatingGame() = default;
  FloatingGame(const FloatingGame&) = delete;
  FloatingGame& operator=(const FloatingGame&) = delete;
  ~FloatingGame() { Reset(); }

  bool requested() const { return requested_; }
  HWND window() const { return window_; }
  bool device_lost() const { return device_lost_; }
  void ClearDeviceLost() { device_lost_ = false; }

  bool Raise() const {
    if (!window_ || !::IsWindowVisible(window_)) return false;
    // The active panel is temporarily topmost while the user arranges games.
    // Keep its controls reachable when lifting a picture above its peers.
    const HWND active = ::GetForegroundWindow();
    const bool panel =
        panel_payload_detail::IsPanel(active) && (::GetWindowLongPtrW(active, GWL_EXSTYLE) & WS_EX_TOPMOST);
    return ::SetWindowPos(window_, panel ? active : HWND_TOPMOST, 0, 0, 0, 0,
                          SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER) != FALSE;
  }

  void Request(HWND layer, bool pin) {
    if (!pin) {
      Reset();
      return;
    }
    requested_ = true;
    BindLayer(layer);
  }

  // Temporary native mode, boss mode and display changes must hide the
  // floating view synchronously, before the next capture or composition tick.
  void Suspend() {
    using namespace interaction::detail;
    if (window_ && layer_ && ::GetPropW(layer_, kFloatSurface) == window_)
      ::RemovePropW(layer_, kFloatSurface);
    if (window_) ::ShowWindow(window_, SW_HIDE);
    if (moved_) {
      if (target_) (void)target_->SetRoot(nullptr);
      if (desktop_) (void)desktop_->SetRoot(visual_.Get());
      if (device_) {
        const HRESULT hr = device_->Commit();
        if (desktop::IsDeviceLostHresult(hr)) device_lost_ = true;
      }
      moved_ = false;
    }
    target_.Reset();
    desktop_.Reset();
    visual_.Reset();
    device_.Reset();
    if (window_) {
      ::RemovePropW(window_, kFloatOrigin);
      ::DestroyWindow(window_);
      window_ = nullptr;
    }
  }

  void Reset() {
    Suspend();
    if (layer_) ::RemovePropW(layer_, interaction::detail::kPinRequested);
    layer_ = nullptr;
    requested_ = false;
  }

  bool Present(HWND layer, desktop::ComposeTarget& canvas, bool reposition) {
    if (!requested_) return true;
    BindLayer(layer);
    if (window_ && (!::IsWindow(window_) || !::IsWindowVisible(window_))) {
      Reset();
      return true;
    }
    if (window_ && !reposition) return true;
    const auto result = window_ ? Shape() : Open(canvas);
    if (!result) Reset();
    return result;
  }

 private:
  void BindLayer(HWND layer) {
    if (layer_ == layer) return;
    if (layer_) {
      Suspend();
      ::RemovePropW(layer_, interaction::detail::kPinRequested);
    }
    layer_ = layer;
    if (layer_) ::SetPropW(layer_, interaction::detail::kPinRequested, reinterpret_cast<HANDLE>(1));
  }

  static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    switch (message) {
      case WM_NCHITTEST:
        return HTCLIENT;
      case interaction::detail::kRefreshGameCursor: {
        POINT at{};
        if (!::GetCursorPos(&at) || ::WindowFromPoint(at) != hwnd) return 0;
        [[fallthrough]];
      }
      case WM_SETCURSOR:
        ::SetCursor(::GetPropW(hwnd, interaction::detail::kGameCursor) &&
                            !interaction::detail::CursorModifier()
                        ? nullptr
                        : ::LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
      case WM_MOUSEACTIVATE:
        return MA_NOACTIVATEANDEAT;
      case WM_ERASEBKGND:
        return 1;
      case WM_PAINT:
        ::ValidateRect(hwnd, nullptr);
        return 0;
      case WM_CLOSE:
        ::ShowWindow(hwnd, SW_HIDE);
        return 0;
    }
    return ::DefWindowProcW(hwnd, message, wp, lp);
  }

  bool Shape() const {
    RECT bounds{};
    if (!::GetWindowRect(layer_, &bounds) || ::IsRectEmpty(&bounds)) return false;
    const HRGN region = ::CreateRectRgn(0, 0, 0, 0);
    if (!region) return false;
    const int kind = ::GetWindowRgn(layer_, region);
    // Never create a full-screen input surface if the presented tile union
    // cannot be read. Keep the floating image and hit bounds identical.
    if ((kind != SIMPLEREGION && kind != COMPLEXREGION) ||
        !::SetWindowPos(window_, nullptr, bounds.left, bounds.top, bounds.right - bounds.left,
                        bounds.bottom - bounds.top, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) ||
        !::SetWindowRgn(window_, region, FALSE)) {
      ::DeleteObject(region);
      return false;
    }
    return true;
  }

  bool Open(desktop::ComposeTarget& canvas) {
    using namespace interaction::detail;
    const HINSTANCE instance = ::GetModuleHandleW(nullptr);
    WNDCLASSEXW cls{};
    cls.cbSize = sizeof(cls);
    cls.lpfnWndProc = WindowProc;
    cls.hInstance = instance;
    cls.lpszClassName = kFloatClass;
    cls.hCursor = nullptr;
    if (!::RegisterClassExW(&cls) && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    window_ = ::CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP, kFloatClass,
                                L"Galatea", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, instance, nullptr);
    if (!window_ || !Shape() || !::SetPropW(window_, kFloatOrigin, layer_)) return false;
    device_ = canvas.dcomp_device();
    desktop_ = canvas.dcomp_target();
    visual_ = canvas.root_visual();
    if (!device_ || !desktop_ || !visual_ || FAILED(device_->CreateTargetForHwnd(window_, FALSE, &target_)) ||
        FAILED(desktop_->SetRoot(nullptr)))
      return false;
    // The root can belong to only one visual tree at a time. Submit the
    // detach and attach in one commit, and put it back on every failure.
    moved_ = true;
    if (FAILED(target_->SetRoot(visual_.Get()))) return false;
    const HRESULT commit_hr = device_->Commit();
    if (FAILED(commit_hr)) {
      if (desktop::IsDeviceLostHresult(commit_hr)) device_lost_ = true;
      return false;
    }
    if (!::SetPropW(layer_, kFloatSurface, window_) ||
        !::SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_SHOWWINDOW))
      return false;
    return true;
  }

  HWND layer_ = nullptr;
  HWND window_ = nullptr;
  bool requested_ = false;
  bool moved_ = false;
  bool device_lost_ = false;
  Microsoft::WRL::ComPtr<IDCompositionDesktopDevice> device_;
  Microsoft::WRL::ComPtr<IDCompositionTarget> desktop_, target_;
  Microsoft::WRL::ComPtr<IDCompositionVisual2> visual_;
};

}  // namespace wlp::app
