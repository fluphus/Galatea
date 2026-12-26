#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>

namespace wlp::app {

// DXGI may provide a single presentation slot. Wait non-blockingly, even
// before the first draw. A static image may not submit anything on this tick:
// keep the acquired slot until the next successful Present.
class FramePacing {
 public:
  bool Ready(HANDLE available, ULONGLONG now) {
    if (available != handle_) {
      *this = {};
      handle_ = available;
    }
    if (!available) return true;
    if (reserved_) return true;
    const DWORD result = ::WaitForSingleObjectEx(available, 0, FALSE);
    if (result == WAIT_TIMEOUT) {
      if (!deadline_) deadline_ = now + 300;
      if (now < deadline_) return false;
      // A resized or occluded chain can lose a signal. Permit one Present
      // through the original path to recover instead of freezing the canvas.
      ++timeouts_;
    }
    reserved_ = true;
    deadline_ = 0;
    return true;
  }

  void Presented() { reserved_ = false; }
  uint32_t timeouts() const { return timeouts_; }

  // A successful wait on a latency handle consumes that slot. Record it
  // immediately so Ready() never performs a second wait for the same draw.
  // With a free slot wait on the new images instead. The bounded timeout
  // keeps control polling and discovery of static popups responsive.
  void WaitForWork(HANDLE game, HANDLE popup, DWORD timeout_ms) {
    const bool needs_slot = handle_ && !reserved_;
    HANDLE handles[2]{};
    DWORD count = 0;
    if (needs_slot) {
      handles[count++] = handle_;
    } else {
      if (game) handles[count++] = game;
      if (popup && popup != game) handles[count++] = popup;
    }
    const DWORD result = ::MsgWaitForMultipleObjectsEx(count, handles, timeout_ms, QS_ALLINPUT,
                                                       MWMO_INPUTAVAILABLE);
    if (needs_slot && result == WAIT_OBJECT_0) {
      reserved_ = true;
      deadline_ = 0;
    }
  }

 private:
  HANDLE handle_ = nullptr;  // borrowed from ComposeTarget
  ULONGLONG deadline_ = 0;
  uint32_t timeouts_ = 0;
  bool reserved_ = false;
};

// Diagnostic snapshots are ephemeral and contain only rendering counters.
// They are never a control channel, and the host never reads them back.
inline constexpr wchar_t kFrameCount[] = L"Wlp.Frame.Count";
inline constexpr wchar_t kCursorReviews[] = L"Wlp.Frame.CursorReviews";
inline constexpr wchar_t kCursorMatches[] = L"Wlp.Frame.CursorMatches";
inline constexpr wchar_t kFrameGap[] = L"Wlp.Frame.Interval";
inline constexpr wchar_t kDrawDuration[] = L"Wlp.Frame.Draw";
inline constexpr wchar_t kFrameTimeouts[] = L"Wlp.Frame.Timeouts";
inline constexpr wchar_t kFrameSampleTime[] = L"Wlp.Frame.Tick";
inline constexpr wchar_t kSourceGap[] = L"Wlp.Frame.SourceGap";
inline constexpr wchar_t kDeliveryTime[] = L"Wlp.Frame.Delivery";
inline constexpr wchar_t kQueueTime[] = L"Wlp.Frame.Queue";

// Break down only the longest presentation interval of the sample. This
// distinguishes an idle source from CPU work and a busy swap chain. Do not
// mix in stage maxima from unrelated frames.
enum class FramePhase : size_t {
  Controls, Audio, Maintain, Acquire, Draw, Publish, Idle, NoSlot, NoFrame, Count
};
inline constexpr std::array<const wchar_t*, static_cast<size_t>(FramePhase::Count)> kFramePhases{
    L"Wlp.Frame.Controls", L"Wlp.Frame.Audio", L"Wlp.Frame.Maintain",
    L"Wlp.Frame.Acquire", L"Wlp.Frame.Render", L"Wlp.Frame.Publish",
    L"Wlp.Frame.Idle", L"Wlp.Frame.Slot", L"Wlp.Frame.Source"};

class FrameStats {
 public:
  void Source(int64_t stamp, int64_t arrived, int64_t popped) {
    if (stamp <= 0 || arrived <= 0 || popped <= 0) return;
    source_.gap = previous_source_ > 0 && stamp >= previous_source_ ? stamp - previous_source_ : 0;
    source_.delivery = std::max<int64_t>(0, arrived - stamp);
    source_.queue = std::max<int64_t>(0, popped - arrived);
    previous_source_ = stamp;
  }

