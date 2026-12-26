#include "app/game_discovery.h"

#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <fstream>
#include <set>

namespace wlp::app {
namespace fs = std::filesystem;
namespace {

struct RegistryKey {
  HKEY key = nullptr;
  RegistryKey(HKEY parent, const std::wstring& name, REGSAM view = 0) {
    if (parent)
      ::RegOpenKeyExW(parent, name.c_str(), 0, KEY_QUERY_VALUE | KEY_ENUMERATE_SUB_KEYS | view, &key);
  }
  RegistryKey(const RegistryKey&) = delete;
  RegistryKey& operator=(const RegistryKey&) = delete;
  ~RegistryKey() {
    if (key) ::RegCloseKey(key);
  }

  std::wstring String(const wchar_t* name) const {
    if (!key) return {};
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ;
    DWORD size{};
    if (::RegGetValueW(key, nullptr, name, flags, nullptr, nullptr, &size) != ERROR_SUCCESS || !size ||
        size > 65536)
      return {};
    std::wstring result(size / sizeof(wchar_t) + 1, L'\0');
    if (::RegGetValueW(key, nullptr, name, flags, nullptr, result.data(), &size) != ERROR_SUCCESS) return {};
    result.resize(std::wcslen(result.c_str()));
    if (result.size() >= 2 && result.front() == L'"' && result.back() == L'"')
      result = result.substr(1, result.size() - 2);
    return result;
  }

