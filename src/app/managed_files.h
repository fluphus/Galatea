// Managed-host runtime registry paths, stale crash-artifact pruning, and
// cross-host process helpers (audio-duck exclusions for Wallpaper Engine and
// sibling Galatea hosts).
#pragma once

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#include "app/game_window.h"
#include "common/win32_raii.h"
#include "common/win32_util.h"

namespace wlp::app {

inline std::filesystem::path ManagedGameFile(const std::filesystem::path& data_dir,
                                             DWORD host_pid) {
  return data_dir / L"managed" / (L"host-" + std::to_wstring(host_pid) + L".txt");
}

inline std::filesystem::path ManagedGameFile(DWORD host_pid) {
  return ManagedGameFile(std::filesystem::path(win32::GetLocalAppDataPath()), host_pid);
}

inline std::filesystem::path HotkeyStatusFile(const std::filesystem::path& data_dir,
                                              DWORD host_pid) {
  return data_dir / (L"hotkey-status-" + std::to_wstring(host_pid) + L".txt");
}

inline std::filesystem::path HotkeyStatusFile(DWORD host_pid) {
  return HotkeyStatusFile(std::filesystem::path(win32::GetLocalAppDataPath()), host_pid);
}

inline std::filesystem::path AudioStateFile(const std::filesystem::path& data_dir, DWORD pid,
                                            uint64_t created) {
  return data_dir / L"managed" /
         (L"audio-" + std::to_wstring(pid) + L"-" + std::to_wstring(created) + L".json");
}

inline std::filesystem::path AudioStateFile(const CaptureWindowIdentity& target) {
  return AudioStateFile(std::filesystem::path(win32::GetLocalAppDataPath()), target.pid,
                        target.created);
}

inline std::filesystem::path UiAudioStateFile(const std::filesystem::path& data_dir) {
  return data_dir / L"managed" / L"ui-audio-restore.json";
}

inline bool ParsePrefixedPid(std::wstring_view name, std::wstring_view prefix,
                             std::wstring_view suffix, DWORD* out_pid) {
  if (out_pid == nullptr || !name.starts_with(prefix) || !name.ends_with(suffix)) return false;
  name.remove_prefix(prefix.size());
  name.remove_suffix(suffix.size());
  if (name.empty() || name.size() > 10 || name.find_first_not_of(L"0123456789") != name.npos) {
    return false;
  }
  const unsigned long long number = std::wcstoull(std::wstring(name).c_str(), nullptr, 10);
  if (number == 0 || number > MAXDWORD) return false;
  *out_pid = static_cast<DWORD>(number);
  return true;
}

inline bool ParseProcessJournalFileName(std::wstring_view name, std::wstring_view prefix,
                                        std::wstring_view suffix, DWORD* out_pid,
                                        uint64_t* out_created) {
  if (!name.starts_with(prefix) || !name.ends_with(suffix)) return false;
  name.remove_prefix(prefix.size());
  name.remove_suffix(suffix.size());
  const size_t first_dash = name.find(L'-');
  if (first_dash == name.npos || first_dash == 0) return false;
  const std::wstring_view pid_part = name.substr(0, first_dash);
  std::wstring_view rest = name.substr(first_dash + 1);
  const size_t second_dash = rest.find(L'-');
  const std::wstring_view created_part = second_dash == rest.npos ? rest : rest.substr(0, second_dash);
  if (pid_part.size() > 10 || pid_part.find_first_not_of(L"0123456789") != pid_part.npos ||
      created_part.empty() || created_part.size() > 20 ||
      created_part.find_first_not_of(L"0123456789") != created_part.npos) {
    return false;
  }
  const unsigned long long pid_val = std::wcstoull(std::wstring(pid_part).c_str(), nullptr, 10);
  const unsigned long long created_val =
      std::wcstoull(std::wstring(created_part).c_str(), nullptr, 10);
  if (pid_val == 0 || pid_val > MAXDWORD || created_val == 0) return false;
  if (out_pid) *out_pid = static_cast<DWORD>(pid_val);
  if (out_created) *out_created = created_val;
  return true;
}

enum class ProcessLiveness { Alive, Dead, Unknown };

inline ProcessLiveness CheckProcessLiveness(DWORD pid, uint64_t expected_created = 0) {
  if (pid == 0) return ProcessLiveness::Dead;
  win32::UniqueHandle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE,
                                            pid));
  if (!process) {
    const DWORD err = ::GetLastError();
    if (err == ERROR_ACCESS_DENIED) return ProcessLiveness::Unknown;
    return ProcessLiveness::Dead;
  }
  if (::WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) return ProcessLiveness::Dead;
  if (expected_created != 0) {
    FILETIME created{}, exited{}, kernel{}, user{};
    if (::GetProcessTimes(process.get(), &created, &exited, &kernel, &user)) {
      const uint64_t actual =
          (static_cast<uint64_t>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
      if (actual != expected_created) return ProcessLiveness::Dead;
    }
  }
  return ProcessLiveness::Alive;
}

struct ManagedHostRecord {
  DWORD host_pid = 0;
  HWND game_hwnd = nullptr;
  DWORD game_pid = 0;
  uint64_t game_created = 0;
  uint64_t host_created = 0;
  std::wstring layout_key;
};

