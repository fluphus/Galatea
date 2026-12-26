#include "common/win32_util.h"

#include <dxgi.h>
#include <shlobj.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <format>
#include <string>

namespace wlp::win32 {

namespace {

// RTL_OSVERSIONINFOW layout; declared locally to avoid winternl.h / ntdll.lib.
struct RtlOsVersionInfoW {
  ULONG os_version_info_size;
  ULONG major_version;
  ULONG minor_version;
  ULONG build_number;
  ULONG platform_id;
  wchar_t csd_version[128];
};

using RtlGetVersionFn = LONG(WINAPI*)(RtlOsVersionInfoW*);

std::wstring TrimTrailingWhitespace(std::wstring text) {
  while (!text.empty()) {
    const wchar_t ch = text.back();
    if (ch == L'\r' || ch == L'\n' || ch == L' ' || ch == L'\t') {
      text.pop_back();
    } else {
      break;
    }
  }
  return text;
}

const wchar_t* KnownHresultText(HRESULT hr) noexcept {
  switch (hr) {
    case S_OK:
      return L"S_OK";
    case E_ACCESSDENIED:
      return L"E_ACCESSDENIED";
    case E_INVALIDARG:
      return L"E_INVALIDARG";
    case E_OUTOFMEMORY:
      return L"E_OUTOFMEMORY";
    case E_NOTIMPL:
      return L"E_NOTIMPL";
    case E_FAIL:
      return L"E_FAIL";
    case E_UNEXPECTED:
      return L"E_UNEXPECTED";
    case E_POINTER:
      return L"E_POINTER";
    case E_NOINTERFACE:
      return L"E_NOINTERFACE";
    case DXGI_ERROR_DEVICE_REMOVED:
      return L"DXGI_ERROR_DEVICE_REMOVED";
    case DXGI_ERROR_DEVICE_RESET:
      return L"DXGI_ERROR_DEVICE_RESET";
    case DXGI_ERROR_DEVICE_HUNG:
      return L"DXGI_ERROR_DEVICE_HUNG";
    case DXGI_ERROR_INVALID_CALL:
      return L"DXGI_ERROR_INVALID_CALL";
    case DXGI_ERROR_WAIT_TIMEOUT:
      return L"DXGI_ERROR_WAIT_TIMEOUT";
    case DXGI_ERROR_NOT_CURRENTLY_AVAILABLE:
      return L"DXGI_ERROR_NOT_CURRENTLY_AVAILABLE";
    case DXGI_ERROR_UNSUPPORTED:
      return L"DXGI_ERROR_UNSUPPORTED";
    case DXGI_ERROR_SDK_COMPONENT_MISSING:
      return L"DXGI_ERROR_SDK_COMPONENT_MISSING";
    case DCOMPOSITION_ERROR_WINDOW_ALREADY_COMPOSED:
      return L"DCOMPOSITION_ERROR_WINDOW_ALREADY_COMPOSED";
    case DCOMPOSITION_ERROR_SURFACE_BEING_RENDERED:
      return L"DCOMPOSITION_ERROR_SURFACE_BEING_RENDERED";
    case DCOMPOSITION_ERROR_SURFACE_NOT_BEING_RENDERED:
      return L"DCOMPOSITION_ERROR_SURFACE_NOT_BEING_RENDERED";
    default:
      return nullptr;
  }
}

}  // namespace

VersionInfo GetOsVersion() noexcept {
  VersionInfo info{};
  HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
  if (ntdll == nullptr) {
    return info;
  }
  const auto rtl_get_version =
      reinterpret_cast<RtlGetVersionFn>(::GetProcAddress(ntdll, "RtlGetVersion"));
  if (rtl_get_version == nullptr) {
    return info;
  }
  RtlOsVersionInfoW osvi{};
  osvi.os_version_info_size = sizeof(osvi);
  if (rtl_get_version(&osvi) != 0) {
    return info;
  }
  info.major = osvi.major_version;
  info.minor = osvi.minor_version;
  info.build = osvi.build_number;
  info.revision = 0;
  return info;
}

std::wstring VersionInfo::ToString() const {
  if (!known()) {
    return L"unknown";
  }
  return std::format(L"{}.{}.{}", major, minor, build);
}

bool HasUser32Export(const char* export_name) noexcept {
  HMODULE user32 = ::GetModuleHandleW(L"user32.dll");
  if (user32 == nullptr || export_name == nullptr) {
    return false;
  }
  return ::GetProcAddress(user32, export_name) != nullptr;
}

std::wstring Utf8ToWide(std::string_view text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                                           static_cast<int>(text.size()), nullptr, 0);
  if (length <= 0) {
    // Invalid UTF-8: fall back to the ANSI code page so diagnostics still work.
    const int fallback = ::MultiByteToWideChar(CP_ACP, 0, text.data(),
                                               static_cast<int>(text.size()), nullptr, 0);
    if (fallback <= 0) {
      return {};
    }
    std::wstring out(static_cast<size_t>(fallback), L'\0');
    ::MultiByteToWideChar(CP_ACP, 0, text.data(), static_cast<int>(text.size()), out.data(),
                          fallback);
    return out;
  }
  std::wstring out(static_cast<size_t>(length), L'\0');
  ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(),
                        static_cast<int>(text.size()), out.data(), length);
  return out;
}

