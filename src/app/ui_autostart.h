// UI startup-argument parsing and HKCU Run autostart management.
#pragma once

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include "app/ui_control_state.h"
#include "common/win32_util.h"

namespace wlp::app {

inline constexpr wchar_t kAutostartRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
inline constexpr wchar_t kAutostartRunValueName[] = L"Galatea";

inline std::vector<std::wstring> CommandLineArguments() {
  std::vector<std::wstring> arguments;
  int count = 0;
  wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &count);
  if (argv == nullptr) return arguments;
  for (int index = 1; index < count; ++index) arguments.emplace_back(argv[index]);
  ::LocalFree(argv);
  return arguments;
}

inline bool HasArgument(const std::vector<std::wstring>& arguments, const wchar_t* name) {
  return std::any_of(arguments.begin(), arguments.end(),
                     [name](const std::wstring& argument) {
                       return _wcsicmp(argument.c_str(), name) == 0;
                     });
}

inline bool GetArgumentValue(const std::vector<std::wstring>& arguments, const wchar_t* name,
                             std::wstring* value, bool* present) {
  if (present != nullptr) *present = false;
  for (size_t index = 0; index < arguments.size(); ++index) {
    const std::wstring& argument = arguments[index];
    if (_wcsicmp(argument.c_str(), name) == 0) {
      if (present != nullptr) *present = true;
      if (value != nullptr && index + 1 < arguments.size()) {
        *value = arguments[index + 1];
      }
      return true;
    }
    const size_t name_length = wcslen(name);
    if (argument.size() > name_length && _wcsnicmp(argument.c_str(), name, name_length) == 0 &&
        argument[name_length] == L'=') {
      if (present != nullptr) *present = true;
      if (value != nullptr) *value = argument.substr(name_length + 1);
      return true;
    }
  }
  return false;
}

inline std::wstring AutostartCommand() {
  HKEY key = nullptr;
  if (::RegOpenKeyExW(HKEY_CURRENT_USER, kAutostartRunKey, 0, KEY_QUERY_VALUE, &key) !=
      ERROR_SUCCESS) {
    return {};
  }
  wchar_t value[1024]{};
  DWORD size = sizeof(value);
  DWORD type = 0;
  const LONG result = ::RegQueryValueExW(key, kAutostartRunValueName, nullptr, &type,
                                         reinterpret_cast<LPBYTE>(value), &size);
  ::RegCloseKey(key);
  return result == ERROR_SUCCESS && type == REG_SZ && value[0] != L'\0' &&
                 value[std::size(value) - 1] == L'\0'
             ? std::wstring(value)
             : std::wstring();
}

inline bool IsAutostartEnabled() { return !AutostartCommand().empty(); }

inline StartupMode ResolveStartupMode(const std::vector<std::wstring>& arguments) {
  if (!HasArgument(arguments, L"--hidden") || arguments.size() > 2) return StartupMode::Manual;
  const bool startup = HasArgument(arguments, L"--startup");
  if (arguments.size() != (startup ? 2u : 1u)) return StartupMode::Manual;
  std::wstring run = AutostartCommand();
  if (run.empty()) return StartupMode::Manual;

  wchar_t module[1024]{};
  const DWORD module_length =
      ::GetModuleFileNameW(nullptr, module, static_cast<DWORD>(std::size(module)));
  if (module_length == 0 || module_length >= std::size(module)) return StartupMode::Manual;
  int count = 0;
  wchar_t** command = ::CommandLineToArgvW(run.c_str(), &count);
  if (command == nullptr) return StartupMode::Manual;
  const bool registered_hidden =
      count >= 2 && EqualNoCase(module, command[0]) && EqualNoCase(command[1], L"--hidden");
  const bool registered_startup =
      registered_hidden && count == 3 && EqualNoCase(command[2], L"--startup");
  ::LocalFree(command);
  return GetStartupMode(true, startup, registered_startup, registered_hidden && count == 2);
}

inline bool SetAutostartEnabled(bool enabled) {
  HKEY key = nullptr;
  if (::RegCreateKeyExW(HKEY_CURRENT_USER, kAutostartRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr,
                        &key, nullptr) != ERROR_SUCCESS) {
    return false;
  }
  LONG result = ERROR_SUCCESS;
  if (enabled) {
    const std::wstring command =
        L"\"" + win32::GetModuleDirectory() + L"\\Galatea.exe\" --hidden --startup";
    result = ::RegSetValueExW(key, kAutostartRunValueName, 0, REG_SZ,
                              reinterpret_cast<const BYTE*>(command.c_str()),
                              static_cast<DWORD>((command.size() + 1) * sizeof(wchar_t)));
  } else {
    result = ::RegDeleteValueW(key, kAutostartRunValueName);
    if (result == ERROR_FILE_NOT_FOUND) result = ERROR_SUCCESS;
  }
  ::RegCloseKey(key);
  return result == ERROR_SUCCESS;
}

}  // namespace wlp::app