inline bool ReadManagedHostRecord(const std::filesystem::path& path, ManagedHostRecord* out) {
  if (out == nullptr) return false;
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || std::filesystem::file_size(path, ec) > 4096) {
    return false;
  }
  ManagedHostRecord record;
  if (!ParsePrefixedPid(path.filename().wstring(), L"host-", L".txt", &record.host_pid)) {
    return false;
  }
  std::ifstream in(path);
  if (!in) return false;
  for (std::string line; std::getline(in, line);) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.starts_with("hwnd=0x")) {
      const auto raw = std::strtoull(line.c_str() + 7, nullptr, 16);
      record.game_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(raw));
    } else if (line.starts_with("pid=")) {
      record.game_pid = static_cast<DWORD>(std::strtoull(line.c_str() + 4, nullptr, 10));
    } else if (line.starts_with("created=")) {
      record.game_created = std::strtoull(line.c_str() + 8, nullptr, 10);
    } else if (line.starts_with("host_created=")) {
      record.host_created = std::strtoull(line.c_str() + 13, nullptr, 10);
    } else if (line.starts_with("layout_key=")) {
      record.layout_key = win32::Utf8ToWide(std::string_view(line).substr(11));
    }
  }
  in.close();
  *out = std::move(record);
  return true;
}

// Removes stale crash-leftover runtime files whose owning host or target
// process has demonstrably exited. Conservative on ACCESS_DENIED (Unknown).
inline size_t PruneStaleManagedFiles(const std::filesystem::path& data_dir) {
  size_t pruned = 0;
  std::error_code ec;
  const DWORD self_pid = ::GetCurrentProcessId();
  const auto managed_dir = data_dir / L"managed";

  // 1. Prune managed/host-<PID>.txt, orphaned original-*, and orphaned audio-*
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(managed_dir, ec); !ec && it != end; it.increment(ec)) {
    const auto path = it->path();
    const std::wstring name = path.filename().wstring();
    DWORD pid = 0;
    uint64_t created = 0;
    if (ParsePrefixedPid(name, L"host-", L".txt", &pid)) {
      if (pid == self_pid) continue;
      ManagedHostRecord rec;
      uint64_t host_created = 0;
      if (ReadManagedHostRecord(path, &rec)) host_created = rec.host_created;
      if (CheckProcessLiveness(pid, host_created) == ProcessLiveness::Dead) {
        std::error_code rm_ec;
        if (std::filesystem::remove(path, rm_ec) && !rm_ec) ++pruned;
      }
      continue;
    }
    if (ParseProcessJournalFileName(name, L"original-", L".txt", &pid, &created) ||
        ParseProcessJournalFileName(name, L"audio-", L".json", &pid, &created)) {
      if (CheckProcessLiveness(pid, created) == ProcessLiveness::Dead) {
        std::error_code rm_ec;
        if (std::filesystem::remove(path, rm_ec) && !rm_ec) ++pruned;
      }
    }
  }

  // 2. Prune top-level hotkey-status-<PID>.txt
  ec.clear();
  for (std::filesystem::directory_iterator it(data_dir, ec); !ec && it != end; it.increment(ec)) {
    const auto path = it->path();
    const std::wstring name = path.filename().wstring();
    DWORD pid = 0;
    if (ParsePrefixedPid(name, L"hotkey-status-", L".txt", &pid)) {
      if (pid == self_pid) continue;
      if (CheckProcessLiveness(pid) == ProcessLiveness::Dead) {
        std::error_code rm_ec;
        if (std::filesystem::remove(path, rm_ec) && !rm_ec) ++pruned;
      }
    }
  }
  return pruned;
}

// Collects game PIDs managed by other live Galatea hosts so --audio-duck does
// not treat a second Galatea wallpaper game as an external audio source.
inline std::vector<uint32_t> CollectManagedGamePids(const std::filesystem::path& data_dir,
                                                    DWORD exclude_game_pid = 0) {
  std::vector<uint32_t> pids;
  std::error_code ec;
  const auto managed_dir = data_dir / L"managed";
  const std::filesystem::directory_iterator end;
  for (std::filesystem::directory_iterator it(managed_dir, ec); !ec && it != end; it.increment(ec)) {
    ManagedHostRecord rec;
    if (!ReadManagedHostRecord(it->path(), &rec)) continue;
    if (rec.game_pid == 0 || rec.game_pid == exclude_game_pid) continue;
    if (CheckProcessLiveness(rec.host_pid, rec.host_created) == ProcessLiveness::Dead) continue;
    if (std::find(pids.begin(), pids.end(), rec.game_pid) == pids.end()) {
      pids.push_back(rec.game_pid);
    }
  }
  return pids;
}

// Resolves PIDs whose executable basename matches any entry in names (case-insensitive).
// Used by --audio-duck to ignore Wallpaper Engine and user-configured background apps.
inline std::vector<uint32_t> ResolveProcessIdsByExeNames(const std::vector<std::wstring>& names) {
  std::vector<uint32_t> pids;
  if (names.empty()) return pids;
  win32::UniqueHandle snap(::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
  if (!snap || snap.get() == INVALID_HANDLE_VALUE) return pids;
  PROCESSENTRY32W entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL ok = ::Process32FirstW(snap.get(), &entry); ok;
       ok = ::Process32NextW(snap.get(), &entry)) {
    const std::wstring_view exe(entry.szExeFile);
    for (const std::wstring& wanted : names) {
      if (!wanted.empty() &&
          ::CompareStringOrdinal(exe.data(), static_cast<int>(exe.size()), wanted.data(),
                                 static_cast<int>(wanted.size()), TRUE) == CSTR_EQUAL) {
        pids.push_back(entry.th32ProcessID);
        break;
      }
    }
  }
  return pids;
}

}  // namespace wlp::app
