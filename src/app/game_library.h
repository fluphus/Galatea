#pragma once

#include <functional>
#include <optional>
#include <span>

#include "app/game_discovery.h"
#include "app/game_packs.h"

namespace wlp::app {

struct GameProfile {
  std::wstring section;  // ASCII INI key, stable across editors/locales
  std::wstring name;
  std::wstring exe;
  std::wstring title_match;
  std::wstring window_class = L"UnityWndClass";
  std::wstring launch;       // optional launcher/exe path for "启动游戏"
  std::wstring launch_args;  // optional command line arguments for launch
  int monitor = -1;          // -1 = primary/auto, >=0 = sorted monitor index
  std::wstring monitor_id;   // stable monitor identifier (preferred over monitor index)
  bool admin = false;
  bool borderless = true;         // strip game frame (default for wallpaper)
  bool fullscreen = true;         // size game window to monitor while owned
  bool start_muted = false;       // mute game session on takeover
  bool auto_launch = false;       // explicitly selected for Windows login
  bool remember_position = true;  // restore last game window position
  bool interactive = true;        // forward mouse input from exposed wallpaper at takeover
  bool keyboard = false;          // forward keyboard input while cursor hovers exposed game
  int volume = 80;
  bool enabled = true;
  bool auto_attach = true;
  std::optional<Installation> installation;
  std::wstring pack_origin;  // A hint for window filtering, never an adapter or authority.
};

bool IsGameExecutable(const std::filesystem::path& file);
bool CanDiscover(const GameProfile& profile);
bool MatchesWindowShape(const GameProfile& profile, std::wstring_view window_class, std::wstring_view title);

struct RunningImage {
  int profile;
  std::wstring_view image;
  std::wstring_view window_class;
};

// This immutable snapshot owns all strings crossing into the lookup worker.
// It does not retain UI pointers, native windows or graphics resources.
struct GameSearch {
  std::vector<InstallQuery> queries;
  std::vector<GamePreset> catalog;
  std::vector<Installation> operator()(std::stop_token stop) const {
    return FindInstallations(queries, stop, nullptr, catalog);
  }
};

enum class PackImport { Existing, Added, Failed };

struct GameLibrary {
  std::vector<GameProfile> profiles;
  std::vector<GamePreset> packs;
  bool pack_warnings = false;

  std::vector<std::wstring> ReloadPacks(const std::filesystem::path& folder);
  int Match(std::wstring_view image, std::wstring_view window_class, std::wstring_view title) const;
  GameSearch PlanSearch(std::span<const RunningImage> running) const;
  PackImport Import(const GamePreset& pack, Installation entry,
                    const std::function<bool(const GameProfile&)>& save_new);
  InputProfile InputFor(const GameProfile& profile, std::wstring_view image,
                        std::wstring_view window_class) const;
};

}  // namespace wlp::app
