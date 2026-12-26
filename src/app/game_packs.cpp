#include "app/game_packs.h"

#include <array>
#include <fstream>
#include <utility>

#include "services/common/Json.h"

namespace wlp::app {
namespace {
namespace fs = std::filesystem;
using wp::json::Value;
constexpr size_t kMaxFiles = 64;
constexpr size_t kMaxBytes = 16384;

bool ReadText(const Value* value, std::wstring& out, size_t limit = 120) {
  if (!value || !value->is_string()) return false;
  const auto& bytes = value->string_ref();
  if (bytes.empty() || bytes.size() > limit * 4) return false;
  const int size = static_cast<int>(bytes.size());
  out.resize(bytes.size());
  const auto n = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), size, out.data(), size);
  if (n <= 0 || static_cast<size_t>(n) > limit) return false;
  out.resize(static_cast<size_t>(n));
  if (out.front() == L' ' || out.back() == L' ') return false;
  return std::none_of(out.begin(), out.end(), [](wchar_t ch) {
    return ch < 32 || (ch >= 0x7f && ch <= 0x9f) || (ch >= 0x2028 && ch <= 0x202e) ||
           (ch >= 0x2066 && ch <= 0x2069) || ch == 0xfeff;
  });
}

bool SafeComponent(std::wstring_view item) {
  if (item.empty() || item.front() == L' ' || item.back() == L'.' || item.back() == L' ' ||
      item.find_first_of(L"\\/:*?\"<>|") != item.npos)
    return false;
  const auto stem = item.substr(0, item.find(L'.'));
  if (stem.empty() || stem.back() == L' ') return false;
  for (auto reserved : {L"AUX", L"CON", L"PRN", L"NUL", L"CONIN$", L"CONOUT$"})
    if (EqualNoCase(stem, reserved)) return false;
  if (stem.size() == 4 &&
      (EqualNoCase(stem.substr(0, 3), L"COM") || EqualNoCase(stem.substr(0, 3), L"LPT")) &&
      std::wstring_view(L"0123456789¹²³").find(stem.back()) != item.npos)
    return false;
  return true;
}

bool RelativeFolder(std::wstring_view value) {
  for (int i = 0; i < 5; ++i) {
    const auto slash = value.find_first_of(L"\\/");
    if (!SafeComponent(value.substr(0, slash))) return false;
    if (slash == value.npos) return true;
    value.remove_prefix(slash + 1);
  }
  return false;
}

bool Hints(const Value* list, std::vector<std::wstring>& destination, bool folders) {
  if (!list) return true;
  if (!list->is_array() || list->size() > 12) return false;
  for (const auto& entry : *list->array()) {
    std::wstring text;
    if (!ReadText(&entry, text, 160) || (folders && !RelativeFolder(text))) return false;
    destination.push_back(std::move(text));
  }
  return true;
}

bool LocalEntry(const fs::path& path, bool directory) {
  const DWORD attr = ::GetFileAttributesW(path.c_str());
  return attr != INVALID_FILE_ATTRIBUTES &&
         (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE |
                  FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS | FILE_ATTRIBUTE_RECALL_ON_OPEN)) == 0 &&
         ((attr & FILE_ATTRIBUTE_DIRECTORY) != 0) == directory;
}

std::optional<GamePreset> ReadPack(const fs::path& file) {
  if (!LocalEntry(file, false)) return std::nullopt;
  std::ifstream stream(file, std::ios::binary);
  if (!stream) return std::nullopt;
  std::array<char, kMaxBytes + 1> data{};
  stream.read(data.data(), static_cast<std::streamsize>(data.size()));
  if (stream.bad() || !stream.eof()) return std::nullopt;
  return ParseGamePack({data.data(), static_cast<size_t>(stream.gcount())});
}

}  // namespace

