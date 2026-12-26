#pragma once

#include <windows.h>
#include <algorithm>
#include <vector>

#include "interaction/presentation.h"

namespace wlp::app::ui {

struct PinTarget {
  HWND game = nullptr;
  HWND layer = nullptr;
  HWND floating = nullptr;
  bool pinned = false;
};

inline bool AllPinned(const std::vector<PinTarget>& games) {
  return !games.empty() &&
         std::all_of(games.begin(), games.end(), [](const auto& item) { return item.pinned; });
}

// Resolve the whole operation before the first asynchronous host changes
// state. A partially pinned set is completed without disturbing its order.
template <typename Apply>
void VisitPinChanges(const std::vector<PinTarget>& games, bool all, HWND recipient, Apply apply) {
  const bool group_pin = all && !AllPinned(games);
  for (const auto& item : games) {
    if (!item.game || (!all && item.game != recipient)) continue;
    const bool pin = all ? group_pin : !item.pinned;
    if (pin != item.pinned) apply(item.game, pin);
  }
}

// Prefer the actual window at the pointer. An app covering a tile must not
// select a game through that app. The fallback is deterministic in tray mode.
inline HWND PinRecipient(const std::vector<PinTarget>& games, HWND selection, HWND surface, HWND shell,
                         POINT screen) {
  for (const auto& item : games)
    if (item.floating && item.floating == surface) return item.game;
  if (const auto hover = interaction::detail::HoverLayer(surface)) {
    for (const auto& item : games)
      if (item.layer == hover) return item.game;
  }
  if (shell && surface == shell) {
    const HRGN region = ::CreateRectRgn(0, 0, 0, 0);
    if (region) {
      HWND hit = nullptr;
      unsigned visits = 0;
      for (auto child = ::GetWindow(shell, GW_CHILD); child && visits++ < 4096;
           child = ::GetWindow(child, GW_HWNDNEXT)) {
        const auto candidate = std::find_if(games.begin(), games.end(), [child](const auto& item) {
          return item.layer == child && !item.pinned;
        });
        if (candidate == games.end() || !::IsWindowVisible(child)) continue;
        RECT bounds{};
        const int shape = ::GetWindowRgn(child, region);
        if ((shape == SIMPLEREGION || shape == COMPLEXREGION) && ::GetWindowRect(child, &bounds) &&
            ::PtInRect(&bounds, screen) &&
            ::PtInRegion(region, screen.x - bounds.left, screen.y - bounds.top)) {
          hit = candidate->game;
          break;
        }
      }
      ::DeleteObject(region);
      if (hit) return hit;
    }
  }
  for (const auto& item : games)
    if (item.game == selection) return item.game;
  return games.size() == 1 ? games.front().game : nullptr;
}

}  // namespace wlp::app::ui
