#include "desktop/topology.h"

#include <algorithm>
#include <utility>

#include "common/format.h"
#include "common/win32_util.h"

namespace wlp::desktop {

namespace {

bool IsWindowFullscreenOnItsMonitor(HWND hwnd) {
  RECT rect{};
  if (::GetWindowRect(hwnd, &rect) == FALSE) {
    return false;
  }
  const HMONITOR monitor = ::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO info{};
  info.cbSize = sizeof(info);
  if (::GetMonitorInfoW(monitor, &info) == FALSE) {
    return false;
  }
  const RECT& screen = info.rcMonitor;
  return rect.left <= screen.left && rect.top <= screen.top && rect.right >= screen.right &&
         rect.bottom >= screen.bottom;
}

std::wstring GetWindowClassName(HWND hwnd) {
  wchar_t buffer[256] = {};
  const int length = ::GetClassNameW(hwnd, buffer, 256);
  if (length <= 0) {
    return {};
  }
  return std::wstring(buffer, static_cast<size_t>(length));
}

std::wstring GetWindowTitle(HWND hwnd) {
  const int length = ::GetWindowTextLengthW(hwnd);
  if (length <= 0) {
    return {};
  }
  std::wstring title(static_cast<size_t>(length) + 1, L'\0');
  const int copied = ::GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
  if (copied <= 0) {
    return {};
  }
  title.resize(static_cast<size_t>(copied));
  return title;
}

DesktopChild DescribeChild(HWND hwnd) {
  DesktopChild child;
  child.hwnd = hwnd;
  child.class_name = GetWindowClassName(hwnd);
  child.title = GetWindowTitle(hwnd);
  DWORD process_id = 0;
  ::GetWindowThreadProcessId(hwnd, &process_id);
  child.process_id = process_id;
  child.style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_STYLE));
  child.ex_style = static_cast<DWORD>(::GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
  child.visible = ::IsWindowVisible(hwnd) != FALSE;
  ::GetWindowRect(hwnd, &child.rect);
  return child;
}

}  // namespace

const wchar_t* ToString(DesktopMode mode) noexcept {
  switch (mode) {
    case DesktopMode::Classic:
      return L"classic";
    case DesktopMode::Raised:
      return L"raised";
    default:
      return L"unknown";
  }
}

const wchar_t* ToString(PlanStatus status) noexcept {
  switch (status) {
    case PlanStatus::Ready:
      return L"ready";
    case PlanStatus::Refused:
      return L"refused";
    default:
      return L"error";
  }
}

const wchar_t* ToString(ForceTransparentAction action) noexcept {
  switch (action) {
    case ForceTransparentAction::SendMessage052C:
      return L"send-0x052C";
    default:
      return L"none";
  }
}

Result<DesktopObservation> ProbeDesktopObservation() {
  DesktopObservation observation;

  const win32::VersionInfo version = win32::GetOsVersion();
  observation.os_build_known = version.known();
  observation.os_build = version.build;

  HWND progman = ::FindWindowW(L"Progman", nullptr);
  if (progman == nullptr) {
    progman = ::GetShellWindow();
  }
  if (progman == nullptr || ::IsWindow(progman) == FALSE) {
    return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_NOT_FOUND)),
                 L"ProbeDesktopObservation", L"Progman window not found");
  }
  observation.progman_present = true;
  observation.progman = progman;
  observation.progman_ex_style =
      static_cast<DWORD>(::GetWindowLongPtrW(progman, GWL_EXSTYLE));
  observation.raised_exstyle =
      (observation.progman_ex_style & WS_EX_NOREDIRECTIONBITMAP) != 0;
  observation.has_topology_id_export = win32::HasUser32Export("GetCurrentMonitorTopologyId");

  int best_workerw_score = -1;
  for (HWND child : win32::GetDirectChildrenTopToBottom(progman)) {
    DesktopChild described = DescribeChild(child);
    const std::wstring& class_name = described.class_name;
    if (class_name == L"SHELLDLL_DefView" && !observation.defview_present) {
      observation.defview_present = true;
      observation.defview = described.hwnd;
      observation.defview_ex_style = described.ex_style;
      observation.defview_layered = (described.ex_style & WS_EX_LAYERED) != 0;
      observation.defview_visible = described.visible;
    } else if (class_name == L"WorkerW") {
      const bool fullscreen = IsWindowFullscreenOnItsMonitor(described.hwnd);
      const int score = (described.visible ? 4 : 0) + (fullscreen ? 2 : 0);
      if (score > best_workerw_score) {
        best_workerw_score = score;
        observation.workerw_present = true;
        observation.workerw = described.hwnd;
        observation.workerw_style = described.style;
        observation.workerw_ex_style = described.ex_style;
        observation.workerw_visible = described.visible;
        observation.workerw_fullscreen = fullscreen;
      }
    }
    observation.progman_children.push_back(std::move(described));
    if (observation.progman_children.size() >= 64) {
      break;  // defensive bound; shell subtree is tiny in practice
    }
  }
  return observation;
}

