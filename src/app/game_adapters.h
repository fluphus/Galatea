#pragma once

#include "app/adapter_contract.h"
#include "app/game_catalog.h"
#include "app/adapter_factories.inc"

namespace wlp::app {

struct ResolvedAdapter {
  std::unique_ptr<GameAdapter> driver;
  std::wstring name;
  OverlayRule overlay;
};

inline ResolvedAdapter ResolveAdapter(std::wstring_view image, std::wstring_view window_class,
                                      InputProfile requested = InputProfile::Automatic,
                                      std::span<const GamePreset> catalog = kGamePresets,
                                      std::span<const NativeBinding> bindings = kNativeAdapters) {
  const auto* program = CatalogImage(image, catalog);
  const auto* preset = program && EqualNoCase(program->window_class, window_class) ? program : nullptr;
  if (preset && preset->adapter != L"Generic") {
    for (const auto& binding : bindings) {
      if (binding.name != preset->adapter || !binding.create) continue;
      auto driver = binding.create();
      const auto& policy = driver->policy;
      OverlayRule rule;
      if (policy.HasOverlay()) {
        rule = {preset->executable, policy.overlay_exe, policy.input.popup_class};
      }
      return {std::move(driver), preset->adapter, std::move(rule)};
    }
  }
  // Generic behavior is selected entirely from a closed list. Never accept
  // an override for a built-in image (including a mismatched window class).
  if (program) requested = preset ? preset->input : InputProfile::Automatic;
  if (requested == InputProfile::Automatic)
    requested = EqualNoCase(window_class, L"UnityWndClass") ? InputProfile::Unity : InputProfile::Client;
  const bool focus = requested == InputProfile::Unity;
  const bool hover = focus || requested == InputProfile::Hover;
  return {
      std::make_unique<GameAdapter>(AdapterPolicy{.input = {focus, hover}}), InputProfileName(requested), {}};
}

}  // namespace wlp::app
