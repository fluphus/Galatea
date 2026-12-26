#pragma once

#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace wlp::app {

enum class AudioPowerMode { ActiveVisible = 0, Locked, DisplayOff, Suspended };

// The factory and all backend calls run on the same worker. Tick publishes
// the host's monotonic millisecond clock and the latest audio policy inputs.
template <class Factory>
class GameAudioWorker {
 public:
  explicit GameAudioWorker(Factory factory)
      : worker_([this, factory = std::move(factory)]() mutable { Run(factory); }) {}

  ~GameAudioWorker() {
    {
      const std::lock_guard lock(state_);
      stopping_ = true;
    }
    ready_.notify_one();
    worker_.join();
  }

  GameAudioWorker(const GameAudioWorker&) = delete;
  GameAudioWorker& operator=(const GameAudioWorker&) = delete;

  void Tick(std::uint64_t now, bool muted, bool native,
            AudioPowerMode power_mode = AudioPowerMode::ActiveVisible) {
    {
      const std::lock_guard lock(state_);
      if (failure_) std::rethrow_exception(failure_);
      const bool changed = !latest_ || muted != latest_->muted || native != latest_->native ||
                           power_mode != latest_->power_mode;
      latest_ = TickState{now, muted, native, power_mode};
      if (pending_ || (!changed && now - last_dispatched_ < kPollMilliseconds)) return;
      pending_ = true;
    }
    ready_.notify_one();
  }

  void SetVolume(int volume) {
    {
      const std::lock_guard lock(state_);
      volume_ = volume;
      if (!latest_ || pending_) return;
      pending_ = true;
    }
    ready_.notify_one();
  }

 private:
  static constexpr std::uint64_t kPollMilliseconds = 250;

  struct TickState {
    std::uint64_t now;
    bool muted;
    bool native;
    AudioPowerMode power_mode = AudioPowerMode::ActiveVisible;
  };

  struct Request {
    TickState tick;
    std::optional<int> volume;
  };

  bool Wait(std::unique_lock<std::mutex>& lock) {
    ready_.wait(lock, [this] { return pending_ || stopping_; });
    return !stopping_;
  }

  std::optional<Request> Take() {
    std::unique_lock lock(state_);
    if (!Wait(lock)) return std::nullopt;
    pending_ = false;
    last_dispatched_ = latest_->now;
    return Request{*latest_, std::exchange(volume_, std::nullopt)};
  }

  void Run(Factory& factory) {
    try {
      {
        std::unique_lock lock(state_);
        if (!Wait(lock)) return;
      }
      auto backend = factory();
      while (const auto request = Take()) {
        if (request->volume) backend.SetVolume(*request->volume);
        const auto& tick = request->tick;
        if constexpr (requires { backend.Tick(tick.now, tick.muted, tick.native, tick.power_mode); }) {
          backend.Tick(tick.now, tick.muted, tick.native, tick.power_mode);
        } else {
          backend.Tick(tick.now, tick.muted, tick.native);
        }
      }
    } catch (...) {
      const std::lock_guard lock(state_);
      failure_ = std::current_exception();
    }
  }

  std::mutex state_;
  std::condition_variable ready_;
  std::optional<TickState> latest_;
  std::optional<int> volume_;
  std::exception_ptr failure_;
  std::uint64_t last_dispatched_ = 0;
  bool pending_ = false;
  bool stopping_ = false;
  std::thread worker_;
};

}  // namespace wlp::app