std::optional<GamePreset> ParseGamePack(std::string_view text) {
  if (text.empty() || text.size() > kMaxBytes) return std::nullopt;
  const auto root = Value::parse(text, nullptr, /*reject_duplicate_keys=*/true);
  if (!root || !root->is_object()) return std::nullopt;
  static constexpr std::string_view allowed[]{
      "version",   "id",      "name",  "executable",     "windowClass", "engine",
      "publisher", "product", "input", "uninstallNames", "subfolders",  "volume"};
  for (const auto& member : *root->object()) {
    if (std::find(std::begin(allowed), std::end(allowed), member.first) == std::end(allowed))
      return std::nullopt;
  }
  const auto* version = root->find("version");
  if (!version || !version->is_int() || version->as_int() != 1) return std::nullopt;
  GamePreset pack;
  std::wstring id, engine, input;
  if (!ReadText(root->find("id"), id, 32) ||
      id.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != id.npos ||
      !ReadText(root->find("name"), pack.name, 48) || !ReadText(root->find("executable"), pack.executable) ||
      !SafeComponent(pack.executable) ||
      !EqualNoCase(fs::path(pack.executable).extension().native(), L".exe") ||
      !ReadText(root->find("windowClass"), pack.window_class) || !ReadText(root->find("engine"), engine) ||
      !ReadText(root->find("publisher"), pack.search.publisher) ||
      !ReadText(root->find("product"), pack.search.product) || !ReadText(root->find("input"), input))
    return std::nullopt;
  if (CatalogGame(id) || CatalogImage(pack.executable) || IsGalateaProgram(pack.executable))
    return std::nullopt;
  if (engine == L"Window")
    pack.search.engine = DiscoveryEngine::Window;
  else if (engine != L"Unity")
    return std::nullopt;
  pack.input = ParseInputProfile(input);
  if (pack.input == InputProfile::Automatic) return std::nullopt;
  pack.key = L"Pack_" + id;
  pack.adapter = L"Generic";
  pack.search.subfolders.emplace_back();  // Always check the installation root.
  if (!Hints(root->find("subfolders"), pack.search.subfolders, true) ||
      !Hints(root->find("uninstallNames"), pack.search.uninstall_names, false))
    return std::nullopt;
  if (const auto* volume = root->find("volume")) {
    if (!volume->is_int() || volume->as_int() < 0 || volume->as_int() > 100) return std::nullopt;
    pack.volume = static_cast<int>(volume->as_int());
  }
  return pack;
}

GamePacks LoadGamePacks(const std::filesystem::path& directory) {
  GamePacks result;
  if (!directory.is_absolute() || directory.root_name().native().size() != 2 ||
      ::GetDriveTypeW(directory.root_path().c_str()) != DRIVE_FIXED || !LocalEntry(directory, true))
    return result;
  std::vector<fs::path> files;
  std::error_code error;
  for (fs::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
    if (!EqualNoCase(it->path().extension().native(), L".json")) continue;
    if (files.size() >= kMaxFiles) {
      result.warnings.emplace_back(L"Too many game packs (limit 64). No external packs loaded.");
      return result;
    }
    files.push_back(it->path());
  }
  if (error) {
    result.warnings.emplace_back(L"Cannot enumerate game packs.");
    return result;
  }
  std::sort(files.begin(), files.end());
  std::vector<std::pair<fs::path, GamePreset>> valid;
  for (const auto& file : files) {
    if (auto pack = ReadPack(file))
      valid.emplace_back(file, std::move(*pack));
    else
      result.warnings.push_back(L"Rejected game pack: " + file.filename().native());
  }
  // Reject every side of a conflict, independent of filesystem order.
  for (const auto& [file, item] : valid) {
    const bool conflict = std::any_of(valid.begin(), valid.end(), [&](const auto& other) {
      return &item != &other.second && (EqualNoCase(item.key, other.second.key) ||
                                        EqualNoCase(item.executable, other.second.executable));
    });
    if (conflict)
      result.warnings.push_back(L"Conflicting game pack: " + file.filename().native());
    else
      result.games.push_back(item);
  }
  return result;
}

}  // namespace wlp::app
