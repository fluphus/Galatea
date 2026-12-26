#pragma once

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>

#include "app/host_controls.h"
#include "interaction/picture_bounds.h"
#include "common/win32_raii.h"

namespace wlp::app {
namespace panel_payload_detail {

static_assert(sizeof(ULONG_PTR) == sizeof(std::uint64_t));
inline constexpr wchar_t kPanelClass[] = L"WlpNativeControlPanel";
inline constexpr wchar_t kDesktopLayerClass[] = L"WlpDesktopHostWindow";
inline constexpr LONG kMaxCanvas = 16384;  // D3D11's 2D texture dimension limit.
inline constexpr unsigned kSequenceBits = 16;
inline constexpr ULONGLONG kPayloadLifetimeMs = 5000;

inline bool HasClass(HWND window, const wchar_t* expected) {
  wchar_t name[64]{};
  return ::GetClassNameW(window, name, 64) != 0 && ::lstrcmpW(name, expected) == 0;
}

inline bool IsPanel(HWND panel) {
  return panel && ::GetAncestor(panel, GA_ROOT) == panel && HasClass(panel, kPanelClass);
}

inline bool CanPublish(HWND panel) {
  return ::GetWindowThreadProcessId(panel, nullptr) == ::GetCurrentThreadId() && IsPanel(panel);
}

inline bool IsLayer(HWND layer, DWORD pid) {
  DWORD owner = 0;
  return pid != 0 && ::GetWindowThreadProcessId(layer, &owner) != 0 && owner == pid &&
         HasClass(layer, kDesktopLayerClass);
}

inline bool ValidCanvas(SIZE canvas) {
  return canvas.cx > 0 && canvas.cy > 0 && canvas.cx <= kMaxCanvas && canvas.cy <= kMaxCanvas;
}

inline bool LayerHasCanvas(HWND layer, SIZE canvas) {
  // Match the physical client dimensions used by the panel's live snapshot.
  WINDOWINFO window{};
  window.cbSize = sizeof(window);
  return ::GetWindowInfo(layer, &window) && window.rcClient.right - window.rcClient.left == canvas.cx &&
         window.rcClient.bottom - window.rcClient.top == canvas.cy;
}

inline ULONG_PTR PackWords(WORD a, WORD b, WORD c = 0, WORD d = 0) {
  return static_cast<ULONG_PTR>(a) | (static_cast<ULONG_PTR>(b) << 16) |
         (static_cast<ULONG_PTR>(c) << 32) | (static_cast<ULONG_PTR>(d) << 48);
}

inline LONG Word(ULONG_PTR value, unsigned index) { return static_cast<WORD>(value >> (index * 16)); }

// D3D11 canvases are at most 16384 px. A reachable picture cannot
// exceed the canvas in size, so all four edges fit in signed 16 bits.
inline ULONG_PTR PackPicture(RECT tile) {
  return PackWords(static_cast<WORD>(tile.left), static_cast<WORD>(tile.top), static_cast<WORD>(tile.right),
                   static_cast<WORD>(tile.bottom));
}

inline RECT UnpackPicture(ULONG_PTR value) {
  const auto edge = [value](unsigned index) {
    return static_cast<LONG>(static_cast<SHORT>(Word(value, index)));
  };
  return {edge(0), edge(1), edge(2), edge(3)};
}

// The HWND region describes only the visible part. Supply the panel with the
// full rectangle when it differs, including the hidden, draggable portion.
inline constexpr wchar_t kFullPicture[] = L"Galatea.FullPicture.1";
inline constexpr wchar_t kSelectedHostPid[] = L"Galatea.Panel.SelectedHostPid.1";
inline void PublishFullPicture(HWND layer, RECT full, RECT visible) {
  if (::EqualRect(&full, &visible))
    ::RemovePropW(layer, kFullPicture);
  else
    ::SetPropW(layer, kFullPicture, reinterpret_cast<HANDLE>(PackPicture(full)));
}

struct Properties {
  explicit Properties(DWORD pid, HostAction action) {
    const std::wstring prefix = L"Galatea.Panel.1." + std::to_wstring(pid) +
                                (action == HostAction::PlacePicture ? L".Picture." : L".Volume.");
    commit = prefix + L"Commit";
    layer = prefix + L"Layer";
    data = prefix + L"Data";
    if (action == HostAction::PlacePicture) canvas = prefix + L"Canvas";
  }

  void Clear(HWND panel) const {
    ::RemovePropW(panel, commit.c_str());
    ::RemovePropW(panel, layer.c_str());
    ::RemovePropW(panel, data.c_str());
    if (!canvas.empty()) ::RemovePropW(panel, canvas.c_str());
  }

