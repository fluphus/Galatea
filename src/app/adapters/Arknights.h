#pragma once

#include "app/adapter_contract.h"
#include "app/adapters/unity_viewport.h"
#include "interaction/popup_identity.h"

namespace wlp::app::adapters {

class Arknights final : public GameAdapter {
 public:
  Arknights()
      : GameAdapter({.input = {.focus_notifications = true,
                               .hover = true,
                               .popup_class = interaction::detail::PlatformPopupClass,
                               .cursor_appears_on_hover = true},
                     .align_cursor = true,
                     .overlay_exe = L"PlatformProcess.exe"}) {}

  // Only read after transparent parking succeeds. Both independent records
  // must agree with the actual pre-takeover window, including at mixed DPI.
  SIZE InputViewport(const GameWindow& window) const override {
    if (!window.fullscreen()) return {};
    const auto read = [](const wchar_t* name) -> LONG {
      DWORD value = 0;
      DWORD bytes = sizeof(value);
      if (::RegGetValueW(HKEY_CURRENT_USER, L"Software\\Hypergryph\\Arknights", name, RRF_RT_REG_DWORD,
                         nullptr, &value, &bytes) != ERROR_SUCCESS ||
          bytes != sizeof(value) || value > static_cast<DWORD>(LONG_MAX))
        return 0;
      return static_cast<LONG>(value);
    };
    const SIZE current{read(L"Screenmanager Resolution Width_h182942802"),
                       read(L"Screenmanager Resolution Height_h2627697771")};
    const SIZE windowed{read(L"Screenmanager Resolution Window Width_h2524650974"),
                        read(L"Screenmanager Resolution Window Height_h1684712807")};
    const auto mode = static_cast<DWORD>(read(L"Screenmanager Fullscreen mode_h3630240806"));
    return SelectPlayerInputExtent(window.capture_client(), window.original(), current, windowed, mode);
  }
};

}  // namespace wlp::app::adapters
