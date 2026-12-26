#include "desktop/host_window.h"

#include <mutex>
#include <utility>

#include "common/log.h"
#include "common/win32_util.h"

namespace wlp::desktop {

namespace {

constexpr wchar_t kHostWindowClassName[] = L"WlpDesktopHostWindow";

std::once_flag g_register_class_once;
Status g_register_class_status = Status::Ok();

Status RegisterHostWindowClass() {
  std::call_once(g_register_class_once, []() {
    WNDCLASSEXW window_class{};
    window_class.cbSize = sizeof(window_class);
    window_class.style = 0;  // no CS_HREDRAW/CS_VREDRAW: content is DComp, not GDI
    window_class.lpfnWndProc = &HostWindow::WndProcStatic;
    window_class.hInstance = ::GetModuleHandleW(nullptr);
    window_class.hIcon = nullptr;
    window_class.hCursor = nullptr;
    window_class.hbrBackground = nullptr;
    window_class.lpszClassName = kHostWindowClassName;
    window_class.hIconSm = nullptr;
    const ATOM atom = ::RegisterClassExW(&window_class);
    if (atom == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
      g_register_class_status =
          Status(Error::FromLastError(L"RegisterClassExW(WlpDesktopHostWindow)"));
    }
  });
  return g_register_class_status;
}

}  // namespace

HostWindow::HostWindow() = default;

HostWindow::~HostWindow() { Destroy(); }

bool HostWindow::valid() const noexcept {
  return hwnd_ != nullptr && ::IsWindow(hwnd_) != FALSE;
}

Status HostWindow::Create(const HostWindowDesc& desc) {
  if (valid()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)),
                        L"HostWindow::Create", L"host window already exists"));
  }
  const Status class_status = RegisterHostWindowClass();
  if (!class_status.ok()) {
    return class_status;
  }
  // Windows rejects CreateWindowExW with WS_CHILD and a null parent
  // (ERROR_CANNOT_CREATE_TOP_LEVEL_CHILD_WINDOW / 0x57E). Create a hidden
  // top-level popup first, then AttachToDesktop() converts the style to
  // WS_CHILD immediately before SetParent(). WS_POPUP and WS_CHILD must never
  // be combined. WS_EX_NOREDIRECTIONBITMAP is required for per-pixel alpha with
  // DComp on a no-redirection Progman. WS_EX_NOACTIVATE/TOOLWINDOW keep it out
  // of the foreground/Alt-Tab logic.
  const DWORD style = WS_POPUP;
  const DWORD ex_style =
      WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
  ::SetLastError(ERROR_SUCCESS);
  HWND hwnd = ::CreateWindowExW(ex_style, kHostWindowClassName, desc.title.c_str(), style,
                                desc.bounds_screen_px.left, desc.bounds_screen_px.top,
                                desc.bounds_screen_px.right - desc.bounds_screen_px.left,
                                desc.bounds_screen_px.bottom - desc.bounds_screen_px.top,
                                nullptr, nullptr, ::GetModuleHandleW(nullptr), this);
  if (hwnd == nullptr) {
    return Status(Error::FromLastError(L"CreateWindowExW(WlpDesktopHostWindow)"));
  }
  hwnd_ = hwnd;
  width_px_ = static_cast<uint32_t>(desc.bounds_screen_px.right - desc.bounds_screen_px.left);
  height_px_ = static_cast<uint32_t>(desc.bounds_screen_px.bottom - desc.bounds_screen_px.top);
  LogDebug(L"HostWindow created: hwnd=0x{:X} style=0x{:08X} ex=0x{:08X} bounds={}x{}",
           reinterpret_cast<uintptr_t>(hwnd_), style, ex_style, width_px_, height_px_);
  return Status::Ok();
}

