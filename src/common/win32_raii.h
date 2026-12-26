// Win32 RAII wrappers. Header-only and intentionally small.
#pragma once

#include <windows.h>

#include <utility>

namespace wlp::win32 {

struct HandleTraits {
  using handle_type = HANDLE;
  static handle_type invalid() noexcept { return INVALID_HANDLE_VALUE; }
  static bool valid(handle_type h) noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
  static void close(handle_type h) noexcept {
    if (valid(h)) {
      ::CloseHandle(h);
    }
  }
};

// Owns an HWND and destroys it. Do NOT use for borrowed windows (Progman etc.).
struct HwndTraits {
  using handle_type = HWND;
  static handle_type invalid() noexcept { return nullptr; }
  static bool valid(handle_type h) noexcept { return h != nullptr && ::IsWindow(h) != FALSE; }
  static void close(handle_type h) noexcept {
    if (h != nullptr && ::IsWindow(h) != FALSE) {
      ::DestroyWindow(h);
    }
  }
};

struct ModuleTraits {
  using handle_type = HMODULE;
  static handle_type invalid() noexcept { return nullptr; }
  static bool valid(handle_type h) noexcept { return h != nullptr; }
  static void close(handle_type h) noexcept {
    if (h != nullptr) {
      ::FreeLibrary(h);
    }
  }
};

template <typename Traits>
class Unique {
 public:
  using handle_type = typename Traits::handle_type;

  Unique() noexcept : handle_(Traits::invalid()) {}
  explicit Unique(handle_type handle) noexcept : handle_(handle) {}
  ~Unique() { reset(); }

  Unique(const Unique&) = delete;
  Unique& operator=(const Unique&) = delete;

  Unique(Unique&& other) noexcept : handle_(other.release()) {}
  Unique& operator=(Unique&& other) noexcept {
    if (this != &other) {
      reset(other.release());
    }
    return *this;
  }

  [[nodiscard]] handle_type get() const noexcept { return handle_; }
  [[nodiscard]] bool valid() const noexcept { return Traits::valid(handle_); }
  explicit operator bool() const noexcept { return valid(); }

  [[nodiscard]] handle_type release() noexcept {
    const handle_type handle = handle_;
    handle_ = Traits::invalid();
    return handle;
  }

  void reset(handle_type handle = Traits::invalid()) noexcept {
    if (handle_ != handle) {
      Traits::close(handle_);
      handle_ = handle;
    }
  }

 private:
  handle_type handle_;
};

using UniqueHandle = Unique<HandleTraits>;
using UniqueHwnd = Unique<HwndTraits>;
using UniqueModule = Unique<ModuleTraits>;

// Executes a cleanup lambda at scope exit unless released.
template <typename Fn>
class ScopeExit {
 public:
  explicit ScopeExit(Fn&& fn) noexcept : fn_(std::move(fn)) {}
  ~ScopeExit() {
    if (active_) {
      fn_();
    }
  }

  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;

  void Release() noexcept { active_ = false; }

 private:
  Fn fn_;
  bool active_ = true;
};

template <typename Fn>
[[nodiscard]] ScopeExit<Fn> MakeScopeExit(Fn&& fn) {
  return ScopeExit<Fn>(std::forward<Fn>(fn));
}

}  // namespace wlp::win32
