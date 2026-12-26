// Shared persistence for per-instance wallpaper layouts (layout-<key>.ini)
// and remembered native window positions (position-<key>.txt).
//
// Single source of truth for GalateaHost and Galatea:
//   * consistent key sanitization and multi-instance slot naming
//   * cross-process mutex + PID-scoped atomic replacement on writes
//   * backward-compatible reading of version=2 and legacy layout files
#pragma once

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "common/config.h"
#include "common/ini_document.h"
#include "common/win32_raii.h"
#include "common/win32_util.h"

namespace wlp::app {

inline std::wstring SanitizeLayoutKey(std::wstring_view layout_key) {
  std::wstring clean;
  clean.reserve(layout_key.size());
  for (const wchar_t ch : layout_key) {
    const bool safe = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
                      (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_';
    clean.push_back(safe ? ch : L'_');
  }
  return clean;
}

// Slot 0 keeps the exact base profile key for 100% backward compatibility.
// Additional simultaneous instances of the same profile get isolated slot keys
// (e.g. "Arknights__slot2") so layouts and saved positions never overwrite.
inline std::wstring SlotLayoutKey(std::wstring_view base_key, unsigned slot_index) {
  if (base_key.empty() || slot_index == 0) return std::wstring(base_key);
  return std::wstring(base_key) + L"__slot" + std::to_wstring(slot_index + 1);
}

inline std::filesystem::path LayoutFilePath(const std::filesystem::path& data_dir,
                                            std::wstring_view layout_key) {
  std::wstring name = L"layout";
  if (!layout_key.empty()) {
    name += L"-";
    name += SanitizeLayoutKey(layout_key);
  }
  name += L".ini";
  return data_dir / name;
}

inline std::wstring LayoutFilePath(std::wstring_view layout_key) {
  return LayoutFilePath(std::filesystem::path(win32::GetLocalAppDataPath()), layout_key).wstring();
}

inline std::filesystem::path WindowPositionFilePath(const std::filesystem::path& data_dir,
                                                    std::wstring_view layout_key) {
  std::wstring name = L"position";
  if (!layout_key.empty()) {
    name += L"-";
    name += SanitizeLayoutKey(layout_key);
  }
  name += L".txt";
  return data_dir / name;
}

inline std::wstring WindowPositionFilePath(std::wstring_view layout_key) {
  return WindowPositionFilePath(std::filesystem::path(win32::GetLocalAppDataPath()), layout_key)
      .wstring();
}

class ScopedLayoutFileLock {
 public:
  explicit ScopedLayoutFileLock(std::wstring_view scope) {
    const std::wstring name = L"Local\\WlpLayoutStoreV1_" + SanitizeLayoutKey(scope);
    mutex_.reset(::CreateMutexW(nullptr, FALSE, name.c_str()));
    if (mutex_) {
      const DWORD wait = ::WaitForSingleObject(mutex_.get(), 2000);
      locked_ = (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED);
    }
  }
  ~ScopedLayoutFileLock() {
    if (locked_ && mutex_) ::ReleaseMutex(mutex_.get());
  }
  ScopedLayoutFileLock(const ScopedLayoutFileLock&) = delete;
  ScopedLayoutFileLock& operator=(const ScopedLayoutFileLock&) = delete;

 private:
  win32::UniqueHandle mutex_;
  bool locked_ = false;
};

inline bool SaveLayoutToPath(const std::filesystem::path& path, const std::vector<RECT>& tiles,
                             std::wstring_view lock_key) {
  if (tiles.empty()) return false;
  ScopedLayoutFileLock lock(lock_key.empty() ? L"default" : lock_key);
  std::error_code error;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), error);
  const std::wstring pending =
      path.wstring() + L"." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";
  {
    std::ofstream out(pending, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "[layout]\nversion=2\n";
    for (const RECT& r : tiles) {
      out << "tile=" << r.left << "," << r.top << "," << (r.right - r.left) << ","
          << (r.bottom - r.top) << "\n";
    }
    out.close();
    if (!out) {
      std::filesystem::remove(pending, error);
      return false;
    }
  }
  if (::MoveFileExW(pending.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
    std::filesystem::remove(pending, error);
    return false;
  }
  return true;
}

inline bool SaveLayout(const std::vector<RECT>& tiles, std::wstring_view layout_key) {
  return SaveLayoutToPath(LayoutFilePath(std::filesystem::path(win32::GetLocalAppDataPath()),
                                         layout_key),
                          tiles, layout_key);
}

inline bool LoadSavedLayoutFromPath(const std::filesystem::path& path, std::vector<RECT>* tiles,
                                    bool& legacy) {
  if (tiles == nullptr) return false;
  std::vector<IniSection> sections;
  if (!LoadIniDocument(path.wstring(), &sections)) return false;
  legacy = IniGetValue(sections, L"layout", L"version").empty();
  const auto values = IniGetAllValues(sections, L"layout", L"tile");
  bool loaded = false;
  for (const std::wstring& value : values) {
    int x = 0, y = 0, w = 0, h = 0;
    if (::swscanf_s(value.c_str(), L"%d,%d,%d,%d", &x, &y, &w, &h) == 4 &&
        CaptureTileConfig{x, y, w, h}.valid()) {
      tiles->push_back(RECT{x, y, x + w, y + h});
      loaded = true;
    }
  }
  return loaded;
}

inline bool LoadSavedLayout(std::vector<RECT>* tiles, std::wstring_view layout_key, bool& legacy) {
  return LoadSavedLayoutFromPath(
      LayoutFilePath(std::filesystem::path(win32::GetLocalAppDataPath()), layout_key), tiles,
      legacy);
}

inline bool LoadSavedWindowPositionFromPath(const std::filesystem::path& path, RECT* rect) {
  if (rect == nullptr) return false;
  std::wstring text;
  if (!ReadTextFileLimited(path.wstring(), &text, 4096)) return false;
  long long x = 0, y = 0, w = 0, h = 0;
  if (::swscanf_s(text.c_str(), L"%lld %lld %lld %lld", &x, &y, &w, &h) != 4) return false;
  if (w <= 0 || h <= 0) return false;
  *rect = RECT{static_cast<LONG>(x), static_cast<LONG>(y), static_cast<LONG>(x + w),
               static_cast<LONG>(y + h)};
  return true;
}

inline bool LoadSavedWindowPosition(std::wstring_view layout_key, RECT* rect) {
  return LoadSavedWindowPositionFromPath(
      WindowPositionFilePath(std::filesystem::path(win32::GetLocalAppDataPath()), layout_key),
      rect);
}

inline bool SaveSavedWindowPositionToPath(const std::filesystem::path& path, const RECT& rect,
                                          std::wstring_view lock_key) {
  ScopedLayoutFileLock lock(std::wstring(L"pos_") +
                            std::wstring(lock_key.empty() ? L"default" : lock_key));
  std::error_code error;
  if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), error);
  const std::wstring pending =
      path.wstring() + L"." + std::to_wstring(::GetCurrentProcessId()) + L".tmp";
  {
    std::ofstream out(pending, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << rect.left << ' ' << rect.top << ' ' << (rect.right - rect.left) << ' '
        << (rect.bottom - rect.top) << '\n';
    out.close();
    if (!out) {
      std::filesystem::remove(pending, error);
      return false;
    }
  }
  if (::MoveFileExW(pending.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == FALSE) {
    std::filesystem::remove(pending, error);
    return false;
  }
  return true;
}

inline bool SaveSavedWindowPosition(std::wstring_view layout_key, const RECT& rect) {
  return SaveSavedWindowPositionToPath(
      WindowPositionFilePath(std::filesystem::path(win32::GetLocalAppDataPath()), layout_key),
      rect, layout_key);
}

}  // namespace wlp::app