HostPlan MakeHostPlan(const DesktopObservation& observation, ForceTransparentPolicy policy,
                      bool use_dcomp, uint32_t swapchain_buffer_count) {
  HostPlan plan;
  plan.use_dcomp = use_dcomp;

  if (!observation.progman_present) {
    plan.status = PlanStatus::Error;
    plan.summary = L"Progman not found: cannot host the wallpaper layer";
    return plan;
  }

  plan.raised_exstyle = observation.raised_exstyle;
  plan.mode = observation.raised_exstyle ? DesktopMode::Raised : DesktopMode::Classic;

  if (plan.mode != DesktopMode::Raised) {
    plan.status = PlanStatus::Refused;
    plan.summary =
        L"classic desktop topology (pre-24H2): Progman lacks WS_EX_NOREDIRECTIONBITMAP. "
        L"The raised DesktopHost path is not applicable; use the layered fallback line "
        L"(not implemented in this build).";
    return plan;
  }

  if (!use_dcomp) {
    plan.status = PlanStatus::Refused;
    plan.summary =
        L"raised desktop requires DirectComposition (GDI/blt/UpdateLayeredWindow are not "
        L"composed under a no-redirection Progman). use_dcomp=false is not supported.";
    return plan;
  }

  if (!observation.defview_present) {
    plan.warnings.push_back(
        L"SHELLDLL_DefView not found; attaching to Progman bottom without the icon anchor");
  } else if (!observation.defview_layered) {
    plan.warnings.push_back(
        L"SHELLDLL_DefView is not WS_EX_LAYERED; topology differs from the 24H2+ raised "
        L"reference and alpha blending may not work.");
  } else if (!observation.defview_visible) {
    plan.warnings.push_back(L"SHELLDLL_DefView is not visible; desktop icons may be hidden.");
  }

  bool send_message = false;
  switch (policy) {
    case ForceTransparentPolicy::Always:
      send_message = true;
      break;
    case ForceTransparentPolicy::Never:
      send_message = false;
      if (observation.os_build_known &&
          observation.os_build < kTransparentDefViewBuildThreshold) {
        plan.warnings.push_back(Format(
            L"force_transparent=never on build {}: DefView is expected to be opaque, "
            L"our layer will be hidden behind it.",
            observation.os_build));
      }
      break;
    case ForceTransparentPolicy::Auto:
    default:
      if (!observation.os_build_known) {
        send_message = true;
        plan.warnings.push_back(
            L"OS build unknown; sending 0x052C conservatively (harmless on 27XXX+).");
      } else if (observation.os_build < kTransparentDefViewBuildThreshold) {
        // Avoid repeated sends: if a visible WorkerW already exists, the shell
        // has already been asked to raise the desktop.
        send_message = !observation.workerw_visible;
        if (!send_message) {
          plan.summary =
              L"WorkerW is already visible; skip 0x052C.";
        }
      } else {
        send_message = false;
        plan.summary = Format(
            L"build {} >= 27000: DefView renders transparent by default; 0x052C skipped.",
            observation.os_build);
      }
      break;
  }

  plan.force_transparent =
      send_message ? ForceTransparentAction::SendMessage052C : ForceTransparentAction::None;
  plan.expect_workerw_after_message = send_message;
  plan.create_child_window = true;
  plan.parent_to_progman = true;
  plan.insert_below_defview = observation.defview_present;

  if (swapchain_buffer_count != 2 && swapchain_buffer_count != 3) {
    plan.warnings.push_back(Format(
        L"swapchain_buffer_count={} is invalid (expected 2 primary / 3 fallback); "
        L"the composition target will clamp it.",
        swapchain_buffer_count));
  }

  plan.status = PlanStatus::Ready;
  std::wstring summary = Format(
      L"raised desktop: build={} progman_ex=0x{:08X} defview={} workerw={} force-transparent={} "
      L"host-window=WS_CHILD->Progman dcomp=yes buffers={}",
      observation.os_build_known ? std::to_wstring(observation.os_build) : std::wstring(L"unknown"),
      observation.progman_ex_style, observation.defview_present ? L"yes" : L"no",
      observation.workerw_present ? L"yes" : L"no", ToString(plan.force_transparent),
      swapchain_buffer_count);
  if (!plan.summary.empty()) {
    plan.summary.append(L" | ");
  }
  plan.summary.append(summary);
  return plan;
}

Status SendForceRaisedDesktopMessage(HWND progman, uint32_t timeout_ms, DWORD_PTR* message_result) {
  if (progman == nullptr || ::IsWindow(progman) == FALSE) {
    return Status(Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                        L"SendForceRaisedDesktopMessage", L"invalid Progman HWND"));
  }
  DWORD_PTR result = 0;
  ::SetLastError(ERROR_SUCCESS);
  const LRESULT sent =
      ::SendMessageTimeoutW(progman, kProgmanForceRaisedMessage, kProgmanForceRaisedWParam,
                            kProgmanForceRaisedLParam, SMTO_ABORTIFHUNG, timeout_ms, &result);
  if (message_result != nullptr) {
    *message_result = result;
  }
  if (sent == 0) {
    const DWORD last_error = ::GetLastError();
    if (last_error != ERROR_SUCCESS) {
      return Status(Error::FromWin32(last_error, L"SendMessageTimeoutW(Progman,0x052C)"));
    }
    // Zero return value without an error is expected for this shell message.
  }
  return Status::Ok();
}

