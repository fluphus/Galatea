// Pure-CPU self tests. These must never create a window, send shell messages,
// or touch the desktop: only deterministic parsing/planning functions.
#include "common/selftest.h"

#include <windows.h>

#include <algorithm>
#include <initializer_list>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "app/capture_idle.h"
#include "common/config.h"
#include "common/error.h"
#include "common/format.h"
#include "common/win32_util.h"
#include "desktop/desktop_host.h"
#include "desktop/topology.h"

namespace {

using wlp::Format;
using wlp::win32::ConsoleStream;
using wlp::win32::ConsoleWriteLine;

int g_checks = 0;
int g_failures = 0;

#define WLP_WIDEN2(text) L##text
#define WLP_WIDEN(text) WLP_WIDEN2(text)
#define WLP_EXPECT(condition) Expect((condition), WLP_WIDEN(#condition), __LINE__)

void Expect(bool condition, const wchar_t* expression, int line) {
  ++g_checks;
  if (!condition) {
    ++g_failures;
    ConsoleWriteLine(Format(L"FAIL line {}: {}", line, expression), ConsoleStream::Err);
  }
}

bool Contains(std::wstring_view haystack, std::wstring_view needle) {
  return haystack.find(needle) != std::wstring_view::npos;
}

bool HasWarningContaining(const wlp::desktop::HostPlan& plan, std::wstring_view needle) {
  for (const std::wstring& warning : plan.warnings) {
    if (Contains(warning, needle)) {
      return true;
    }
  }
  return false;
}

// ---- config tests -----------------------------------------------------------

void TestConfigDefaults() {
  const wlp::AppConfig config;
  WLP_EXPECT(config.log.level == wlp::LogLevel::Info);
  WLP_EXPECT(config.log.to_debugger);
  WLP_EXPECT(config.log.to_file);
  WLP_EXPECT(config.log.file_path.empty());
  WLP_EXPECT(config.host.force_transparent == wlp::ForceTransparentPolicy::Auto);
  WLP_EXPECT(config.host.send_052c_timeout_ms == 2500);
  WLP_EXPECT(config.host.swapchain_buffer_count == 2);
  WLP_EXPECT(config.host.verify_workerw_after_052c);
  WLP_EXPECT(config.host.try_frame_latency_waitable);
  WLP_EXPECT(config.host.monitor_index == -1);
  WLP_EXPECT(config.host.use_dcomp);
  WLP_EXPECT(config.host.restore_wallpaper == wlp::RestoreWallpaperPolicy::ExitOnly);
}

void TestConfigParsing() {
  const wchar_t* kConfig = LR"(
# comment line
; another comment
[log]
level=debug
to_debugger=false
to_file=true
file_path="C:\Temp\Galatea Test\host.log"

[host]
force_transparent=always
send_052c_timeout_ms=3200
verify_workerw_after_052c=false
swapchain_buffer_count=3
try_frame_latency_waitable=false
allow_flip_sequential_fallback=false
zorder_check_interval_ms=1500
zorder_correction_backoff_max_ms=4000
monitor_index=1
restore_wallpaper=never
use_dcomp=true
unknown_key=value
)";
  const wlp::Result<wlp::ConfigLoadResult> parsed = wlp::ParseConfigText(kConfig);
  WLP_EXPECT(parsed.ok());
  if (!parsed.ok()) {
    return;
  }
  const wlp::AppConfig& config = parsed.value().config;
  WLP_EXPECT(config.log.level == wlp::LogLevel::Debug);
  WLP_EXPECT(!config.log.to_debugger);
  WLP_EXPECT(config.log.to_file);
  WLP_EXPECT(config.log.file_path == L"C:\\Temp\\Galatea Test\\host.log");
  WLP_EXPECT(config.host.force_transparent == wlp::ForceTransparentPolicy::Always);
  WLP_EXPECT(config.host.send_052c_timeout_ms == 3200);
  WLP_EXPECT(!config.host.verify_workerw_after_052c);
  WLP_EXPECT(config.host.swapchain_buffer_count == 3);
  WLP_EXPECT(!config.host.try_frame_latency_waitable);
  WLP_EXPECT(!config.host.allow_flip_sequential_fallback);
  WLP_EXPECT(config.host.zorder_check_interval_ms == 1500);
  WLP_EXPECT(config.host.zorder_correction_backoff_max_ms == 4000);
  WLP_EXPECT(config.host.monitor_index == 1);
  WLP_EXPECT(config.host.restore_wallpaper == wlp::RestoreWallpaperPolicy::Never);
  WLP_EXPECT(config.host.use_dcomp);
  bool found_unknown_warning = false;
  for (const std::wstring& warning : parsed.value().warnings) {
    if (Contains(warning, L"unknown_key")) {
      found_unknown_warning = true;
    }
  }
  WLP_EXPECT(found_unknown_warning);
}

