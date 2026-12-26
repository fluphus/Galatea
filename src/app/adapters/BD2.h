#pragma once

#include "app/adapter_contract.h"

namespace wlp::app::adapters {

class BD2 final : public GameAdapter {
 public:
  // The title screen draws a click effect with just the mouse packets.
  // Its controls require a window activation pair and the same physical
  // client pixel under the cursor through the button release.
  // Keep activation across hover changes without taking the foreground.
  // The player can still throttle independently of these notifications.
  // Its 16:9 letterboxing is internal to the player, so keep the complete
  // client extent. Do not crop it to the game's stored resolution.
  BD2()
      : GameAdapter({.input = {.focus_notifications = true,
                               .hover = true,
                               .window_activation = true,
                               .keep_active = true},
                     .align_cursor = true,
                     .prefer_left = true}) {}

  // The short click effect does not replace the OS pointer.
  std::optional<bool> DrawsCursor() const override { return false; }
};

}  // namespace wlp::app::adapters