  void Phase(FramePhase phase) {
    const auto now = std::chrono::steady_clock::now();
    if (last_ != decltype(last_){}) {
      current_[static_cast<size_t>(phase_)] +=
          std::chrono::duration_cast<std::chrono::microseconds>(now - last_).count();
    }
    last_ = now;
    phase_ = phase;
  }

  void Clear(HWND layer) {
    DWORD pid = 0;
    if (published_ && layer && ::GetWindowThreadProcessId(layer, &pid) &&
        pid == ::GetCurrentProcessId()) {
      for (auto key : {kFrameCount, kFrameGap, kDrawDuration, kFrameTimeouts, kFrameSampleTime, kSourceGap,
                       kDeliveryTime, kQueueTime, kCursorReviews, kCursorMatches}) {
        ::RemovePropW(layer, key);
      }
      for (auto key : kFramePhases) ::RemovePropW(layer, key);
    }
    *this = {};
  }

  void Report(HWND layer, ULONGLONG start, ULONGLONG end, uint32_t presented, uint32_t timeouts,
              uint32_t reviews, uint32_t matches) {
    Phase(FramePhase::Publish);
    if (previous_ && end - previous_ >= gap_) {
      gap_ = end - previous_;
      longest_ = current_;
      longest_source_ = source_;
    }
    source_ = {};
    current_.fill(0);
    draw_ = std::max(draw_, end - start);
    previous_ = end;
    if (published_ && end < next_) return;
    ::SetPropW(layer, kFrameGap, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(gap_ + 1)));
    ::SetPropW(layer, kDrawDuration, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(draw_ + 1)));
    ::SetPropW(layer, kFrameTimeouts, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(timeouts) + 1));
    ::SetPropW(layer, kFrameCount, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(presented)));
    ::SetPropW(layer, kCursorReviews, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(reviews) + 1));
    ::SetPropW(layer, kCursorMatches, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(matches) + 1));
    const auto write_duration = [layer](const wchar_t* key, int64_t units) {
      const auto ms = (units + 5000) / 10000;
      ::SetPropW(layer, key, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(ms + 1)));
    };
    write_duration(kSourceGap, longest_source_.gap);
    write_duration(kDeliveryTime, longest_source_.delivery);
    write_duration(kQueueTime, longest_source_.queue);
    for (size_t i = 0; i < kFramePhases.size(); ++i) {
      const auto ms = (longest_[i] + 500) / 1000;
      ::SetPropW(layer, kFramePhases[i], reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(ms + 1)));
    }
    ::SetPropW(layer, kFrameSampleTime, reinterpret_cast<HANDLE>(static_cast<ULONG_PTR>(end)));
    next_ = end + 1000;
    draw_ = gap_ = 0;
    longest_.fill(0);
    longest_source_ = {};
    published_ = true;
  }

 private:
  struct SourceTimes { int64_t gap = 0, delivery = 0, queue = 0; };
  SourceTimes source_{}, longest_source_{};
  int64_t previous_source_ = 0;
  ULONGLONG previous_ = 0, next_ = 0, gap_ = 0, draw_ = 0;
  std::chrono::steady_clock::time_point last_{};
  FramePhase phase_ = FramePhase::Idle;
  std::array<int64_t, kFramePhases.size()> current_{}, longest_{};
  bool published_ = false;
};

}  // namespace wlp::app