std::string WideToUtf8(std::wstring_view text) {
  if (text.empty()) {
    return {};
  }
  const int length = ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                           nullptr, 0, nullptr, nullptr);
  if (length <= 0) {
    return {};
  }
  std::string out(static_cast<size_t>(length), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length,
                        nullptr, nullptr);
  return out;
}

std::wstring FormatWin32Message(DWORD code) {
  LPWSTR buffer = nullptr;
  const DWORD chars = ::FormatMessageW(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, code, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
  std::wstring message;
  if (chars != 0 && buffer != nullptr) {
    message.assign(buffer, chars);
    ::LocalFree(buffer);
  }
  return TrimTrailingWhitespace(std::move(message));
}

std::wstring FormatHresult(HRESULT hr) {
  const wchar_t* known = KnownHresultText(hr);
  std::wstring message = FormatWin32Message(static_cast<DWORD>(hr));
  if (message.empty() && HRESULT_FACILITY(hr) == FACILITY_WIN32) {
    message = FormatWin32Message(static_cast<DWORD>(HRESULT_CODE(hr)));
  }
  std::wstring out = HresultToHex(hr);
  if (known != nullptr) {
    out.append(L" ");
    out.append(known);
  }
  if (!message.empty()) {
    out.append(L": ");
    out.append(message);
  }
  return out;
}

std::wstring HresultToHex(HRESULT hr) {
  return std::format(L"0x{:08X}", static_cast<uint32_t>(hr));
}

std::wstring GetEnv(const wchar_t* name) {
  if (name == nullptr || *name == L'\0') {
    return {};
  }
  const DWORD required = ::GetEnvironmentVariableW(name, nullptr, 0);
  if (required == 0) {
    return {};
  }
  std::wstring value(static_cast<size_t>(required), L'\0');
  const DWORD written = ::GetEnvironmentVariableW(name, value.data(), required);
  if (written == 0) {
    return {};
  }
  value.resize(static_cast<size_t>(written));
  return value;
}

std::wstring GetLocalAppDataPath() {
  std::wstring base = GetEnv(L"LOCALAPPDATA");
  if (base.empty()) {
    wchar_t* known = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &known)) &&
        known != nullptr) {
      base.assign(known);
      ::CoTaskMemFree(known);
    }
  }
  if (base.empty()) {
    base = GetTempDirectory();
  }
  while (!base.empty() && (base.back() == L'\\' || base.back() == L'/')) {
    base.pop_back();
  }
  if (!base.empty()) {
    base.push_back(L'\\');
  }
  base.append(L"Galatea");
  return base;
}

std::wstring GetTempDirectory() {
  wchar_t buffer[MAX_PATH + 1] = {};
  const DWORD length = ::GetTempPathW(MAX_PATH + 1, buffer);
  if (length == 0) {
    return L".";
  }
  std::wstring path(buffer, length);
  while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
    path.pop_back();
  }
  return path;
}

std::wstring GetModulePath() {
  std::wstring path(MAX_PATH, L'\0');
  for (;;) {
    const DWORD length = ::GetModuleFileNameW(nullptr, path.data(),
                                              static_cast<DWORD>(path.size()));
    if (length == 0) {
      return {};
    }
    if (length < path.size()) {
      path.resize(length);
      return path;
    }
    path.resize(path.size() * 2);
  }
}

std::wstring GetModuleDirectory() {
  std::wstring path = GetModulePath();
  const size_t slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return L".";
  }
  return path.substr(0, slash);
}

std::wstring GetCommandLineText() {
  const wchar_t* command_line = ::GetCommandLineW();
  return command_line != nullptr ? std::wstring(command_line) : std::wstring();
}