Result<HWND> WaitForVisibleWorkerW(HWND progman, uint32_t timeout_ms,
                                   uint32_t poll_interval_ms) {
  if (progman == nullptr || ::IsWindow(progman) == FALSE) {
    return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_INVALID_WINDOW_HANDLE)),
                 L"WaitForVisibleWorkerW", L"invalid Progman HWND");
  }
  const ULONGLONG deadline = ::GetTickCount64() + timeout_ms;
  const DWORD interval = poll_interval_ms == 0 ? 25 : poll_interval_ms;
  for (;;) {
    HWND worker = ::FindWindowExW(progman, nullptr, L"WorkerW", nullptr);
    while (worker != nullptr) {
      if (::IsWindowVisible(worker) != FALSE) {
        return worker;
      }
      worker = ::FindWindowExW(progman, worker, L"WorkerW", nullptr);
    }
    if (::GetTickCount64() >= deadline) {
      return Error(static_cast<HRESULT>(HRESULT_FROM_WIN32(ERROR_TIMEOUT)),
                   L"WaitForVisibleWorkerW",
                   Format(L"no visible WorkerW child under Progman within {} ms", timeout_ms));
    }
    ::Sleep(interval);
  }
}

bool CanRetainLayer(const DesktopObservation& old_desktop, const DesktopObservation& current,
                    HWND layer_parent, ForceTransparentPolicy policy) noexcept {
  if (!current.raised_exstyle || !current.progman || !current.defview ||
      current.progman != layer_parent || current.progman != old_desktop.progman ||
      current.defview != old_desktop.defview ||
      (old_desktop.defview_layered && !current.defview_layered)) return false;
  if (policy == ForceTransparentPolicy::Never || current.workerw_visible) return true;
  // On shells that require an explicit raise, an absent/hidden WorkerW
  // can mean that the desktop has returned to its opaque state.
  return policy == ForceTransparentPolicy::Auto && current.os_build_known &&
         current.os_build >= kTransparentDefViewBuildThreshold;
}

ZOrderDecision DecideZOrder(const std::vector<ZChild>& children_top_to_bottom) {
  ZOrderDecision decision;
  size_t defview_index = SIZE_MAX;
  size_t ours_index = SIZE_MAX;
  size_t workerw_index = SIZE_MAX;
  for (size_t i = 0; i < children_top_to_bottom.size(); ++i) {
    const ZChild& child = children_top_to_bottom[i];
    switch (child.kind) {
      case ZChildKind::DefView:
        if (defview_index == SIZE_MAX) {
          defview_index = i;
        }
        break;
      case ZChildKind::Ours:
        if (ours_index == SIZE_MAX) {
          ours_index = i;
        }
        break;
      case ZChildKind::WorkerW:
        if (workerw_index == SIZE_MAX) {
          workerw_index = i;
        }
        break;
      default:
        break;
    }
  }
  decision.defview_present = defview_index != SIZE_MAX;
  decision.ours_present = ours_index != SIZE_MAX;
  decision.workerw_present = workerw_index != SIZE_MAX;
  decision.workerw_above_ours = decision.workerw_present && decision.ours_present &&
                                workerw_index < ours_index;

  if (!decision.ours_present) {
    decision.action = ZOrderAction::Reattach;
    decision.note = L"host window is gone (explorer restart?); reattach required";
    return decision;
  }
  if (!decision.defview_present) {
    decision.action = ZOrderAction::Reattach;
    decision.note = L"SHELLDLL_DefView is gone; reattach required";
    return decision;
  }
  // Only the host we own may move. WorkerW can contain someone else's
  // renderer (including Wallpaper Engine), or even be a different shell
  // surface above the icons. Never push a foreign window to the bottom.
  if (ours_index < defview_index) {
    // The host nearest the icon view moves first to preserve peer order.
    for (size_t i = ours_index + 1; i < defview_index; ++i) {
      if (children_top_to_bottom[i].kind == ZChildKind::Peer) return decision;
    }
    decision.action = ZOrderAction::InsertIntoHostStack;
    decision.insert_after = children_top_to_bottom[defview_index].id;
    decision.note = L"host window is above the icon view";
    return decision;
  }

  size_t anchor = defview_index;
  for (size_t i = defview_index + 1; i < ours_index; ++i) {
    if (children_top_to_bottom[i].kind != ZChildKind::Peer) continue;
    // If several hosts are separated from the stack, the first misplaced
    // peer goes first. Later hosts must not overtake it on their own polls.
    if (i != anchor + 1) return decision;
    anchor = i;
  }
  if (anchor + 1 != ours_index) {
    decision.action = ZOrderAction::InsertIntoHostStack;
    decision.insert_after = children_top_to_bottom[anchor].id;
    decision.note = L"another window separates the host from the wallpaper stack";
  }
  return decision;
}

}  // namespace wlp::desktop
