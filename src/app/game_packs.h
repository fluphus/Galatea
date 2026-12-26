#pragma once

#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

#include "app/game_catalog.h"

namespace wlp::app {

// Only the panel reads untrusted files. A pack may suggest one game and
// one of the generic message profiles. It cannot name a native factory.
struct GamePacks {
  std::vector<GamePreset> games;
  std::vector<std::wstring> warnings;
};

std::optional<GamePreset> ParseGamePack(std::string_view text);
GamePacks LoadGamePacks(const std::filesystem::path& directory);

}  // namespace wlp::app
