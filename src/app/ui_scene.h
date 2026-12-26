#pragma once

#include "app/game_discovery.h"
#include "app/ui_panel_layout.h"
#include "app/ui_control_state.h"
#include "app/ui_live_snapshot.h"

#include <memory>
#include <string>
#include <vector>

namespace wlp::app::ui {

// Native hotkey EDITs and the Direct2D canvas meet cleanly on flat Tokyo Night surfaces.
inline constexpr COLORREF kPanelBackground = RGB(23, 25, 32);    // #171920
inline constexpr COLORREF kFieldBackground = RGB(26, 27, 33);    // #1a1b21
inline constexpr COLORREF kPanelForeground = RGB(214, 217, 228); // #d6d9e4

struct PeerTile {
  std::wstring name;
  RECT tile{};
  bool operator==(const PeerTile& other) const {
    return name == other.name && ::EqualRect(&tile, &other.tile) != FALSE;
  }
};

struct GameRow {
  std::wstring name;
  std::wstring detail;
  RunState state = RunState::Offline;
  std::wstring adaptation = L"通用窗口";
  GameIcon icon{};
  int volume = 80;
  ProcessIdentity process{};
  bool pinned = false;
  bool native = false;
  bool operator==(const GameRow&) const = default;
};

struct ControlView {
  std::wstring caption;
  bool enabled = true;
  bool checked = false;
};

struct PanelView {
  Page page = Page::Home;
  RunState run = RunState::Offline;
  int hover = 0, down = 0, focus = 0, hover_row = -1;
  int hover_mute = -1;
  bool hover_path = false;
  int selected = -1, top = 0;
  int mixer_top = 0;
  int scroll_x = 0, scroll_y = 0;
  int width = 0, height = 0;
  int recording = 0;
  int animation = 0;
  float progress = 1.0f;
  bool maximized = false;
  bool configured = false;
  bool default_interactive = true;
  bool default_keyboard = false;
  bool auto_attach = true;
  bool auto_takeover = false;
  bool fullscreen = true;
  bool custom = false;
  bool saved = false;
  bool can_reset = false;
  bool launching = false;
  bool restoring = false;
  bool interrupted = false;
  bool error = false;
  bool high_contrast = false;
  LiveSnapshot live;
  std::vector<PeerTile> peers;
  bool previewing = false;
  RECT preview{};
  std::wstring subtitle;
  std::wstring monitor;
  std::wstring path;
  std::wstring path_status;
  bool path_missing = false;
  bool scanning = false;
  std::wstring shortcut;
  std::wstring interact_shortcut;
  std::wstring pin_shortcut;
  std::wstring pause_keyboard_shortcut;
  bool shortcuts_dirty = false;
  std::wstring note;
  std::wstring version;
  std::vector<GameRow> games;
  // One mixer entry per actual process. The library also contains offline
  // games and can show multiple windows sharing the same audio session.
  std::vector<int> mixer;
  std::array<ControlView, kControlCount> controls{};
  const ControlView& operator[](int id) const { return controls[ControlIndex(id)]; }
  void RebuildMixer() {
    mixer.clear();
    for (int i = 0; i < static_cast<int>(games.size()); ++i) {
      const auto& game = games[i];
      if (!game.process.pid || game.state == RunState::Offline) continue;
      const auto same = std::find_if(mixer.begin(), mixer.end(),
                                     [&](int row) { return games[row].process == game.process; });
      if (same == mixer.end())
        mixer.push_back(i);
      else if (game.state == RunState::Active && games[*same].state != RunState::Active)
        *same = i;
    }
  }
  int MixerRow(int id) const {
    if (!VolumeControl(id)) return -1;
    const int index = mixer_top + id - kVolumeTrackbar;
    return index >= 0 && index < static_cast<int>(mixer.size()) ? mixer[index] : -1;
  }
  int SelectedMixerIndex() const {
    if (selected < 0 || selected >= static_cast<int>(games.size())) return -1;
    for (int i = 0; i < static_cast<int>(mixer.size()); ++i)
      if (games[mixer[i]].process == games[selected].process) return i;
    return -1;
  }
  std::wstring MixerName(int row) const {
    const auto& item = games[row];
    for (int other : mixer)
      if (other != row && games[other].name == item.name)
        return item.name + L" · " + std::to_wstring(item.process.pid);
    return item.name;
  }
  PanelContext Context() const {
    bool other_active = false;
    for (size_t i = 0; i < games.size(); ++i)
      if (static_cast<int>(i) != selected && games[i].state == RunState::Active &&
          (run != RunState::Active || (!games[i].native && games[i].pinned == live.pinned))) {
        other_active = true;
        break;
      }
    return {live.mode == LiveMode::Native, other_active, saved && live.has_tile, can_reset,
            static_cast<int>(mixer.size())};
  }
};

inline bool CaptionButton(int id) { return id >= kMinimizeButton && id <= kCloseButton; }
inline bool FixedControl(int id) { return id <= kProfilePage || VolumeControl(id) || CaptionButton(id); }
inline int FixedHeader(const PanelLayout& layout) {
  return ::IsRectEmpty(&layout.game_header) ? layout.first.top : layout.game_header.top;
}

// The caption, rail and feedback strip stay put. Use the same pixel limits for
// Direct2D, the HWND regions, keyboard focus and the scroll thumb.
struct PanelScroll {
  int bottom = 0;
  int limit = 0;
  RECT track{};
  RECT thumb{};
  int Travel() const { return (track.bottom - track.top) - (thumb.bottom - thumb.top); }
};
inline PanelScroll MeasureScroll(const PanelLayout& layout, int width, int height, UINT dpi, int y) {
  const auto d = [dpi](int n) { return ScaleForDpi(n, dpi); };
  PanelScroll out;
  out.bottom = height;
  if (layout.height <= height) return out;
  const int top = FixedHeader(layout);
  const bool compact = layout.footer.right - layout.footer.left < d(540);
  out.bottom = std::max(top + 1, height - d(compact ? 58 : 52));
  const int page = out.bottom - top;
  const int length = layout.footer.top - top + d(6);
  out.limit = std::max(0, length - page);
  if (!out.limit || page <= d(36)) return out;
  out.track = {width - d(19), top + d(2), width - d(6), out.bottom - d(2)};
  const int extent = out.track.bottom - out.track.top;
  const int size = std::clamp(::MulDiv(extent, page, length), d(26), extent);
  out.thumb = out.track;
  out.thumb.top += ::MulDiv(std::clamp(y, 0, out.limit), extent - size, out.limit);
  out.thumb.bottom = out.thumb.top + size;
  return out;
}

// Viewport clipping lives in the parent. All hit targets follow the same
// transformation, including on fractional DPI displays and in small windows.
inline RECT ControlBounds(const PanelLayout& layout, int id, int sx, int sy) {
  RECT r = layout[id];
  if (!::IsRectEmpty(&r)) ::OffsetRect(&r, -sx, FixedControl(id) ? 0 : -sy);
  return r;
}

// Clickable mute toggle directly over the speaker icon (or game icon in compact mode).
inline RECT MixerMuteBounds(const PanelLayout& layout, int slot, UINT dpi, int scroll_x = 0) {
  if (slot < 0 || slot >= layout.mixer_rows) return {};
  const RECT bar = layout[kVolumeTrackbar + slot];
  if (::IsRectEmpty(&bar)) return {};
  const auto d = [dpi](int n) { return ScaleForDpi(n, dpi); };
  const int stride = layout.mixer_rows > 0 ? (layout.mixer.bottom - layout.mixer.top) / layout.mixer_rows : 0;
  const int label_offset = stride < d(48) ? d(9) : d(11);
  const int cy = bar.top - label_offset;
  const int left = bar.left + d(kVolumeInset) - d(4) - scroll_x;
  const int size = d(layout.compact ? 22 : 24);
  return {left, cy - size / 2, left + size, cy + size / 2};
}

// Show an editable shortcut and its Record button together. Native EDIT
// painting (especially WM_PRINT) can extend past a partially clipped region.
inline int ShortcutRecord(int id) { return HotkeyEdit(id) ? kRecordBoss + id - kBossHotkeyEdit : id; }
inline bool ShortcutFits(const PanelLayout& layout, int id, int scroll_y, int bottom) {
  const int record = ShortcutRecord(id);
  if (record < kRecordBoss || record > kRecordPauseKeyboard) return true;
  return layout[record].top - scroll_y >= FixedHeader(layout) && layout[record].bottom - scroll_y <= bottom;
}

class Scene {
 public:
  Scene();
  ~Scene();
  Scene(const Scene&) = delete;
  Scene& operator=(const Scene&) = delete;
  void Release();
  bool Render(const PanelLayout& layout, const PanelView& view, UINT dpi, const RECT* damage = nullptr);
  HDC Frame() const;

 private:
  struct State;
  std::unique_ptr<State> state_;
};

}  // namespace wlp::app::ui