Status HostWindow::AttachToDesktop(HWND progman, HWND insert_below) {
  if (!valid()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"HostWindow::AttachToDesktop", L"host window is not valid"));
  }
  if (progman == nullptr || ::IsWindow(progman) == FALSE) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"HostWindow::AttachToDesktop", L"invalid Progman HWND"));
  }
  // SetParent is attempted while the window is still a WS_POPUP top-level window
  // (verified via GetAncestor(GA_PARENT)), then the style is swapped to WS_CHILD.
  // Creating a parentless WS_CHILD is rejected by Windows (0x57E), and swapping
  // the style before reparenting can trigger cross-process access-denied.
  ::SetLastError(ERROR_SUCCESS);
  ::SetParent(hwnd_, progman);
  if (::GetAncestor(hwnd_, GA_PARENT) != progman) {
    const DWORD last_error = ::GetLastError();
    return Status(Error::FromWin32(last_error != ERROR_SUCCESS ? last_error : ERROR_INVALID_STATE,
                                   L"SetParent(host, Progman)"));
  }
  // WS_POPUP and WS_CHILD are mutually exclusive; after reparenting the DWM
  // requires WS_CHILD for the visual tree to be composed in the Progman subtree.
  LONG_PTR style = ::GetWindowLongPtrW(hwnd_, GWL_STYLE);
  style &= ~static_cast<LONG_PTR>(WS_POPUP);
  style |= WS_CHILD;
  ::SetWindowLongPtrW(hwnd_, GWL_STYLE, style);
  if (::GetParent(hwnd_) != progman) {
    return Status(Error::FromWin32(ERROR_INVALID_STATE, L"GetParent(host)!=Progman after WS_CHILD"));
  }
  attached_ = true;

  // Insert directly below SHELLDLL_DefView (icons stay on top). When DefView is
  // missing, fall back to HWND_BOTTOM within Progman.
  const HWND insert_after =
      (insert_below != nullptr && ::IsWindow(insert_below) != FALSE) ? insert_below : HWND_BOTTOM;
  if (::SetWindowPos(hwnd_, insert_after, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
    return Status(Error::FromLastError(L"SetWindowPos(host, below DefView)"));
  }
  LogInfo(L"HostWindow attached to Progman 0x{:X} below 0x{:X} (detached z-order anchor)",
          reinterpret_cast<uintptr_t>(progman), reinterpret_cast<uintptr_t>(insert_below));
  return Status::Ok();
}

Status HostWindow::DetachFromDesktop() {
  if (!valid()) {
    attached_ = false;
    return Status::Ok();
  }
  if (attached_) {
    ::SetParent(hwnd_, nullptr);
    attached_ = false;
  }
  return Status::Ok();
}

Status HostWindow::SetBoundsScreenPx(const RECT& bounds_screen_px) {
  if (!valid()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"HostWindow::SetBoundsScreenPx", L"host window is not valid"));
  }
  const RECT client_rect =
      win32::ScreenRectToClientRect(::GetParent(hwnd_), bounds_screen_px);
  const int x = client_rect.left;
  const int y = client_rect.top;
  const int width = client_rect.right - client_rect.left;
  const int height = client_rect.bottom - client_rect.top;
  if (width <= 0 || height <= 0) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"HostWindow::SetBoundsScreenPx", L"empty bounds"));
  }
  if (::SetWindowPos(hwnd_, nullptr, x, y, width, height,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER) == FALSE) {
    return Status(Error::FromLastError(L"SetWindowPos(host bounds)"));
  }
  width_px_ = static_cast<uint32_t>(width);
  height_px_ = static_cast<uint32_t>(height);
  return Status::Ok();
}

