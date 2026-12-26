// Small Win32 helpers: version/build probing, UTF-8 conversion, monitor
// enumeration, DPI awareness, console output, path helpers.
#pragma once

#include <windows.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/error.h"

namespace wlp::win32 {

struct VersionInfo {
  uint32_t major = 0;
  uint32_t minor = 0;
  uint32_t build = 0;
  uint32_t revision = 0;

  [[nodiscard]] bool known() const noexcept { return build != 0; }
  [[nodiscard]] std::wstring ToString() const;
};

// RtlGetVersion based detection (not subject to the GetVersionEx manifest lie).
[[nodiscard]] VersionInfo GetOsVersion() noexcept;

// True when user32 exports the given symbol (e.g. GetCurrentMonitorTopologyId).
[[nodiscard]] bool HasUser32Export(const char* export_name) noexcept;

[[nodiscard]] std::wstring Utf8ToWide(std::string_view text);
[[nodiscard]] std::string WideToUtf8(std::wstring_view text);

[[nodiscard]] std::wstring FormatWin32Message(DWORD code);
[[nodiscard]] std::wstring FormatHresult(HRESULT hr);
[[nodiscard]] std::wstring HresultToHex(HRESULT hr);

[[nodiscard]] std::wstring GetEnv(const wchar_t* name);
[[nodiscard]] std::wstring GetLocalAppDataPath();
[[nodiscard]] std::wstring GetTempDirectory();
[[nodiscard]] std::wstring GetModulePath();
[[nodiscard]] std::wstring GetModuleDirectory();
[[nodiscard]] std::wstring GetCommandLineText();
[[nodiscard]] std::wstring ExpandEnvironment(std::wstring_view text);

struct MonitorInfo {
  RECT rect{};      // physical pixels, virtual-screen coordinates
  RECT work{};      // physical pixels
  bool primary = false;
  std::wstring device_name;
  std::wstring stable_id;  // hardware/interface ID (stable across hotplug/reordering)
};

[[nodiscard]] std::vector<MonitorInfo> EnumerateMonitors();
// Resolves stable_id first (when non-empty), else index (< 0 = primary).
// Returns -1 when no match is found.
[[nodiscard]] int32_t FindMonitorIndex(const std::vector<MonitorInfo>& monitors, int32_t index,
                                       std::wstring_view stable_id = {});
// index < 0 selects the primary monitor; index >= 0 is the sorted enumeration
// order (left-to-right, top-to-bottom).
[[nodiscard]] Result<MonitorInfo> PickMonitor(int32_t index);
[[nodiscard]] Result<MonitorInfo> PickMonitor(int32_t index, std::wstring_view stable_id,
                                              bool fallback_to_primary = false);

// Must be called before any window/monitor query. Safe to call twice.
[[nodiscard]] bool EnablePerMonitorV2DpiAwareness() noexcept;

// Converts a screen-space rect to a child window's client coordinates.
[[nodiscard]] RECT ScreenRectToClientRect(HWND parent, const RECT& screen_rect) noexcept;
[[nodiscard]] RECT ClientRectToScreenRect(HWND parent, const RECT& client_rect) noexcept;

// Direct children in z-order, topmost first (GetWindow GW_CHILD/GW_HWNDNEXT).
[[nodiscard]] std::vector<HWND> GetDirectChildrenTopToBottom(HWND parent);

[[nodiscard]] std::wstring RectToString(const RECT& rect);

// Creates the directory chain (SHCreateDirectoryExW).
[[nodiscard]] Status EnsureDirectoryExists(std::wstring_view path);

enum class ConsoleStream { Out, Err };
void ConsoleWrite(std::wstring_view text, ConsoleStream stream = ConsoleStream::Out);
void ConsoleWriteLine(std::wstring_view text, ConsoleStream stream = ConsoleStream::Out);

}  // namespace wlp::win32
