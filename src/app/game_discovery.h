#pragma once

#include "app/game_catalog.h"

#include <filesystem>
#include <memory>
#include <stop_token>
#include <vector>

namespace wlp::app {

using GameIcon = std::shared_ptr<std::remove_pointer_t<HICON>>;
enum class InstallSource { NotFound, Saved, Running, Launcher, Registered, Folder, Library, Multiple };

struct InstallQuery {
  std::wstring key;
  std::wstring configured;
  bool allow_discovery = true;
  std::vector<std::wstring> running;
};

struct Installation {
  std::wstring key;
  std::wstring previous;
  std::wstring path;
  InstallSource source = InstallSource::NotFound;
  GameIcon icon;
  std::wstring verified_pack{};  // UI label only. Revalidate against the live image before attachment.
  bool found() const { return !path.empty(); }
  bool discovered() const { return found() && source != InstallSource::Saved; }
};

struct SearchRoot {
  std::filesystem::path base;
  InstallSource source;
  std::wstring key;  // Empty for shared installation roots.
};

struct InstallLocations {
  std::vector<SearchRoot> roots;
  std::vector<std::filesystem::path> libraries;
};

// File lookup and icon extraction only. A result never starts a process or
// changes a profile. Tests can supply a closed set of roots instead of Windows.
bool ExecutableFile(const std::filesystem::path& path);
bool MatchesInstallation(const GamePreset& preset, const std::filesystem::path& path);
GameIcon ReadGameIcon(const std::filesystem::path& image);
InstallLocations SystemInstallLocations(std::stop_token stop = {},
                                        std::span<const GamePreset> catalog = kGamePresets);
std::vector<Installation> FindInstallations(const std::vector<InstallQuery>& queries,
                                            std::stop_token stop = {},
                                            const InstallLocations* locations = nullptr,
                                            std::span<const GamePreset> catalog = kGamePresets);
}  // namespace wlp::app