  std::wstring commit, layer, data, canvas;
};

inline ULONG_PTR ReadProperty(HWND window, const std::wstring& name) {
  return reinterpret_cast<ULONG_PTR>(::GetPropW(window, name.c_str()));
}

inline bool WriteProperty(HWND window, const std::wstring& name, ULONG_PTR value) {
  return ::SetPropW(window, name.c_str(), reinterpret_cast<HANDLE>(value)) != FALSE;
}

inline ULONG_PTR NextCommit() {
  // The panel window's owner thread is the sole publisher. Include an ordinal
  // so two changes during the same clock tick still have distinct commits.
  thread_local ULONG_PTR previous = 0;
  previous = std::max(::GetTickCount64() << kSequenceBits, previous + 1);
  return previous;
}

inline bool Publish(HWND panel, const Properties& properties, HWND layer,
                    ULONG_PTR data, ULONG_PTR canvas = 0) {
  // Invalidate before writing any field. A concurrent reader may see the
  // previous commit, the new commit, or no commit while it is being written.
  ::RemovePropW(panel, properties.commit.c_str());
  if (ReadProperty(panel, properties.commit) != 0) return false;
  if (WriteProperty(panel, properties.layer, reinterpret_cast<ULONG_PTR>(layer)) &&
      WriteProperty(panel, properties.data, data) &&
      (properties.canvas.empty() || WriteProperty(panel, properties.canvas, canvas)) &&
      WriteProperty(panel, properties.commit, NextCommit())) {
    return true;
  }
  properties.Clear(panel);
  return false;
}

struct Receipt {
  HWND panel = nullptr;
  ULONG_PTR commit = 0;
};

struct Packet {
  ULONG_PTR layer, data, canvas;
};

inline std::optional<Packet> Take(HWND panel, HWND layer, DWORD host_pid, HostAction action,
                                  Receipt& receipt) {
  if (!IsPanel(panel) || !IsLayer(layer, host_pid)) return std::nullopt;
  const Properties properties(host_pid, action);
  const auto commit = ReadProperty(panel, properties.commit);
  const ULONGLONG published = commit >> kSequenceBits;
  const ULONGLONG now = ::GetTickCount64();
  if (!commit || published > now || now - published > kPayloadLifetimeMs ||
      (receipt.panel == panel && commit <= receipt.commit)) {
    return std::nullopt;
  }
  const Packet packet{ReadProperty(panel, properties.layer), ReadProperty(panel, properties.data),
                      properties.canvas.empty() ? 0 : ReadProperty(panel, properties.canvas)};
  if (ReadProperty(panel, properties.commit) != commit) return std::nullopt;
  receipt = {panel, commit};
  if (packet.layer != reinterpret_cast<ULONG_PTR>(layer) || !packet.data) return std::nullopt;
  return packet;
}

inline std::wstring InstalledPanelPath() {
  std::wstring path(32768, L'\0');
  DWORD length = static_cast<DWORD>(path.size());
  if (!::QueryFullProcessImageNameW(::GetCurrentProcess(), 0, path.data(), &length) || !length) return {};
  path.resize(length);
  const auto slash = path.find_last_of(L"\\/");
  if (slash == std::wstring::npos) return {};
  path.resize(slash + 1);
  path += L"Galatea.exe";
  return path;
}

inline bool IsInstalledPanel(HWND panel, const std::wstring& expected_path) {
  DWORD pid = 0;
  if (!::GetWindowThreadProcessId(panel, &pid)) return false;
  win32::UniqueHandle process(::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
  if (!process) return false;
  std::wstring image(32768, L'\0');
  DWORD length = static_cast<DWORD>(image.size());
  return ::QueryFullProcessImageNameW(process.get(), 0, image.data(), &length) &&
         ::CompareStringOrdinal(image.data(), static_cast<int>(length), expected_path.c_str(),
                                static_cast<int>(expected_path.size()), TRUE) == CSTR_EQUAL;
}

}  // namespace panel_payload_detail

// The caller signals the matching fixed HostAction only after publication.
inline bool PublishPanelPicture(HWND panel, DWORD host_pid, HWND layer, SIZE canvas, RECT tile) {
  using namespace panel_payload_detail;
  if (!CanPublish(panel) || !IsLayer(layer, host_pid) || !ValidCanvas(canvas) ||
      !LayerHasCanvas(layer, canvas) || !interaction::detail::FitsPicture(tile, canvas)) {
    return false;
  }
  const auto bounds = PackPicture(tile);
  const auto size = PackWords(static_cast<WORD>(canvas.cx), static_cast<WORD>(canvas.cy));
  return Publish(panel, Properties(host_pid, HostAction::PlacePicture), layer, bounds, size);
}

inline bool PublishPanelVolume(HWND panel, DWORD host_pid, HWND layer, int percent) {
  using namespace panel_payload_detail;
  return percent >= 0 && percent <= 100 && CanPublish(panel) && IsLayer(layer, host_pid) &&
         Publish(panel, Properties(host_pid, HostAction::SetVolume), layer,
                 static_cast<ULONG_PTR>(percent + 1));
}

inline void PublishSelectedHostPid(HWND panel, DWORD host_pid) {
  using namespace panel_payload_detail;
  if (!CanPublish(panel)) return;
  if (host_pid == 0) {
    ::RemovePropW(panel, kSelectedHostPid);
  } else {
    ::SetPropW(panel, kSelectedHostPid, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(host_pid)));
  }
}

inline DWORD ReadSelectedHostPid(HWND panel) {
  using namespace panel_payload_detail;
  if (!IsPanel(panel)) return 0;
  return static_cast<DWORD>(reinterpret_cast<ULONG_PTR>(::GetPropW(panel, kSelectedHostPid)));
}

inline void ClearPanelPayload(HWND panel, DWORD host_pid) {
  using namespace panel_payload_detail;
  if (!host_pid || !CanPublish(panel)) return;
  Properties(host_pid, HostAction::PlacePicture).Clear(panel);
  Properties(host_pid, HostAction::SetVolume).Clear(panel);
}

inline HWND FindPanelPayloadPublisher() {
  using namespace panel_payload_detail;
  static const std::wstring path = InstalledPanelPath();
  if (path.empty()) return nullptr;
  HWND match = nullptr;
  for (HWND window = nullptr; (window = ::FindWindowExW(nullptr, window, kPanelClass, nullptr));) {
    if (!IsInstalledPanel(window, path)) continue;
    if (match) return nullptr;
    match = window;
  }
  return match;
}

class PanelPayloadReader {
 public:
  explicit PanelPayloadReader(DWORD host_pid = ::GetCurrentProcessId()) : host_pid_(host_pid) {}