  template <class F>
  void Children(std::stop_token stop, F visit) const {
    if (!key) return;
    for (DWORD i = 0; i < 4096 && !stop.stop_requested(); ++i) {
      wchar_t name[256]{};
      DWORD n = static_cast<DWORD>(std::size(name));
      const auto status = ::RegEnumKeyExW(key, i, name, &n, nullptr, nullptr, nullptr, nullptr);
      if (status == ERROR_NO_MORE_ITEMS) break;
      if (status == ERROR_SUCCESS) visit(RegistryKey(key, name));
    }
  }
};

bool LocalDrive(const fs::path& path) {
  const auto drive = path.root_name().native();
  return path.is_absolute() && drive.size() == 2 && drive[1] == L':' &&
         ::GetDriveTypeW(path.root_path().c_str()) == DRIVE_FIXED;
}

bool Available(const fs::path& path, bool directory) {
  const DWORD attributes = ::GetFileAttributesW(path.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_REPARSE_POINT |
                        FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) == 0 &&
         ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

void AddRoot(InstallLocations& locations, fs::path path, InstallSource source, const std::wstring& key = {}) {
  if (path.empty() || !LocalDrive(path)) return;
  if (EqualNoCase(path.extension().native(), L".exe")) path = path.parent_path();
  path = path.lexically_normal();
  if (!Available(path, true)) return;
  for (const auto& root : locations.roots) {
    if (root.key == key && EqualNoCase(path.native(), root.base.native())) return;
  }
  locations.roots.push_back({path, source, key});
}

void RegistryRoots(InstallLocations& locations, std::stop_token stop, std::span<const GamePreset> catalog) {
  for (const REGSAM view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
    for (const auto hive : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
      if (stop.stop_requested()) return;
      for (const auto& preset : catalog) {
        const auto& hints = preset.search;
        if (!hints.registry_key.empty()) {
          const RegistryKey vendor(hive, hints.registry_key, view);
          auto launcher = [&](const RegistryKey& game) {
            AddRoot(locations, game.String(hints.registry_value.c_str()), InstallSource::Launcher,
                    preset.key);
          };
          if (EqualNoCase(hints.registry_child, L"*"))
            vendor.Children(stop, launcher);
          else
            launcher(RegistryKey(vendor.key, hints.registry_child));
        }
        const RegistryKey paths(
            hive,
            std::wstring(L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\") + preset.executable,
            view);
        AddRoot(locations, paths.String(nullptr), InstallSource::Registered, preset.key);
      }
      const RegistryKey uninstall(hive, L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall", view);
      uninstall.Children(stop, [&](const RegistryKey& entry) {
        const auto name = entry.String(L"DisplayName");
        for (const auto& preset : catalog) {
          for (const auto& candidate : preset.search.uninstall_names) {
            if (!EqualNoCase(candidate, name)) continue;
            AddRoot(locations, entry.String(L"InstallLocation"), InstallSource::Registered, preset.key);
            break;
          }
        }
      });
    }
  }
}

void CommonFolders(InstallLocations& locations, std::stop_token stop) {
  for (const auto* id : {&FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86, &FOLDERID_UserProgramFiles,
                         &FOLDERID_LocalAppData}) {
    PWSTR raw = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(*id, KF_FLAG_DONT_VERIFY, nullptr, &raw)) && raw) {
      AddRoot(locations, raw, InstallSource::Folder);
    }
    ::CoTaskMemFree(raw);
  }
  const auto drives = ::GetLogicalDrives();
  for (int i = 0; i < 26 && !stop.stop_requested(); ++i) {
    if ((drives & (1u << i)) == 0) continue;
    const fs::path root = std::wstring(1, static_cast<wchar_t>(L'A' + i)) + L":\\";
    wchar_t type[32]{};
    if (!LocalDrive(root) ||
        !::GetVolumeInformationW(root.c_str(), nullptr, 0, nullptr, nullptr, nullptr, type,
                                 static_cast<DWORD>(std::size(type))) ||
        (!EqualNoCase(type, L"NTFS") && !EqualNoCase(type, L"ReFS") && !EqualNoCase(type, L"exFAT")))
      continue;
    AddRoot(locations, root, InstallSource::Folder);
    for (const auto* folder :
         {L"Program Files", L"Program Files (x86)", L"Games", L"Game", L"游戏",
          L"SteamLibrary\\steamapps\\common", L"Program Files (x86)\\Steam\\steamapps\\common"}) {
      const auto library = root / folder;
      if (!Available(library, true)) continue;
      AddRoot(locations, library, InstallSource::Folder);
      if (!std::wstring_view(folder).starts_with(L"Program Files") ||
          std::wstring_view(folder).ends_with(L"common"))
        locations.libraries.push_back(library);
    }
  }
}

bool RecognizableInfo(const fs::path& path, const DiscoveryRules& rules) {
  std::ifstream file(path, std::ios::binary);
  if (!file) return false;
  std::array<char, 1024> buffer{};
  file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
  const auto n = file.gcount();
  if (n <= 0 || n >= static_cast<std::streamsize>(buffer.size()) || file.bad()) return false;
  std::wstring info(static_cast<size_t>(n), L'\0');
  const auto len = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, buffer.data(), static_cast<int>(n),
                                         info.data(), static_cast<int>(n));
  if (len <= 0) return false;
  info.resize(static_cast<size_t>(len));
  if (info.front() == L'\ufeff') info.erase(0, 1);
  std::erase(info, L'\r');
  while (!info.empty() && info.back() == L'\n') info.pop_back();
  return EqualNoCase(info, std::wstring(rules.publisher) + L"\n" + rules.product);
}

// Window-based games use the file resource. No DLL or application entry point
// is executed. Require publisher and product from the same translation.
bool VersionIdentity(const fs::path& image, const DiscoveryRules& rules) {
  DWORD ignored = 0;
  const DWORD bytes = ::GetFileVersionInfoSizeW(image.c_str(), &ignored);
  if (!bytes || bytes > 4 * 1024 * 1024) return false;
  std::vector<BYTE> resource(bytes);
  if (!::GetFileVersionInfoW(image.c_str(), 0, bytes, resource.data())) return false;
  struct Translation {
    WORD language, page;
  };
  void* raw = nullptr;
  UINT count = 0;
  if (!::VerQueryValueW(resource.data(), L"\\VarFileInfo\\Translation", &raw, &count) || !raw ||
      count % sizeof(Translation) != 0 || count > sizeof(Translation) * 128)
    return false;
  const auto* table = static_cast<const Translation*>(raw);
  for (size_t i = 0; i < count / sizeof(Translation); ++i) {
    const auto match = [&](const wchar_t* field, const std::wstring& expected) {
      wchar_t query[96]{};
      ::swprintf_s(query, L"\\StringFileInfo\\%04x%04x\\%ls", table[i].language, table[i].page, field);
      void* text = nullptr;
      UINT length = 0;
      if (!::VerQueryValueW(resource.data(), query, &text, &length) || !text || !length) return false;
      const auto* value = static_cast<const wchar_t*>(text);
      return value[length - 1] == 0 && EqualNoCase({value, length - 1}, expected);
    };
    if (match(L"CompanyName", rules.publisher) && match(L"ProductName", rules.product)) return true;
  }
  return false;
}

struct Candidates {
  const GamePreset* game;
  std::vector<std::pair<fs::path, InstallSource>> paths;
  void Check(const fs::path& path, InstallSource source) {
    if (paths.size() >= 2 || !MatchesInstallation(*game, path)) return;
    const auto normalized = path.lexically_normal();
    for (const auto& [existing, origin] : paths) {
      if (EqualNoCase(existing.native(), normalized.native())) return;
      std::error_code ec;
      if (fs::equivalent(existing, normalized, ec)) return;
    }
    paths.emplace_back(normalized, source);
  }
};

// Only known game libraries get a bounded breadth-first pass, never the
// entire drive, home directory, Program Files or junctions into other trees.
void SearchLibraries(const InstallLocations& locations, std::vector<Candidates>& missing,
                     std::stop_token stop) {
  using namespace std::chrono;
  const auto end = steady_clock::now() + seconds(3);
  std::deque<std::pair<fs::path, int>> queue;
  for (const auto& root : locations.libraries)
    if (LocalDrive(root) && Available(root, true)) queue.emplace_back(root, 0);
  size_t visited = 0;
  while (!queue.empty() && !stop.stop_requested() && steady_clock::now() < end && visited < 6000) {
    const auto [dir, depth] = std::move(queue.front());
    queue.pop_front();
    ++visited;
    for (auto& item : missing) item.Check(dir / item.game->executable, InstallSource::Library);
    if (depth >= 5 || visited + queue.size() >= 6000) continue;
    std::error_code ec;
    for (fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), finish;
         !ec && it != finish; it.increment(ec)) {
      if (stop.stop_requested() || steady_clock::now() >= end || visited + queue.size() >= 6000) break;
      if (!it->is_directory(ec)) continue;
      const auto& path = it->path();
      if (path.filename().native().starts_with(L".") || path.filename().native().ends_with(L"_Data") ||
          !Available(path, true))
        continue;
      queue.emplace_back(path, depth + 1);
    }
  }
}
}  // namespace