void TestConfigInvalidValues() {
  const wchar_t* kConfig = LR"(
[log]
level=verbose
to_file=maybe
[host]
send_052c_timeout_ms=50
swapchain_buffer_count=7
zorder_check_interval_ms=abc
monitor_index=99
force_transparent=sometimes
use_dcomp=nah
this line has no equals
[unknown_section]
whatever=1
)";
  const wlp::Result<wlp::ConfigLoadResult> parsed = wlp::ParseConfigText(kConfig);
  WLP_EXPECT(parsed.ok());
  if (!parsed.ok()) {
    return;
  }
  const wlp::AppConfig& config = parsed.value().config;
  // All invalid values keep their defaults and produce warnings.
  WLP_EXPECT(config.log.level == wlp::LogLevel::Info);
  WLP_EXPECT(config.log.to_file);
  WLP_EXPECT(config.host.send_052c_timeout_ms == 2500);
  WLP_EXPECT(config.host.swapchain_buffer_count == 2);
  WLP_EXPECT(config.host.zorder_check_interval_ms == 1000);
  WLP_EXPECT(config.host.monitor_index == -1);
  WLP_EXPECT(config.host.force_transparent == wlp::ForceTransparentPolicy::Auto);
  WLP_EXPECT(config.host.use_dcomp);
  WLP_EXPECT(parsed.value().warnings.size() >= 8);
}

void TestConfigFlatDotKeys() {
  const wlp::Result<wlp::ConfigLoadResult> parsed =
      wlp::ParseConfigText(L"host.use_dcomp=false\nlog.level=warn\n");
  WLP_EXPECT(parsed.ok());
  if (!parsed.ok()) {
    return;
  }
  WLP_EXPECT(!parsed.value().config.host.use_dcomp);
  WLP_EXPECT(parsed.value().config.log.level == wlp::LogLevel::Warn);
  WLP_EXPECT(parsed.value().warnings.empty());
}

void TestConfigEmpty() {
  const wlp::Result<wlp::ConfigLoadResult> parsed = wlp::ParseConfigText(L"");
  WLP_EXPECT(parsed.ok());
  if (!parsed.ok()) {
    return;
  }
  WLP_EXPECT(parsed.value().warnings.empty());
  WLP_EXPECT(parsed.value().config.host.send_052c_timeout_ms == 2500);
}

void TestCaptureConfigDefaults() {
  const wlp::CaptureConfig capture;
  WLP_EXPECT(capture.pid == 0);
  WLP_EXPECT(capture.window_class.empty());
  WLP_EXPECT(capture.window_title.empty());
  WLP_EXPECT(!capture.park_window);
  WLP_EXPECT(capture.park_margin_px == 0);
  WLP_EXPECT(capture.tiles.empty());
  WLP_EXPECT(capture.max_fps == 0);
  WLP_EXPECT(!capture.tray);
  WLP_EXPECT(capture.launch_exe.empty());
  WLP_EXPECT(capture.launch_args.empty());
  WLP_EXPECT(capture.launch_timeout_ms == 30000);
  WLP_EXPECT(capture.interact_hotkey.empty());
  WLP_EXPECT(capture.layout_hotkey.empty());
  WLP_EXPECT(capture.interactive_align == L"restore");
  WLP_EXPECT(!capture.audio_duck);
  WLP_EXPECT(!capture.eco);
  WLP_EXPECT(!capture.eco_qos);
  WLP_EXPECT(capture.keepalive);
  WLP_EXPECT(!capture.interact_on_start);
  WLP_EXPECT(!capture.spoof_active);
  WLP_EXPECT(!capture.has_target());
}

