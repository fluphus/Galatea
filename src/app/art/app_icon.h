#pragma once

#define IDI_GALATEA 101

#ifndef RC_INVOKED
#include <windows.h>
#include <memory>
#include <type_traits>

namespace wlp::app {

struct DestroyApplicationIcon {
  void operator()(HICON icon) const noexcept { ::DestroyIcon(icon); }
};
using ApplicationIcon = std::unique_ptr<std::remove_pointer_t<HICON>, DestroyApplicationIcon>;

// LR_SHARED can reuse the first size loaded for a resource, even after a DPI change.
// Keep each requested size alive until the window or tray has detached it.
inline ApplicationIcon LoadApplicationIcon(HINSTANCE module, int pixels) {
  return ApplicationIcon(static_cast<HICON>(
      ::LoadImageW(module, MAKEINTRESOURCEW(IDI_GALATEA), IMAGE_ICON, pixels, pixels, LR_DEFAULTCOLOR)));
}

}  // namespace wlp::app
#endif
