#include "app/game_library.h"

#include <utility>

namespace wlp::app {

bool IsGameExecutable(const std::filesystem::path& file) {
  return file.is_absolute() && EqualNoCase(file.extension().native(), L".exe") &&
         file.native().find_first_of(L"\r\n\"") == std::wstring::npos &&
         !IsGalateaProgram(file.filename().native());
}

bool CanDiscover(const GameProfile& profile) {
  const auto* preset = CatalogGame(profile.section);
  // A launch command supplied with extra arguments or scheduled for login
  // must never be redirected to a different file by background discovery.
  return preset && profile.launch_args.empty() && !profile.auto_launch &&
         EqualNoCase(profile.exe, preset->executable);
}

bool MatchesWindowShape(const GameProfile& profile, std::wstring_view window_class, std::wstring_view title) {
  if (!profile.window_class.empty()) return EqualNoCase(window_class, profile.window_class);
  if (profile.title_match.empty()) return true;
  if (title.empty()) return false;
  return ::FindStringOrdinal(FIND_FROMSTART, title.data(), static_cast<int>(title.size()),
                             profile.title_match.data(), static_cast<int>(profile.title_match.size()),
                             TRUE) >= 0;
}

std::vector<std::wstring> GameLibrary::ReloadPacks(const std::filesystem::path& folder) {
  auto loaded = LoadGamePacks(folder);
  pack_warnings = !loaded.warnings.empty();
  packs = std::move(loaded.games);
  for (auto& profile : profiles)
    if (profile.installation) profile.installation->verified_pack.clear();
  return std::move(loaded.warnings);
}

int GameLibrary::Match(std::wstring_view image, std::wstring_view window_class,
                       std::wstring_view title) const {
  int match = -1;
  bool ambiguous = false;
  for (size_t i = 0; i < profiles.size(); ++i) {
    const GameProfile& profile = profiles[i];
    if (!ExecutableMatches(image, profile.exe)) continue;
    // An explicitly registered file owns its pathname, even when its basename
    // is shared with a preset. Removal must not enable automatic takeover.
    if (IsCustomKey(profile.section)) {
      if (profile.window_class.empty() && !profile.pack_origin.empty()) {
        const auto* pack = CatalogGame(profile.pack_origin, packs);
        if (pack && ExecutableMatches(image, pack->executable) &&
            !EqualNoCase(window_class, pack->window_class))
          return -1;
      }
      return profile.enabled && MatchesWindowShape(profile, window_class, title) ? static_cast<int>(i) : -1;
    }
    if (!profile.enabled || !MatchesWindowShape(profile, window_class, title)) continue;
    ambiguous |= match >= 0;
    match = static_cast<int>(i);
  }
  return ambiguous ? -1 : match;
}

GameSearch GameLibrary::PlanSearch(std::span<const RunningImage> running) const {
  std::vector<InstallQuery> queries;
  for (size_t i = 0; i < profiles.size(); ++i) {
    const auto& p = profiles[i];
    if (!p.enabled) continue;
    InstallQuery query{p.section, p.launch, CanDiscover(p), {}};
    for (const auto& game : running) {
      if (game.profile == static_cast<int>(i)) query.running.emplace_back(game.image);
    }
    queries.push_back(std::move(query));
  }
  for (const auto& pack : packs) {
    InstallQuery query{pack.key, {}, true, {}};
    for (const auto& game : running) {
      if (ExecutableMatches(game.image, pack.executable) && EqualNoCase(game.window_class, pack.window_class))
        query.running.emplace_back(game.image);
    }
    queries.push_back(std::move(query));
  }
  std::vector<GamePreset> catalog(std::begin(kGamePresets), std::end(kGamePresets));
  catalog.insert(catalog.end(), packs.begin(), packs.end());
  return {std::move(queries), std::move(catalog)};
}

// A verified installation gets the same path identity as a manual addition.
// Never overwrite or re-enable an existing library record, including one
// removed while the worker was running.
PackImport GameLibrary::Import(const GamePreset& pack, Installation entry,
                               const std::function<bool(const GameProfile&)>& save_new) {
  if (!entry.discovered() || !IsGameExecutable(entry.path) || entry.key != pack.key ||
      entry.verified_pack != pack.key || !ExecutableMatches(entry.path, pack.executable))
    return PackImport::Failed;
  const auto key = CustomKey(entry.path);
  for (const auto& profile : profiles) {
    if (EqualNoCase(profile.section, key))
      return ExecutableMatches(entry.path, profile.exe) ? PackImport::Existing : PackImport::Failed;
    if (ExecutableMatches(entry.path, profile.launch)) return PackImport::Existing;
  }
  GameProfile profile;
  profile.section = key;
  profile.name = pack.name;
  profile.exe = profile.launch = entry.path;
  // The class follows the definition across updates. A manually observed
  // class, if later saved, takes priority over the pack hint.
  profile.window_class.clear();
  profile.pack_origin = pack.key;
  profile.volume = pack.volume;
  profile.auto_attach = false;
  if (!save_new(profile)) return PackImport::Failed;
  entry.key = key;
  profile.installation = std::move(entry);
  profiles.push_back(std::move(profile));
  return PackImport::Added;
}

InputProfile GameLibrary::InputFor(const GameProfile& profile, std::wstring_view image,
                                   std::wstring_view window_class) const {
  // Jobs can outlive a rescan or game update. Revalidate at actual takeover.
  if (packs.empty() || !profile.enabled || profile.admin || !IsCustomKey(profile.section) ||
      !ExecutableMatches(image, profile.exe) || CustomKey(profile.exe) != profile.section)
    return InputProfile::Automatic;
  const auto* pack = MatchPreset(image, window_class, packs);
  if (!pack || !MatchesInstallation(*pack, image)) return InputProfile::Automatic;
  return pack->input;
}

}  // namespace wlp::app
