#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace wlp::app {

inline bool EqualNoCase(std::wstring_view lhs, std::wstring_view rhs) {
  if (lhs.empty() || rhs.empty()) return lhs.empty() && rhs.empty();
  return ::CompareStringOrdinal(lhs.data(), static_cast<int>(lhs.size()), rhs.data(),
                                static_cast<int>(rhs.size()), TRUE) == CSTR_EQUAL;
}

inline std::wstring_view ExeBasename(std::wstring_view path) {
  const std::size_t separator = path.find_last_of(L"\\/");
  return separator == std::wstring_view::npos ? path : path.substr(separator + 1);
}

inline bool ExecutableMatches(std::wstring_view image_path, std::wstring_view configured_exe) {
  if (image_path.empty() || configured_exe.empty()) return false;
  if (configured_exe.find_first_of(L"\\/:") == std::wstring_view::npos) {
    return EqualNoCase(ExeBasename(image_path), configured_exe);
  }
  std::wstring image(image_path);
  std::wstring configured(configured_exe);
  std::replace(image.begin(), image.end(), L'/', L'\\');
  std::replace(configured.begin(), configured.end(), L'/', L'\\');
  return EqualNoCase(image, configured);
}

inline bool IsGalateaProgram(std::wstring_view file) {
  return EqualNoCase(file, L"Galatea.exe") || EqualNoCase(file, L"GalateaHost.exe") ||
         EqualNoCase(file, L"GalateaHostAdmin.exe");
}

// Discovery metadata owns its strings. Workers may outlive a catalog reload.
enum class DiscoveryEngine { Unity, Window };
enum class InputProfile { Automatic, Client, Hover, Unity };

inline InputProfile ParseInputProfile(std::wstring_view name) {
  if (name == L"client") return InputProfile::Client;
  if (name == L"client-hover") return InputProfile::Hover;
  if (name == L"unity") return InputProfile::Unity;
  return InputProfile::Automatic;
}

inline const wchar_t* InputProfileName(InputProfile mode) {
  switch (mode) {
    case InputProfile::Client:
      return L"client";
    case InputProfile::Hover:
      return L"client-hover";
    case InputProfile::Unity:
      return L"unity";
    default:
      return L"";
  }
}

struct DiscoveryRules {
  std::wstring publisher, product;
  std::wstring registry_key, registry_child, registry_value;
  std::vector<std::wstring> uninstall_names, subfolders;
  DiscoveryEngine engine = DiscoveryEngine::Unity;
};

struct GamePreset {
  std::wstring key, name, executable, title, window_class;
  bool admin = false;
  int volume = 80;
  std::wstring adapter;
  DiscoveryRules search;
  InputProfile input = InputProfile::Automatic;
};

#include "app/game_catalog.inc"

inline const GamePreset* CatalogGame(std::wstring_view key,
                                     std::span<const GamePreset> games = kGamePresets) {
  for (const auto& p : games)
    if (EqualNoCase(p.key, key)) return &p;
  return nullptr;
}

inline const GamePreset* CatalogImage(std::wstring_view image,
                                      std::span<const GamePreset> games = kGamePresets) {
  for (const auto& preset : games)
    if (ExecutableMatches(image, preset.executable)) return &preset;
  return nullptr;
}

// An INI section, a title or a layout key must never select a native strategy.
inline const GamePreset* MatchPreset(std::wstring_view image, std::wstring_view window_class,
                                     std::span<const GamePreset> games = kGamePresets) {
  const auto* preset = CatalogImage(image, games);
  return preset && EqualNoCase(window_class, preset->window_class) ? preset : nullptr;
}

inline const wchar_t* AdaptationLabel(std::wstring_view image, std::wstring_view window_class) {
  const auto* game = MatchPreset(image, window_class);
  if (game && game->adapter != L"Generic") return L"专属适配";
  if (game && game->input != InputProfile::Automatic)
    return game->input == InputProfile::Unity ? L"通用 Unity" : L"通用窗口";
  return EqualNoCase(window_class, L"UnityWndClass") ? L"通用 Unity" : L"通用窗口";
}

// Registered applications keep independent layout and restore files even
// when executables have the same basename. Only these keys are passed to
// --layout-key or interpolated into a settings filename.
inline bool IsCustomKey(std::wstring_view key) {
  constexpr std::wstring_view prefix = L"Game_";
  return key.starts_with(prefix) && key.size() == prefix.size() + 16 &&
         key.substr(prefix.size()).find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring_view::npos;
}

inline std::wstring CustomKey(std::wstring image) {
  // A stable FNV-1a identifier for local settings. Always verify the exact
  // image path before reusing a matching profile, even on a hash collision.
  std::replace(image.begin(), image.end(), L'/', L'\\');
  if (!image.empty()) ::CharLowerBuffW(image.data(), static_cast<DWORD>(image.size()));
  std::uint64_t hash = 14695981039346656037ull;
  for (const auto c : image) {
    hash ^= static_cast<std::uint16_t>(c);
    hash *= 1099511628211ull;
  }
  wchar_t id[32]{};
  ::swprintf_s(id, L"Game_%016llx", static_cast<unsigned long long>(hash));
  return id;
}

}  // namespace wlp::app