void TestCaptureConfigParsing() {
  const wchar_t* kConfig = LR"(
[log]
level=warn
[capture]
pid=4242
class=UnityWndClass
title=明日方舟
park_window=true
park_margin_px=1
tile=60,60,960,540
tile=1060,60,960,540
max_fps=60
tray=true
audio_duck=true
eco=true
eco_qos=true
keepalive=false
interact_on_start=true
spoof_active=true
focus_hotkey=ctrl+alt+f10
boss_hotkey=ctrl+alt+f11
interact_hotkey=ctrl+alt+f12
layout_hotkey=ctrl+alt+f9
interactive_align=tile
launch_exe=C:\Games\launcher.exe
launch_args=--lang zh-CN
launch_timeout_ms=45000
boss_image=C:\Data\Galatea\boss-blur.png
)";
  const wlp::Result<wlp::ConfigLoadResult> parsed = wlp::ParseConfigText(kConfig);
  WLP_EXPECT(parsed.ok());
  if (!parsed.ok()) return;
  const wlp::CaptureConfig& capture = parsed.value().config.capture;
  WLP_EXPECT(capture.pid == 4242);
  WLP_EXPECT(capture.window_class == L"UnityWndClass");
  WLP_EXPECT(capture.window_title == L"明日方舟");
  WLP_EXPECT(capture.park_window);
  WLP_EXPECT(capture.park_margin_px == 1);
  WLP_EXPECT(capture.tiles.size() == 2);
  if (capture.tiles.size() == 2) {
    WLP_EXPECT(capture.tiles[0].x == 60 && capture.tiles[0].y == 60);
    WLP_EXPECT(capture.tiles[0].width == 960 && capture.tiles[0].height == 540);
    WLP_EXPECT(capture.tiles[1].x == 1060 && capture.tiles[1].y == 60);
  }
  WLP_EXPECT(capture.max_fps == 60);
  WLP_EXPECT(capture.tray);
  WLP_EXPECT(capture.audio_duck);
  WLP_EXPECT(capture.eco);
  WLP_EXPECT(capture.eco_qos);
  WLP_EXPECT(!capture.keepalive);
  WLP_EXPECT(capture.interact_on_start);
  WLP_EXPECT(capture.spoof_active);
  WLP_EXPECT(capture.focus_hotkey == L"ctrl+alt+f10");
  WLP_EXPECT(capture.boss_hotkey == L"ctrl+alt+f11");
  WLP_EXPECT(capture.interact_hotkey == L"ctrl+alt+f12");
  WLP_EXPECT(capture.layout_hotkey == L"ctrl+alt+f9");
  WLP_EXPECT(capture.interactive_align == L"tile");
  WLP_EXPECT(capture.boss_image ==
             L"C:\\Data\\Galatea\\boss-blur.png");
  WLP_EXPECT(capture.launch_exe == L"C:\\Games\\launcher.exe");
  WLP_EXPECT(capture.launch_args == L"--lang zh-CN");
  WLP_EXPECT(capture.launch_timeout_ms == 45000);
  WLP_EXPECT(capture.has_target());
  const wlp::Result<wlp::ConfigLoadResult> list_parsed =
      wlp::ParseConfigText(L"[capture]\ntiles=0,0,640,360;640,0,640,360\n");
  WLP_EXPECT(list_parsed.ok());
  if (list_parsed.ok()) {
    WLP_EXPECT(list_parsed.value().config.capture.tiles.size() == 2);
  }
  const auto partial = wlp::ParseConfigText(
      L"[capture]\ntiles=-320,-90,640,360;-640,0,640,360;0,-360,640,360;2147483647,0,20,30\n");
  WLP_EXPECT(partial.ok());
  if (partial.ok()) {
    const auto& tiles = partial.value().config.capture.tiles;
    WLP_EXPECT(tiles.size() == 1);
    if (!tiles.empty()) WLP_EXPECT(tiles[0].x == -320 && tiles[0].y == -90);
  }
}

// ---- host plan tests --------------------------------------------------------

