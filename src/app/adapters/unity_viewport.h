#pragma once

#include "app/game_window.h"

namespace wlp::app {

// A full-resolution capture may be larger than the viewport that the
// windowed Unity player continues to use for input. Do not adopt stale
// preferences from a different display, a native fullscreen session, or a
// window that was resized independently of the player.
inline SIZE SelectPlayerInputExtent(SIZE physical, const WindowSnapshot& original, SIZE current,
                                    SIZE windowed, DWORD mode) {
  if (mode != 3 || !HasSize(physical) || !HasSize(original.client) || !HasSize(current) ||
      !SameSize(current, windowed) || SameSize(current, physical) || current.cx > physical.cx ||
      current.cy > physical.cy)
    return {};
  const SIZE outer = RectSize(original.rect);
  if (!HasSize(outer)) return {};
  const auto matches = [](LONG saved, LONG client, LONG extent) {
    const int64_t margin = static_cast<int64_t>(extent) - client;
    const int64_t difference = static_cast<int64_t>(saved) - client;
    return margin >= 0 && difference >= -margin && difference <= margin;
  };
  return matches(current.cx, original.client.cx, outer.cx) &&
                 matches(current.cy, original.client.cy, outer.cy)
             ? current
             : SIZE{};
}

}  // namespace wlp::app