std::wstring ExpandEnvironment(std::wstring_view text) {
  if (text.empty()) {
    return {};
  }
  std::wstring input(text);
  DWORD required = ::ExpandEnvironmentStringsW(input.c_str(), nullptr, 0);
  if (required == 0) {
    return input;
  }
  std::wstring expanded(static_cast<size_t>(required), L'\0');
  const DWORD written = ::ExpandEnvironmentStringsW(input.c_str(), expanded.data(), required);
  if (written == 0 || written > required) {
    return input;
  }
  expanded.resize(static_cast<size_t>(written - 1));
  return expanded;
}

namespace {

std::wstring ResolveMonitorStableId(const wchar_t* device_name) {
  if (device_name == nullptr || *device_name == L'\0') return {};
  DISPLAY_DEVICEW monitor_device{};
  monitor_device.cb = sizeof(monitor_device);
  if (::EnumDisplayDevicesW(device_name, 0, &monitor_device, EDD_GET_DEVICE_INTERFACE_NAME) !=
          FALSE &&
      monitor_device.DeviceID[0] != L'\0') {
    return monitor_device.DeviceID;
  }
  monitor_device = {};
  monitor_device.cb = sizeof(monitor_device);
  if (::EnumDisplayDevicesW(device_name, 0, &monitor_device, 0) != FALSE &&
      monitor_device.DeviceID[0] != L'\0') {
    return monitor_device.DeviceID;
  }
  return device_name;
}

BOOL CALLBACK EnumMonitorProc(HMONITOR monitor, HDC /*hdc*/, LPRECT /*rect*/, LPARAM lparam) {
  auto* monitors = reinterpret_cast<std::vector<MonitorInfo>*>(lparam);
  if (monitors == nullptr) {
    return FALSE;
  }
  MONITORINFOEXW info{};
  info.cbSize = sizeof(info);
  if (::GetMonitorInfoW(monitor, &info) == FALSE) {
    return TRUE;
  }
  MonitorInfo entry;
  entry.rect = info.rcMonitor;
  entry.work = info.rcWork;
  entry.primary = (info.dwFlags & MONITORINFOF_PRIMARY) != 0;
  entry.device_name = info.szDevice;
  entry.stable_id = ResolveMonitorStableId(info.szDevice);
  monitors->push_back(std::move(entry));
  return TRUE;
}

}  // namespace

std::vector<MonitorInfo> EnumerateMonitors() {
  std::vector<MonitorInfo> monitors;
  ::EnumDisplayMonitors(nullptr, nullptr, &EnumMonitorProc,
                        reinterpret_cast<LPARAM>(&monitors));
  std::sort(monitors.begin(), monitors.end(), [](const MonitorInfo& a, const MonitorInfo& b) {
    if (a.rect.left != b.rect.left) {
      return a.rect.left < b.rect.left;
    }
    if (a.rect.top != b.rect.top) {
      return a.rect.top < b.rect.top;
    }
    return a.device_name < b.device_name;
  });
  return monitors;
}

int32_t FindMonitorIndex(const std::vector<MonitorInfo>& monitors, int32_t index,
                         std::wstring_view stable_id) {
  if (monitors.empty()) return -1;
  if (!stable_id.empty()) {
    for (size_t i = 0; i < monitors.size(); ++i) {
      if (!monitors[i].stable_id.empty() &&
          ::CompareStringOrdinal(monitors[i].stable_id.data(),
                                 static_cast<int>(monitors[i].stable_id.size()),
                                 stable_id.data(), static_cast<int>(stable_id.size()),
                                 TRUE) == CSTR_EQUAL) {
        return static_cast<int32_t>(i);
      }
    }
    for (size_t i = 0; i < monitors.size(); ++i) {
      if (!monitors[i].device_name.empty() &&
          ::CompareStringOrdinal(monitors[i].device_name.data(),
                                 static_cast<int>(monitors[i].device_name.size()),
                                 stable_id.data(), static_cast<int>(stable_id.size()),
                                 TRUE) == CSTR_EQUAL) {
        return static_cast<int32_t>(i);
      }
    }
    return -1;
  }
  if (index < 0) {
    for (size_t i = 0; i < monitors.size(); ++i) {
      if (monitors[i].primary) return static_cast<int32_t>(i);
    }
    return 0;
  }
  const auto position = static_cast<size_t>(index);
  return position < monitors.size() ? index : -1;
}

Result<MonitorInfo> PickMonitor(int32_t index) {
  return PickMonitor(index, {}, false);
}

