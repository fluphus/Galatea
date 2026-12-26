// Desktop topology probing + pure planning logic for Windows 11 24H2+
// "raised desktop" (Progman with WS_EX_NOREDIRECTIONBITMAP, layered
// SHELLDLL_DefView, child WorkerW).
//
// Everything here is read-only except SendForceRaisedDesktopMessage(), which
// deliberately sends the undocumented 0x052C shell message. ProbeDesktop() is
// always safe to call: it only enumerates windows.
#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "common/config.h"
#include "common/error.h"

namespace wlp::desktop {

// Desktop window bindings.
inline constexpr UINT kProgmanForceRaisedMessage = 0x052C;
inline constexpr WPARAM kProgmanForceRaisedWParam = 0xD;
inline constexpr LPARAM kProgmanForceRaisedLParam = 0x1;
// Builds >= 27XXX render the DefView mostly transparent by default.
inline constexpr uint32_t kTransparentDefViewBuildThreshold = 27000;

enum class DesktopMode { Unknown = 0, Classic, Raised };
enum class PlanStatus { Ready = 0, Refused, Error };
enum class ForceTransparentAction { None = 0, SendMessage052C };

[[nodiscard]] const wchar_t* ToString(DesktopMode mode) noexcept;
[[nodiscard]] const wchar_t* ToString(PlanStatus status) noexcept;
[[nodiscard]] const wchar_t* ToString(ForceTransparentAction action) noexcept;

struct DesktopChild {
  HWND hwnd = nullptr;
  std::wstring class_name;
  std::wstring title;
  DWORD process_id = 0;
  DWORD style = 0;
  DWORD ex_style = 0;
  bool visible = false;
  RECT rect{};  // screen coordinates
};

struct DesktopObservation {
  bool progman_present = false;
  HWND progman = nullptr;
  DWORD progman_ex_style = 0;
  bool raised_exstyle = false;

  bool os_build_known = false;
  uint32_t os_build = 0;

  bool defview_present = false;
  HWND defview = nullptr;
  DWORD defview_ex_style = 0;
  bool defview_layered = false;
  bool defview_visible = false;

  bool workerw_present = false;
  HWND workerw = nullptr;
  DWORD workerw_style = 0;
  DWORD workerw_ex_style = 0;
  bool workerw_visible = false;
  bool workerw_fullscreen = false;

  // Rainmeter-style secondary signal (export exists only on 26100.2454+).
  bool has_topology_id_export = false;

  std::vector<DesktopChild> progman_children;  // direct children, topmost first
};

struct HostPlan {
  PlanStatus status = PlanStatus::Error;
  DesktopMode mode = DesktopMode::Unknown;
  bool raised_exstyle = false;
  ForceTransparentAction force_transparent = ForceTransparentAction::None;
  bool expect_workerw_after_message = false;
  bool create_child_window = false;
  bool parent_to_progman = false;
  bool insert_below_defview = false;
  bool use_dcomp = false;
  std::wstring summary;
  std::vector<std::wstring> warnings;
};

// Read-only topology probe. Never creates windows or sends messages.
[[nodiscard]] Result<DesktopObservation> ProbeDesktopObservation();

// Pure decision function: testable without a desktop.
[[nodiscard]] HostPlan MakeHostPlan(const DesktopObservation& observation,
                                    ForceTransparentPolicy policy, bool use_dcomp,
                                    uint32_t swapchain_buffer_count);

// Sends SendMessageTimeout(Progman, 0x052C, 0xD, 0x1, SMTO_ABORTIFHUNG, timeout).
// The message return value is not a reliable success signal (Lively ignores it);
// callers should verify with WaitForVisibleWorkerW().
[[nodiscard]] Status SendForceRaisedDesktopMessage(HWND progman, uint32_t timeout_ms,
                                                   DWORD_PTR* message_result = nullptr);

// Polls FindWindowEx(Progman, "WorkerW") until a visible one appears.
[[nodiscard]] Result<HWND> WaitForVisibleWorkerW(HWND progman, uint32_t timeout_ms,
                                                 uint32_t poll_interval_ms = 25);

// A single wallpaper change can replace several WorkerW children in quick
// succession. Let the shell settle without indefinitely delaying verification.
class WallpaperRefresh {
 public:
  void Notify(uint64_t now) noexcept {
    if (!due_) latest_ = now + 750;
    due_ = now + 150 < latest_ ? now + 150 : latest_;
  }
  bool pending() const noexcept { return due_ != 0; }
  bool Consume(uint64_t now) noexcept {
    if (!due_ || now < due_) return false;
    due_ = 0;
    return true;
  }
 private:
  uint64_t due_ = 0;
  uint64_t latest_ = 0;
};

// WorkerW is a sibling, not our parent. An independent wallpaper renderer
// can replace it while the icon view and our composition tree remain valid.
[[nodiscard]] bool CanRetainLayer(const DesktopObservation& old_desktop,
                                  const DesktopObservation& current, HWND layer_parent,
                                  ForceTransparentPolicy policy) noexcept;

// ---- z-order ----------------------------------------------------------------

enum class ZChildKind { Other = 0, DefView, Ours, WorkerW, Peer };
enum class ZOrderAction { None = 0, InsertIntoHostStack, Reattach };

struct ZChild {
  uintptr_t id = 0;  // opaque identity (e.g. reinterpret_cast<uintptr_t>(HWND))
  ZChildKind kind = ZChildKind::Other;
};

struct ZOrderDecision {
  ZOrderAction action = ZOrderAction::None;
  bool defview_present = false;
  bool ours_present = false;
  bool workerw_present = false;
  bool workerw_above_ours = false;
  uintptr_t insert_after = 0;
  std::wstring note;
};

// Input: direct children of Progman, topmost first. Pure.
[[nodiscard]] ZOrderDecision DecideZOrder(const std::vector<ZChild>& children_top_to_bottom);

}  // namespace wlp::desktop