  std::optional<RECT> TakePicture(HWND panel, HWND layer, SIZE canvas) {
    using namespace panel_payload_detail;
    const auto data = Take(panel, layer, host_pid_, HostAction::PlacePicture, picture_);
    if (!data || !ValidCanvas(canvas) || !LayerHasCanvas(layer, canvas) ||
        data->canvas != PackWords(static_cast<WORD>(canvas.cx), static_cast<WORD>(canvas.cy))) {
      return std::nullopt;
    }
    const RECT tile = UnpackPicture(data->data);
    return interaction::detail::FitsPicture(tile, canvas) ? std::optional{tile} : std::nullopt;
  }

  std::optional<int> TakeVolume(HWND panel, HWND layer) {
    const auto data = panel_payload_detail::Take(panel, layer, host_pid_, HostAction::SetVolume, volume_);
    if (!data || data->data > 101) return std::nullopt;
    return static_cast<int>(data->data - 1);
  }

 private:
  const DWORD host_pid_;
  panel_payload_detail::Receipt picture_, volume_;
};

inline bool ValidPanelPicture(const RECT& requested, const RECT& drawn, SIZE canvas, UINT dpi) {
  using namespace panel_payload_detail;
  if (!ValidCanvas(canvas) || !interaction::detail::FitsPicture(requested, canvas) ||
      !interaction::detail::FitsPicture(drawn, canvas)) {
    return false;
  }
  const RECT reachable = interaction::detail::ReachablePicture(requested, canvas, dpi);
  if (!::EqualRect(&requested, &reachable)) return false;
  const LONG width = requested.right - requested.left;
  const LONG height = requested.bottom - requested.top;
  const LONG old_width = drawn.right - drawn.left;
  const LONG old_height = drawn.bottom - drawn.top;
  const int scale = static_cast<int>(dpi ? dpi : USER_DEFAULT_SCREEN_DPI);
  // Match the desktop gesture's minimum, permitting an existing smaller tile
  // to move and allowing for independent pixel rounding on each axis.
  const LONG min_width = std::min<LONG>(old_width, ::MulDiv(120, scale, USER_DEFAULT_SCREEN_DPI));
  const LONG min_height = std::min<LONG>(old_height, ::MulDiv(68, scale, USER_DEFAULT_SCREEN_DPI));
  const LONG skew = width * old_height - height * old_width;
  const LONG tolerance = old_width + old_height;
  return width >= min_width - 1 && height >= min_height - 1 &&
         skew >= -tolerance && skew <= tolerance;
}

}  // namespace wlp::app