wlp::desktop::DesktopObservation MakeRaisedObservation(uint32_t build, bool workerw_present,
                                                       bool defview_present = true,
                                                       bool defview_layered = true) {
  wlp::desktop::DesktopObservation observation;
  observation.progman_present = true;
  observation.progman = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x100));
  observation.progman_ex_style = WS_EX_NOREDIRECTIONBITMAP | 0x80u;
  observation.raised_exstyle = true;
  observation.os_build_known = build != 0;
  observation.os_build = build;
  if (defview_present) {
    observation.defview_present = true;
    observation.defview = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x200));
    observation.defview_ex_style = WS_EX_LAYERED;
    observation.defview_layered = defview_layered;
    observation.defview_visible = true;
  }
  if (workerw_present) {
    observation.workerw_present = true;
    observation.workerw = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x300));
    observation.workerw_style = 0x58000000u;
    observation.workerw_visible = true;
    observation.workerw_fullscreen = true;
  }
  return observation;
}

void TestIdleCapture() {
  wlp::app::CaptureIdle idle;
  WLP_EXPECT(!idle.Covered(0, true));
  WLP_EXPECT(!idle.Covered(149, true));
  WLP_EXPECT(!idle.Covered(150, false));
  WLP_EXPECT(!idle.Covered(220, true));
  WLP_EXPECT(idle.Covered(370, true));
  WLP_EXPECT(!idle.Covered(371, false));
  WLP_EXPECT(!idle.RetireCaches(0, false));
  WLP_EXPECT(!idle.RetireCaches(59999, false));
  WLP_EXPECT(idle.RetireCaches(60000, false));
  WLP_EXPECT(!idle.RetireCaches(120000, false));
  WLP_EXPECT(!idle.RetireCaches(120050, true));
  WLP_EXPECT(!idle.RetireCaches(120100, false));
  WLP_EXPECT(idle.RetireCaches(180100, false));
}

void TestWallpaperChange() {
  using namespace wlp::desktop;
  using wlp::ForceTransparentPolicy;
  WallpaperRefresh refresh;
  WLP_EXPECT(!refresh.pending() && !refresh.Consume(0));
  refresh.Notify(10);
  refresh.Notify(120);
  WLP_EXPECT(refresh.pending() && !refresh.Consume(269));
  WLP_EXPECT(refresh.Consume(270) && !refresh.pending());
  for (uint64_t tick = 1000; tick < 1750; tick += 50) refresh.Notify(tick);
  WLP_EXPECT(!refresh.Consume(1749) && refresh.Consume(1750));
  WLP_EXPECT(!refresh.Consume(1800));

  const DesktopObservation old = MakeRaisedObservation(26300, true);
  auto live = old;
  live.workerw = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x400));
  const auto retain = [&](const DesktopObservation& current) {
    return CanRetainLayer(old, current, old.progman, ForceTransparentPolicy::Auto);
  };
  WLP_EXPECT(retain(live));
  WLP_EXPECT(!CanRetainLayer(old, live, nullptr, ForceTransparentPolicy::Auto));
  live.workerw_visible = false;
  WLP_EXPECT(!retain(live));
  WLP_EXPECT(MakeHostPlan(live, ForceTransparentPolicy::Auto, true, 2).expect_workerw_after_message);
  WLP_EXPECT(CanRetainLayer(old, live, old.progman, ForceTransparentPolicy::Never));
  WLP_EXPECT(retain(MakeRaisedObservation(28000, false)));
  live = old;
  live.defview = old.workerw;
  WLP_EXPECT(!retain(live));
  live = old;
  live.progman = old.workerw;
  WLP_EXPECT(!retain(live));
  live = old;
  live.defview_layered = false;
  WLP_EXPECT(!retain(live));
}

