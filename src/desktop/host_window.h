// The wallpaper host window: a WS_CHILD HWND owned by this process that is
// parented to Progman (never WS_POPUP, never top-level).
//
// Creation order matters: WS_EX_NOREDIRECTIONBITMAP must be present at
// CreateWindowEx time (post-creation style changes do not take effect for the
// redirection surface), and the window is created as a child before SetParent.
#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "common/error.h"

namespace wlp::desktop {

struct HostWindowDesc {
  RECT bounds_screen_px{};  // physical pixels, virtual-screen coordinates
  std::wstring title = L"Galatea desktop host";
};

class HostWindow {
 public:
  HostWindow();
  ~HostWindow();

  HostWindow(const HostWindow&) = delete;
  HostWindow& operator=(const HostWindow&) = delete;
  HostWindow(HostWindow&&) = delete;
  HostWindow& operator=(HostWindow&&) = delete;

  [[nodiscard]] Status Create(const HostWindowDesc& desc);
  [[nodiscard]] Status AttachToDesktop(HWND progman, HWND insert_below);
  [[nodiscard]] Status DetachFromDesktop();

  // Sets bounds in screen physical pixels (converted to parent-client coords).
  [[nodiscard]] Status SetBoundsScreenPx(const RECT& bounds_screen_px);

  // Window region = union of tile rects (window-client physical pixels).
  // Pass an empty list to reset the region to the full window. Call this only
  // on layout changes, never per frame (DWM re-composition cost).
  [[nodiscard]] Status SetTileRegionPx(const std::vector<RECT>& tiles_window_px);

  [[nodiscard]] Status ShowNoActivate();
  [[nodiscard]] Status HideWindow();

  // Invoked from WM_SIZE; the callback must not create/destroy windows.
  void SetSizeCallback(std::function<void(uint32_t, uint32_t)> callback);
  // Invoked from WM_DPICHANGED; the callback must not create/destroy windows.
  void SetDpiCallback(std::function<void(uint32_t)> callback);

  [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }
  [[nodiscard]] bool valid() const noexcept;
  [[nodiscard]] bool attached() const noexcept { return attached_; }
  [[nodiscard]] uint32_t width_px() const noexcept { return width_px_; }
  [[nodiscard]] uint32_t height_px() const noexcept { return height_px_; }

  void Destroy() noexcept;

  // Public so the window-class registration helper can reference it; not part
  // of the intended API surface.
  static LRESULT CALLBACK WndProcStatic(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

 private:
  LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);

  HWND hwnd_ = nullptr;
  bool attached_ = false;
  uint32_t width_px_ = 0;
  uint32_t height_px_ = 0;
  std::function<void(uint32_t, uint32_t)> size_callback_;
  std::function<void(uint32_t)> dpi_callback_;
};

}  // namespace wlp::desktop