Result<MonitorInfo> PickMonitor(int32_t index, std::wstring_view stable_id,
                                bool fallback_to_primary) {
  const std::vector<MonitorInfo> monitors = EnumerateMonitors();
  if (monitors.empty()) {
    return Error::FromWin32(ERROR_NOT_FOUND, L"PickMonitor: no monitors");
  }
  const int32_t matched = FindMonitorIndex(monitors, index, stable_id);
  if (matched >= 0 && static_cast<size_t>(matched) < monitors.size()) {
    return monitors[static_cast<size_t>(matched)];
  }
  if (fallback_to_primary) {
    for (const MonitorInfo& monitor : monitors) {
      if (monitor.primary) return monitor;
    }
    return monitors.front();
  }
  return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_INDEX)),
               L"PickMonitor: monitor index out of range",
               std::format(L"index={}, monitors={}", index, monitors.size()));
}

bool EnablePerMonitorV2DpiAwareness() noexcept {
  ::SetLastError(ERROR_SUCCESS);
  if (::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE) {
    return true;
  }
  // ERROR_ACCESS_DENIED means the manifest already set awareness; that is fine.
  if (::GetLastError() == ERROR_ACCESS_DENIED) {
    return true;
  }
  // Last resort: system DPI awareness (still better than virtualization).
  return ::SetProcessDPIAware() != FALSE;
}

RECT ScreenRectToClientRect(HWND parent, const RECT& screen_rect) noexcept {
  POINT points[2] = {{screen_rect.left, screen_rect.top}, {screen_rect.right, screen_rect.bottom}};
  if (parent != nullptr) {
    ::MapWindowPoints(HWND_DESKTOP, parent, points, 2);
  }
  return RECT{points[0].x, points[0].y, points[1].x, points[1].y};
}

RECT ClientRectToScreenRect(HWND parent, const RECT& client_rect) noexcept {
  POINT points[2] = {{client_rect.left, client_rect.top}, {client_rect.right, client_rect.bottom}};
  if (parent != nullptr) {
    ::MapWindowPoints(parent, HWND_DESKTOP, points, 2);
  }
  return RECT{points[0].x, points[0].y, points[1].x, points[1].y};
}

std::vector<HWND> GetDirectChildrenTopToBottom(HWND parent) {
  std::vector<HWND> children;
  if (parent == nullptr) {
    return children;
  }
  HWND child = ::GetWindow(parent, GW_CHILD);
  while (child != nullptr) {
    children.push_back(child);
    child = ::GetWindow(child, GW_HWNDNEXT);
  }
  return children;
}

std::wstring RectToString(const RECT& rect) {
  return std::format(L"({},{} {}x{})", rect.left, rect.top, rect.right - rect.left,
                     rect.bottom - rect.top);
}

Status EnsureDirectoryExists(std::wstring_view path) {
  if (path.empty()) {
    return Status(Error::FromWin32(ERROR_INVALID_PARAMETER, L"EnsureDirectoryExists"));
  }
  std::wstring normalized(path);
  const int result = ::SHCreateDirectoryExW(nullptr, normalized.c_str(), nullptr);
  if (result == ERROR_SUCCESS || result == ERROR_ALREADY_EXISTS || result == ERROR_FILE_EXISTS) {
    return Status::Ok();
  }
  return Status(Error::FromWin32(static_cast<DWORD>(result), L"SHCreateDirectoryExW"));
}

namespace {

HANDLE ConsoleHandle(ConsoleStream stream) noexcept {
  return ::GetStdHandle(stream == ConsoleStream::Err ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
}

}  // namespace

void ConsoleWrite(std::wstring_view text, ConsoleStream stream) {
  const HANDLE handle = ConsoleHandle(stream);
  if (handle == nullptr || handle == INVALID_HANDLE_VALUE) {
    return;
  }
  if (text.empty()) {
    return;
  }
  DWORD mode = 0;
  if (::GetConsoleMode(handle, &mode) != FALSE) {
    DWORD written = 0;
    ::WriteConsoleW(handle, text.data(), static_cast<DWORD>(text.size()), &written, nullptr);
    return;
  }
  const std::string utf8 = WideToUtf8(text);
  if (utf8.empty()) {
    return;
  }
  DWORD written = 0;
  ::WriteFile(handle, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
}

void ConsoleWriteLine(std::wstring_view text, ConsoleStream stream) {
  std::wstring line(text);
  line.append(L"\r\n");
  ConsoleWrite(line, stream);
}

}  // namespace wlp::win32