void TestPlanReadyRaisedNoWorkerW() {
  using namespace wlp;
  using namespace wlp::desktop;
  const DesktopObservation observation = MakeRaisedObservation(26200, false);
  const HostPlan plan = MakeHostPlan(observation, ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(plan.status == PlanStatus::Ready);
  WLP_EXPECT(plan.mode == DesktopMode::Raised);
  WLP_EXPECT(plan.force_transparent == ForceTransparentAction::SendMessage052C);
  WLP_EXPECT(plan.expect_workerw_after_message);
  WLP_EXPECT(plan.create_child_window);
  WLP_EXPECT(plan.parent_to_progman);
  WLP_EXPECT(plan.insert_below_defview);
  WLP_EXPECT(plan.use_dcomp);
}

void TestPlanSkipsSendWhenWorkerWPresent() {
  using namespace wlp::desktop;
  const DesktopObservation observation = MakeRaisedObservation(26200, true);
  const HostPlan plan =
      MakeHostPlan(observation, wlp::ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(plan.status == PlanStatus::Ready);
  WLP_EXPECT(plan.force_transparent == ForceTransparentAction::None);
  WLP_EXPECT(!plan.expect_workerw_after_message);
  WLP_EXPECT(plan.parent_to_progman && plan.insert_below_defview);
}

void TestPlanSkipsSendOn27xxx() {
  using namespace wlp::desktop;
  const DesktopObservation observation = MakeRaisedObservation(28000, false);
  const HostPlan plan =
      MakeHostPlan(observation, wlp::ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(plan.status == PlanStatus::Ready);
  WLP_EXPECT(plan.force_transparent == ForceTransparentAction::None);
  WLP_EXPECT(!plan.expect_workerw_after_message);
}

void TestPlanClassicRefused() {
  using namespace wlp::desktop;
  DesktopObservation observation = MakeRaisedObservation(22631, true);
  observation.progman_ex_style = 0;  // no WS_EX_NOREDIRECTIONBITMAP
  observation.raised_exstyle = false;
  const HostPlan plan =
      MakeHostPlan(observation, wlp::ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(plan.status == PlanStatus::Refused);
  WLP_EXPECT(plan.mode == DesktopMode::Classic);
  WLP_EXPECT(plan.summary.find(L"classic") != std::wstring::npos);
}

void TestPlanMissingProgman() {
  using namespace wlp::desktop;
  DesktopObservation observation;
  const HostPlan plan =
      MakeHostPlan(observation, wlp::ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(plan.status == PlanStatus::Error);
}

void TestPlanNoDcompRefused() {
  using namespace wlp::desktop;
  const DesktopObservation observation = MakeRaisedObservation(26200, true);
  const HostPlan plan =
      MakeHostPlan(observation, wlp::ForceTransparentPolicy::Auto, false, 2);
  WLP_EXPECT(plan.status == PlanStatus::Refused);
  WLP_EXPECT(!plan.use_dcomp);
}

void TestPlanPolicyOverrides() {
  using namespace wlp;
  using namespace wlp::desktop;
  const DesktopObservation no_worker = MakeRaisedObservation(26200, false);
  const DesktopObservation on_28000 = MakeRaisedObservation(28000, false);

  const HostPlan always =
      MakeHostPlan(on_28000, ForceTransparentPolicy::Always, true, 2);
  WLP_EXPECT(always.force_transparent == ForceTransparentAction::SendMessage052C);

  const HostPlan never =
      MakeHostPlan(no_worker, ForceTransparentPolicy::Never, true, 2);
  WLP_EXPECT(never.force_transparent == ForceTransparentAction::None);
  WLP_EXPECT(HasWarningContaining(never, L"opaque"));

  const DesktopObservation unknown_build = MakeRaisedObservation(0, false);
  const HostPlan auto_unknown =
      MakeHostPlan(unknown_build, ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(auto_unknown.force_transparent == ForceTransparentAction::SendMessage052C);
  WLP_EXPECT(HasWarningContaining(auto_unknown, L"build unknown"));
}

void TestPlanWarningsAndBufferValidation() {
  using namespace wlp;
  using namespace wlp::desktop;
  const DesktopObservation no_defview = MakeRaisedObservation(26200, true, false);
  const HostPlan plan =
      MakeHostPlan(no_defview, ForceTransparentPolicy::Auto, true, 7);
  WLP_EXPECT(plan.status == PlanStatus::Ready);
  WLP_EXPECT(!plan.insert_below_defview);
  WLP_EXPECT(HasWarningContaining(plan, L"DefView not found"));
  WLP_EXPECT(HasWarningContaining(plan, L"swapchain_buffer_count"));

  const DesktopObservation not_layered = MakeRaisedObservation(26200, true, true, false);
  const HostPlan layered_plan =
      MakeHostPlan(not_layered, ForceTransparentPolicy::Auto, true, 2);
  WLP_EXPECT(HasWarningContaining(layered_plan, L"not WS_EX_LAYERED"));
}

void TestPlanConstants() {
  WLP_EXPECT(wlp::desktop::kTransparentDefViewBuildThreshold == 27000);
  WLP_EXPECT(wlp::desktop::kProgmanForceRaisedMessage == 0x052C);
  WLP_EXPECT(wlp::desktop::kProgmanForceRaisedWParam == 0xD);
  WLP_EXPECT(wlp::desktop::kProgmanForceRaisedLParam == 0x1);
}

// ---- session/display power state (WE playbacksleep semantics) ---------------

void TestSessionPowerState() {
  wlp::desktop::SessionPowerState idle{};
  WLP_EXPECT(!idle.should_pause());
  idle.session_locked = true;
  WLP_EXPECT(idle.should_pause());
  idle.session_locked = false;
  idle.display_off = true;
  WLP_EXPECT(idle.should_pause());
  idle.display_off = false;
  idle.system_suspended = true;
  WLP_EXPECT(idle.should_pause());
  idle.system_suspended = false;
  WLP_EXPECT(!idle.should_pause());

  // Event edges are distinct bits so the host can log each transition.
  const auto locked = static_cast<uint32_t>(wlp::desktop::ShellEventFlags::SessionLocked);
  const auto off = static_cast<uint32_t>(wlp::desktop::ShellEventFlags::DisplayOff);
  const auto on = static_cast<uint32_t>(wlp::desktop::ShellEventFlags::DisplayOn);
  const auto suspended = static_cast<uint32_t>(wlp::desktop::ShellEventFlags::SystemSuspended);
  const auto resumed = static_cast<uint32_t>(wlp::desktop::ShellEventFlags::SystemResumed);
  WLP_EXPECT(locked != 0u && off != 0u && on != 0u && suspended != 0u && resumed != 0u);
  WLP_EXPECT((locked & off) == 0u && (off & on) == 0u && (locked & on) == 0u);
}

// ---- z-order tests ----------------------------------------------------------

using wlp::desktop::ZChild;
using wlp::desktop::ZChildKind;

std::vector<ZChild> MakeZOrder(std::initializer_list<ZChildKind> kinds) {
  std::vector<ZChild> children;
  uintptr_t id = 1;
  for (const ZChildKind kind : kinds) {
    ZChild child;
    child.id = id++;
    child.kind = kind;
    children.push_back(child);
  }
  return children;
}

void TestZOrder() {
  using wlp::desktop::DecideZOrder;
  using wlp::desktop::ZOrderAction;

  {
    const auto decision = DecideZOrder(MakeZOrder(
        {ZChildKind::DefView, ZChildKind::Ours, ZChildKind::WorkerW}));
    WLP_EXPECT(decision.action == ZOrderAction::None);
  }
  {
    // Third-party wallpaper window between ours and the shell WorkerW is fine.
    const auto decision = DecideZOrder(MakeZOrder({ZChildKind::DefView, ZChildKind::Ours,
                                                   ZChildKind::Other, ZChildKind::WorkerW}));
    WLP_EXPECT(decision.action == ZOrderAction::None);
  }
  {
    const auto decision =
        DecideZOrder(MakeZOrder({ZChildKind::DefView, ZChildKind::WorkerW, ZChildKind::Ours}));
    WLP_EXPECT(decision.action == ZOrderAction::InsertIntoHostStack);
    WLP_EXPECT(decision.insert_after == 1 && decision.workerw_above_ours);
  }
  {
    const auto decision =
        DecideZOrder(MakeZOrder({ZChildKind::Ours, ZChildKind::DefView, ZChildKind::WorkerW}));
    WLP_EXPECT(decision.action == ZOrderAction::InsertIntoHostStack);
    WLP_EXPECT(decision.insert_after == 2);
  }
  {
    const auto decision = DecideZOrder(MakeZOrder({ZChildKind::DefView, ZChildKind::Ours}));
    WLP_EXPECT(decision.action == ZOrderAction::None);
    WLP_EXPECT(!decision.workerw_present);
  }
  {
    const auto decision =
        DecideZOrder(MakeZOrder({ZChildKind::DefView, ZChildKind::WorkerW, ZChildKind::Other}));
    WLP_EXPECT(decision.action == ZOrderAction::Reattach);
    WLP_EXPECT(!decision.ours_present);
  }
  {
    const auto decision =
        DecideZOrder(MakeZOrder({ZChildKind::Ours, ZChildKind::WorkerW}));
    WLP_EXPECT(decision.action == ZOrderAction::Reattach);
    WLP_EXPECT(!decision.defview_present);
  }
  {
    // A foreign WorkerW above the icons must not trigger an endless correction.
    const auto decision =
        DecideZOrder(MakeZOrder({ZChildKind::WorkerW, ZChildKind::DefView, ZChildKind::Ours}));
    WLP_EXPECT(decision.action == ZOrderAction::None);
    WLP_EXPECT(decision.workerw_above_ours);
  }
  for (const size_t host_count : {2u, 3u}) {
    auto children = MakeZOrder({ZChildKind::DefView});
    for (size_t i = 0; i < host_count; ++i) {
      children.push_back({i + 2, ZChildKind::Peer});
    }
    children.push_back({host_count + 2, ZChildKind::WorkerW});
    for (size_t poll = 0; poll < 3; ++poll) {
      for (size_t i = 1; i <= host_count; ++i) {
        children[i].kind = ZChildKind::Ours;
        WLP_EXPECT(DecideZOrder(children).action == ZOrderAction::None);
        children[i].kind = ZChildKind::Peer;
      }
    }
  }
  {
    auto children = MakeZOrder({ZChildKind::DefView, ZChildKind::Peer, ZChildKind::Other,
                                ZChildKind::Ours, ZChildKind::Peer, ZChildKind::WorkerW});
    auto decision = DecideZOrder(children);
    WLP_EXPECT(decision.action == ZOrderAction::InsertIntoHostStack);
    WLP_EXPECT(decision.insert_after == 2);
    std::swap(children[2], children[3]);  // Insert ours below the preceding peer.
    WLP_EXPECT(DecideZOrder(children).action == ZOrderAction::None);

    children[2].kind = ZChildKind::Peer;
    children[4].kind = ZChildKind::Ours;
    decision = DecideZOrder(children);
    WLP_EXPECT(decision.action == ZOrderAction::InsertIntoHostStack);
    WLP_EXPECT(decision.insert_after == 4);
    std::swap(children[3], children[4]);
    WLP_EXPECT(DecideZOrder(children).action == ZOrderAction::None);
  }
  {
    auto children = MakeZOrder({ZChildKind::DefView, ZChildKind::Peer, ZChildKind::WorkerW,
                                ZChildKind::Ours, ZChildKind::Peer});
    const auto first = DecideZOrder(children);
    WLP_EXPECT(first.action == ZOrderAction::InsertIntoHostStack && first.insert_after == 2);
    std::swap(children[2], children[3]);  // Only our own host moves.
    WLP_EXPECT(DecideZOrder(children).action == ZOrderAction::None);
    children[2].kind = ZChildKind::Peer;
    children[4].kind = ZChildKind::Ours;
    const auto second = DecideZOrder(children);
    WLP_EXPECT(second.action == ZOrderAction::InsertIntoHostStack && second.insert_after == 4);
    std::swap(children[3], children[4]);
    WLP_EXPECT(DecideZOrder(children).action == ZOrderAction::None);
    WLP_EXPECT(children[1].id == 2 && children[2].id == 4 && children[3].id == 5);
  }
}

// Poll three hosts in both directions, including during a shell transition
// with two WorkerWs. Neither the hosts nor the foreign windows may swap rank
// within their respective groups. Each correction moves only its own HWND.
void TestWallpaperStackPermutations() {
  using namespace wlp::desktop;
  auto original = MakeZOrder({ZChildKind::DefView, ZChildKind::WorkerW, ZChildKind::WorkerW,
                              ZChildKind::Other, ZChildKind::Peer, ZChildKind::Peer, ZChildKind::Peer});
  const auto by_id = [](ZChild a, ZChild b) { return a.id < b.id; };
  const auto ids = [](const std::vector<ZChild>& items, bool peers) {
    std::vector<uintptr_t> out;
    for (const auto& z : items) {
      if ((z.kind == ZChildKind::Peer) == peers) out.push_back(z.id);
    }
    return out;
  };
  bool valid = true;
  size_t layouts = 0;
  do {
    const auto hosts = ids(original, true);
    const auto foreign = ids(original, false);
    for (const bool reverse : {false, true}) {
      auto order = original;
      size_t moves = 0;
      for (size_t pass = 0; pass < 4; ++pass) {
        for (size_t h = 0; h < hosts.size(); ++h) {
          const auto id = hosts[reverse ? hosts.size() - h - 1 : h];
          const auto find_id = [&](uintptr_t key) {
            return std::find_if(order.begin(), order.end(), [key](ZChild x) { return x.id == key; });
          };
          auto me = find_id(id);
          me->kind = ZChildKind::Ours;
          const auto decision = DecideZOrder(order);
          me->kind = ZChildKind::Peer;
          if (decision.action == ZOrderAction::None) continue;
          if (decision.action != ZOrderAction::InsertIntoHostStack) { valid = false; break; }
          const auto self = *me;
          order.erase(me);
          auto anchor = find_id(decision.insert_after);
          if (anchor == order.end()) { WLP_EXPECT(false); return; }
          order.insert(std::next(anchor), self);
          ++moves;
        }
      }
      const auto view = std::find_if(order.begin(), order.end(), [](ZChild c) {
        return c.kind == ZChildKind::DefView;
      });
      valid = valid && moves <= hosts.size() && ids(order, true) == hosts &&
              ids(order, false) == foreign && std::distance(view, order.end()) >= 4 &&
              std::equal(hosts.begin(), hosts.end(), std::next(view),
                         [](uintptr_t id, ZChild child) { return child.id == id; });
      ++layouts;
    }
  } while (std::next_permutation(original.begin(), original.end(), by_id));
  WLP_EXPECT(valid && layouts == 10080);
}

// ---- error formatting -------------------------------------------------------

void TestErrorFormatting() {
  const wlp::Error error = wlp::Error::FromHresult(E_FAIL, L"unit-test");
  const std::wstring text = error.ToString();
  WLP_EXPECT(!error.ok());
  WLP_EXPECT(Contains(text, L"unit-test"));
  WLP_EXPECT(Contains(text, L"E_FAIL"));
  WLP_EXPECT(Contains(wlp::win32::FormatHresult(static_cast<HRESULT>(0x887A0005u)),
                      L"DXGI_ERROR_DEVICE_REMOVED"));

  const wlp::Error win32_error = wlp::Error::FromWin32(ERROR_ACCESS_DENIED, L"unit-test");
  WLP_EXPECT(win32_error.code() == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED));
}

}  // namespace

int wlp::RunSelfTests() {
  g_checks = 0;
  g_failures = 0;
  ConsoleWriteLine(L"wlp_selftest: pure-CPU tests (no window creation, no desktop access)");

  TestConfigDefaults();
  TestConfigParsing();
  TestConfigInvalidValues();
  TestConfigFlatDotKeys();
  TestConfigEmpty();
  TestCaptureConfigDefaults();
  TestCaptureConfigParsing();
  TestPlanReadyRaisedNoWorkerW();
  TestPlanSkipsSendWhenWorkerWPresent();
  TestPlanSkipsSendOn27xxx();
  TestPlanClassicRefused();
  TestPlanMissingProgman();
  TestPlanNoDcompRefused();
  TestPlanPolicyOverrides();
  TestPlanWarningsAndBufferValidation();
  TestPlanConstants();
  TestSessionPowerState();
  TestZOrder();
  TestWallpaperChange();
  TestIdleCapture();
  TestWallpaperStackPermutations();
  TestErrorFormatting();

  ConsoleWriteLine(Format(L"wlp_selftest: {} check(s), {} failure(s)", g_checks, g_failures));
  return g_failures;
}
