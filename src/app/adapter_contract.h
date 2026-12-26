#pragma once

#include <memory>
#include <optional>

#include "app/game_window.h"
#include "interaction/input_policy.h"

namespace wlp::app {

// Built once for one observed process/window identity. Never inferred from a
// profile name, layout key, title or a command sent by the control panel.
struct AdapterPolicy {
  interaction::InputPolicy input{};
  bool align_cursor = false;
  bool prefer_left = false;
  const wchar_t* overlay_exe = nullptr;

  bool HasOverlay() const { return overlay_exe && *overlay_exe && input.popup_class; }
};

struct OverlayRule {
  std::wstring owner_exe, child_exe;
  interaction::PopupClassFilter accepts = nullptr;

  bool enabled() const { return !owner_exe.empty() && !child_exe.empty() && accepts; }
};

// Compiled adapters may keep per-window state. All callbacks run on the host
// thread, not the input hook. The host owns the journal, guard and final restore.
class GameAdapter {
 public:
  explicit GameAdapter(AdapterPolicy values = {}) : policy(values) {}
  virtual ~GameAdapter() = default;
  GameAdapter(const GameAdapter&) = delete;
  GameAdapter& operator=(const GameAdapter&) = delete;

  const AdapterPolicy policy;
  virtual bool EnterCapture(GameWindow& window) { return window.ApplyCapture(); }
  virtual bool EnterNative(GameWindow& window, bool correct_size) { return window.ApplyNative(correct_size); }
  virtual SIZE InputViewport(const GameWindow&) const { return {}; }
  // A client that can tell us directly takes priority. With no signal, use
  // the shared frame check. This says nothing about click routing.
  virtual std::optional<bool> DrawsCursor() const { return std::nullopt; }
  // A new visible interval begins only after a successful presentation.
  // Suspension always retires the router first, including on rebind/exit.
  virtual void Presented(const GameWindow&) {}
  virtual void Suspend() noexcept {}
};

using AdapterFactory = std::unique_ptr<GameAdapter> (*)();
struct NativeBinding {
  std::wstring_view name;
  AdapterFactory create;
};

template <class T>
std::unique_ptr<GameAdapter> MakeAdapter() {
  return std::make_unique<T>();
}

}  // namespace wlp::app