Status HostWindow::SetTileRegionPx(const std::vector<RECT>& tiles_window_px) {
  if (!valid()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"HostWindow::SetTileRegionPx", L"host window is not valid"));
  }
  if (tiles_window_px.empty()) {
    if (::SetWindowRgn(hwnd_, nullptr, TRUE) == 0) {
      return Status(Error::FromLastError(L"SetWindowRgn(host, reset)"));
    }
    return Status::Ok();
  }
  HRGN union_region = nullptr;
  for (const RECT& tile : tiles_window_px) {
    if (tile.right <= tile.left || tile.bottom <= tile.top) {
      continue;
    }
    HRGN tile_region = ::CreateRectRgnIndirect(&tile);
    if (tile_region == nullptr) {
      if (union_region != nullptr) {
        ::DeleteObject(union_region);
      }
      return Status(Error::FromLastError(L"CreateRectRgnIndirect(tile)"));
    }
    if (union_region == nullptr) {
      union_region = tile_region;
    } else {
      HRGN combined = ::CreateRectRgn(0, 0, 0, 0);
      if (combined == nullptr) {
        ::DeleteObject(tile_region);
        ::DeleteObject(union_region);
        return Status(Error::FromLastError(L"CreateRectRgn(combined)"));
      }
      ::CombineRgn(combined, union_region, tile_region, RGN_OR);
      ::DeleteObject(union_region);
      ::DeleteObject(tile_region);
      union_region = combined;
    }
  }
  if (union_region == nullptr) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)),
                        L"HostWindow::SetTileRegionPx", L"no non-empty tile rects"));
  }
  // SetWindowRgn takes ownership of union_region on success.
  if (::SetWindowRgn(hwnd_, union_region, TRUE) == 0) {
    ::DeleteObject(union_region);
    return Status(Error::FromLastError(L"SetWindowRgn(host, tiles)"));
  }
  LogDebug(L"HostWindow region updated: {} tile rect(s)", tiles_window_px.size());
  return Status::Ok();
}

Status HostWindow::ShowNoActivate() {
  if (!valid()) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"HostWindow::ShowNoActivate", L"host window is not valid"));
  }
  ::ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
  return Status::Ok();
}

Status HostWindow::HideWindow() {
  if (!valid()) {
    return Status::Ok();
  }
  ::ShowWindow(hwnd_, SW_HIDE);
  return Status::Ok();
}

void HostWindow::SetSizeCallback(std::function<void(uint32_t, uint32_t)> callback) {
  size_callback_ = std::move(callback);
}

void HostWindow::SetDpiCallback(std::function<void(uint32_t)> callback) {
  dpi_callback_ = std::move(callback);
}

LRESULT CALLBACK HostWindow::WndProcStatic(HWND hwnd, UINT message, WPARAM wparam,
                                           LPARAM lparam) {
  HostWindow* self = nullptr;
  if (message == WM_NCCREATE) {
    auto* create_struct = reinterpret_cast<CREATESTRUCTW*>(lparam);
    self = static_cast<HostWindow*>(create_struct->lpCreateParams);
    if (self != nullptr) {
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
      self->hwnd_ = hwnd;
    }
  } else {
    self = reinterpret_cast<HostWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  }
  if (self != nullptr) {
    return self->HandleMessage(hwnd, message, wparam, lparam);
  }
  return ::DefWindowProcW(hwnd, message, wparam, lparam);
}

LRESULT HostWindow::HandleMessage(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
  switch (message) {
    case WM_NCHITTEST:
      // The window sits below DefView and should never receive mouse input;
      // report transparent defensively. The pointer router owns hit testing.
      return HTTRANSPARENT;
    case WM_MOUSEACTIVATE:
      return MA_NOACTIVATE;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT paint{};
      ::BeginPaint(hwnd, &paint);
      ::EndPaint(hwnd, &paint);
      return 0;
    }
    case WM_SIZE: {
      const uint32_t width = static_cast<uint32_t>(LOWORD(lparam));
      const uint32_t height = static_cast<uint32_t>(HIWORD(lparam));
      width_px_ = width;
      height_px_ = height;
      if (size_callback_) {
        size_callback_(width, height);
      }
      return 0;
    }
    case WM_DPICHANGED: {
      const uint32_t dpi = static_cast<uint32_t>(LOWORD(wparam));
      if (dpi_callback_) {
        dpi_callback_(dpi);
      }
      return 0;
    }
    case WM_NCDESTROY: {
      ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      hwnd_ = nullptr;
      attached_ = false;
      width_px_ = 0;
      height_px_ = 0;
      return ::DefWindowProcW(hwnd, message, wparam, lparam);
    }
    default:
      return ::DefWindowProcW(hwnd, message, wparam, lparam);
  }
}

void HostWindow::Destroy() noexcept {
  if (hwnd_ != nullptr) {
    if (::IsWindow(hwnd_) != FALSE) {
      if (attached_) {
        ::SetParent(hwnd_, nullptr);
      }
      ::DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
  }
  attached_ = false;
  width_px_ = 0;
  height_px_ = 0;
  size_callback_ = nullptr;
}

}  // namespace wlp::desktop