bool ExecutableFile(const fs::path& path) {
  if (!path.is_absolute() || !EqualNoCase(path.extension().native(), L".exe")) return false;
  std::error_code ec;
  return fs::is_regular_file(path, ec);
}

bool MatchesInstallation(const GamePreset& preset, const fs::path& path) {
  if (!ExecutableMatches(path.native(), preset.executable) || !LocalDrive(path) || !Available(path, false))
    return false;
  const auto dir = path.parent_path();
  if (!Available(dir, true)) return false;
  if (preset.search.engine == DiscoveryEngine::Window) return VersionIdentity(path, preset.search);
  const auto data = dir / (path.stem().native() + L"_Data");
  const auto info = data / L"app.info";
  return Available(dir / L"UnityPlayer.dll", false) && Available(data, true) && Available(info, false) &&
         RecognizableInfo(info, preset.search);
}

GameIcon ReadGameIcon(const fs::path& image) {
  if (!LocalDrive(image) || !Available(image, false)) return {};
  HICON icon = nullptr;
  // Extract the executable's icon resource only. Shell extensions and the
  // selected application are never loaded as executable code.
  if (::PrivateExtractIconsW(image.c_str(), 0, 128, 128, &icon, nullptr, 1, LR_DEFAULTCOLOR) != 1 || !icon)
    return {};
  return GameIcon(icon, [](HICON owned) { ::DestroyIcon(owned); });
}

InstallLocations SystemInstallLocations(std::stop_token stop, std::span<const GamePreset> catalog) {
  InstallLocations result;
  RegistryRoots(result, stop, catalog);
  if (!stop.stop_requested()) CommonFolders(result, stop);
  return result;
}

std::vector<Installation> FindInstallations(const std::vector<InstallQuery>& queries, std::stop_token stop,
                                            const InstallLocations* locations,
                                            std::span<const GamePreset> catalog) {
  if (stop.stop_requested()) return {};
  std::vector<Installation> results;
  std::vector<Candidates> missing;
  std::vector<size_t> indexes;
  InstallLocations system;
  for (const auto& query : queries) {
    if (stop.stop_requested()) return {};
    auto& entry = results.emplace_back();
    entry.key = query.key;
    entry.previous = query.configured;
    if (!query.configured.empty() && ExecutableFile(query.configured)) {
      entry.source = InstallSource::Saved;
      entry.path = query.configured;
      continue;
    }
    const auto* preset = CatalogGame(query.key, catalog);
    if (!preset || !query.allow_discovery) continue;
    Candidates options{preset, {}};
    for (const auto& image : query.running) options.Check(image, InstallSource::Running);
    if (options.paths.empty()) {
      if (!locations) {
        system = SystemInstallLocations(stop, catalog);
        locations = &system;
      }
      for (const auto& root : locations->roots) {
        if (stop.stop_requested()) return {};
        if (!root.key.empty() && !EqualNoCase(root.key, preset->key)) continue;
        for (const auto& suffix : preset->search.subfolders) {
          if (stop.stop_requested()) return {};
          auto folder = root.base;
          bool available = true;
          for (const auto& component : fs::path(suffix)) {
            folder /= component;
            if (!Available(folder, true)) {
              available = false;
              break;
            }
          }
          if (available) options.Check(folder / preset->executable, root.source);
        }
      }
    }
    indexes.push_back(results.size() - 1);
    missing.push_back(std::move(options));
  }
  std::vector<Candidates> deep;
  for (const auto& options : missing)
    if (options.paths.empty()) deep.push_back(options);
  if (locations && !deep.empty()) SearchLibraries(*locations, deep, stop);
  size_t next = 0;
  for (size_t i = 0; i < missing.size(); ++i) {
    auto& entry = results[indexes[i]];
    const auto& options = missing[i].paths.empty() ? deep[next++] : missing[i];
    if (options.paths.size() > 1)
      entry.source = InstallSource::Multiple;
    else if (!options.paths.empty()) {
      entry.source = options.paths.front().second;
      entry.path = options.paths.front().first.native();
    }
  }
  for (auto& entry : results) {
    if (stop.stop_requested()) return {};
    if (!entry.found()) continue;
    entry.icon = ReadGameIcon(entry.path);
    if (entry.key.starts_with(L"Pack_")) {
      entry.verified_pack = entry.key;
    } else if (IsCustomKey(entry.key)) {
      for (const auto& preset : catalog) {
        if (preset.key.starts_with(L"Pack_") && MatchesInstallation(preset, entry.path)) {
          entry.verified_pack = preset.key;
          break;
        }
      }
    }
  }
  return results;
}
}  // namespace wlp::app
