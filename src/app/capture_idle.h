#pragma once

#include <cstdint>
#include <optional>

namespace wlp::app {

// A transient shell cover should not tear down a live WGC session. Start
// sleeping only after a second sample confirms coverage, but resume on the
// first exposed sample. Only the host's own image resources can be retired.
class CaptureIdle {
 public:
  bool Covered(uint64_t now, bool covered) {
    if (!covered) {
      covered_since_.reset();
      return false;
    }
    if (!covered_since_) covered_since_ = now;
    return now - *covered_since_ >= 150;
  }

  bool RetireCaches(uint64_t now, bool drawing) {
    if (drawing) {
      hidden_since_.reset();
      retired_ = false;
      return false;
    }
    if (!hidden_since_) hidden_since_ = now;
    if (retired_ || now - *hidden_since_ < 60'000) return false;
    retired_ = true;
    return true;
  }

 private:
  std::optional<uint64_t> covered_since_;
  std::optional<uint64_t> hidden_since_;
  bool retired_ = false;
};

}  // namespace wlp::app
