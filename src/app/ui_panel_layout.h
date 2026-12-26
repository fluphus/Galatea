#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstddef>

namespace wlp::app::ui {

// Visible slots are reused while scrolling. There is no limit on library size.
inline constexpr int kMixerSlots = 32;
inline constexpr int kVolumeInset = 8;

// One layout describes both the native input controls and the painted surfaces.
// Coordinates are physical client pixels, prior to scrolling.
enum ControlId : int {
  kGamesList = 100,
  kAddGameButton,
  kRefreshButton,
  kBossButton,
  kShortcutsPage,
  kPreferencesPage,
  kBackButton,
  kHomePage,
  kProfilePage,
  kLaunchButton,
  kStartButton,
  kFocusButton,
  kStopButton,
  kVolumeTrackbar,
  kLastVolumeTrackbar = kVolumeTrackbar + kMixerSlots - 1,
  kInteractButton,
  kKeyboardButton,
  kPinButton,
  kLayoutButton,
  kPreviewMap,
  kSmaller,
  kLarger,
  kCenter,
  kFillScreen,
  kRaise,
  kUndo,
  kChoosePath,
  kMonitorCombo,
  kFullscreenCheck,
  kBorderlessCheck,
  kRememberPosCheck,
  kAutoAttachCheck,
  kInteractiveCheck,
  kKeyboardCheck,
  kMuteCheck,
  kAutoLaunchCheck,
  kResetLayoutButton,
  kBossHotkeyEdit,
  kLayoutHotkeyEdit,
  kFocusHotkeyEdit,
  kInteractHotkeyEdit,
  kPinHotkeyEdit,
  kPinAllHotkeyEdit,
  kPauseKeyboardHotkeyEdit,
  kRecordBoss,
  kRecordLayout,
  kRecordFocus,
  kRecordInteract,
  kRecordPin,
  kRecordPinAll,
  kRecordPauseKeyboard,
  kDefaultHotkeys,
  kSaveSettingsButton,
  kLoginCheck,
  kAutoTakeoverCheck,
  kHideTaskbarCheck,
  kAudioDuckCheck,
  kEcoCheck,
  kFolderButton,
  kAdminTaskButton,
  kExitButton,
  kMinimizeButton,
  kMaximizeButton,
  kCloseButton,
  kEndOfControls
};

enum class Page { Home, Profile, Shortcuts, Preferences };
enum class RunState { Offline, Running, Starting, Active };
inline constexpr int kDefaultPanelWidth = 1016;
inline constexpr int kDefaultPanelHeight = 652;
inline constexpr int kMinPanelWidth = 436;
inline constexpr int kMinPanelHeight = 360;
inline constexpr int kGameRow = 68;
inline constexpr int kCaptionHeight = 40;
inline constexpr int kBarHeight = 64;

inline constexpr size_t ControlIndex(int id) { return static_cast<size_t>(id - kGamesList); }
inline constexpr size_t kControlCount = ControlIndex(kEndOfControls);
// Native IDs are contiguous within the edit and record groups. Keyboard
// navigation pairs the two controls in each visible row instead.
inline constexpr auto kTabOrder = [] {
  std::array<int, kControlCount> ids{};
  for (int id = kGamesList; id < kEndOfControls; ++id) ids[ControlIndex(id)] = id;
  size_t next = ControlIndex(kBossHotkeyEdit);
  for (int i = 0; i <= kPauseKeyboardHotkeyEdit - kBossHotkeyEdit; ++i) {
    ids[next++] = kBossHotkeyEdit + i;
    ids[next++] = kRecordBoss + i;
  }
  return ids;
}();
inline constexpr bool VolumeControl(int id) { return id >= kVolumeTrackbar && id <= kLastVolumeTrackbar; }
inline constexpr bool HotkeyEdit(int id) { return id >= kBossHotkeyEdit && id <= kPauseKeyboardHotkeyEdit; }
inline constexpr bool OptionSwitch(int id) {
  return (id >= kFullscreenCheck && id <= kAutoLaunchCheck) || (id >= kLoginCheck && id <= kEcoCheck) ||
         id == kInteractButton || id == kKeyboardButton || id == kPinButton;
}
inline int ScaleForDpi(int value, UINT dpi) { return ::MulDiv(value, static_cast<int>(dpi), 96); }

struct PanelContext {
  bool native = false;
  bool other_active = false;
  bool has_preview = false;
  bool can_reset = false;
  int running_games = 0;
  bool operator==(const PanelContext&) const = default;
};

struct PanelLayout {
  int width = 0;
  int height = 0;
  int rail = 0;
  int row = 0;
  int mixer_rows = 0;
  RECT mixer{};
  bool compact = false;
  bool stacked = false;
  bool short_rail = false;
  RECT game_header{}, game_icon{}, game_path{}, first{}, second{}, third{}, footer{}, segment{};
  bool wrap_header = false;
  std::array<RECT, kControlCount> controls{};
  const RECT& operator[](int id) const { return controls[ControlIndex(id)]; }
  bool Visible(int id) const { return !::IsRectEmpty(&(*this)[id]); }
};

struct PanelViewport {
  PanelLayout layout;
  int width = 0;
  int height = 0;
};

inline PanelLayout LayoutControls(int page_width, int page_height, UINT dpi, Page page, RunState run,
                                  int outer_width = 0, PanelContext context = {}) {
  const auto s = [dpi](int v) { return ScaleForDpi(v, dpi); };
  const auto logical = [dpi](int v) { return static_cast<int>(static_cast<long long>(v) * 96 / dpi); };
  const int w = std::max(kMinPanelWidth, logical(page_width));
  const int h = std::max(kMinPanelHeight, logical(page_height));
  PanelLayout l;
  l.width = std::max(page_width, s(w));
  // The decision must stay stable while we reserve scrollbar space. Switching
  // to a compact rail here would give content *more* width after adding a bar.
  const int outer = outer_width > 0 ? std::max(kMinPanelWidth, logical(outer_width)) : w;
  l.compact = outer < 926;
  const int side = l.compact ? 76 : std::clamp(w / 5 + 15, 206, 256);
  const int margin = outer < 640 ? 14 : 32;
  const int available = w - side;
  const int inner = std::min(1100, available - 2 * margin);
  const int x = side + (available - inner) / 2;
  const int right = x + inner;
  // Reserving a scrollbar must not shrink the vertical spacing and make the
  // scrollbar redundant on the second measurement.
  const int gap = outer < 678 ? 12 : 16;
  const bool stacked = inner < (page == Page::Home ? 550 : 646);
  l.stacked = stacked;
  l.rail = s(side);

  const auto box = [&](int left, int top, int width, int height) {
    return RECT{s(left), s(top), s(left + width), s(top + height)};
  };
  const auto place = [&](ControlId id, int left, int top, int width, int height) {
    l.controls[ControlIndex(id)] = box(left, top, width, height);
  };
  const int caption = w < 620 ? 35 : 45;
  place(kMinimizeButton, w - caption * 3, 0, caption, kCaptionHeight);
  place(kMaximizeButton, w - caption * 2, 0, caption, kCaptionHeight);
  place(kCloseButton, w - caption, 0, caption, kCaptionHeight);
  const bool editing_available = run == RunState::Active && !context.native;
  const bool has_hosts = run == RunState::Active || context.other_active;
  const int top = kBarHeight;
  const int preferred_footer = outer < 678 ? 64 : 68;
  // A single left edge for game art, controls, section labels and feedback.
  const int gutter = inner < 640 ? 38 : 56;
  int bottom = top;
  if (page == Page::Home || page == Page::Profile) {
    const int tab = w < 620 ? 82 : 94;
    const int y = (top - 44) / 2;
    l.segment = box(x, y, tab * 2, 44);
    place(kHomePage, x, y + 2, tab, 38);
    place(kProfilePage, x + tab, y + 2, tab, 38);
  }
  if (page == Page::Home) {
    // The selected game and live controls precede the editor, even on a narrow display.
    l.wrap_header = inner < 594;
    const bool wrap = l.wrap_header;
    const bool short_page = h < 460 || (!editing_available && h < 550);
    const int head = wrap ? (short_page ? 112 : 134) : (short_page ? 84 : 102);
    l.game_header = box(x, top, inner, head);
    const int bw = wrap ? (run == RunState::Active ? (inner - 12) / 2 : inner) : 126;
    const int bh = short_page ? 38 : 42;
    // Anchor the primary action. On takeover, Stop must not occupy the old
    // launch button's centre or the pointer will be over a destructive action.
    const int bx = right - bw;
    const int row_y = top + (wrap ? head - bh : (head - bh) / 2);
    const int icon = wrap && short_page ? 56 : 64;
    const int center = wrap ? (top + row_y - 6) / 2 : top + head / 2;
    l.game_icon = box(x, center - icon / 2, icon, icon);
    switch (run) {
      case RunState::Offline:
        place(kLaunchButton, bx, row_y, bw, bh);
        break;
      case RunState::Running:
        place(kStartButton, bx, row_y, bw, bh);
        break;
      case RunState::Starting:
        place(kStopButton, bx, row_y, bw, bh);
        break;
      case RunState::Active:
        place(kFocusButton, bx, row_y, bw, bh);
        const int secondary = wrap ? inner - bw - 12 : 116;
        place(kStopButton, bx - 12 - secondary, row_y, secondary, bh);
        break;
    }
    const int y = top + head + gap;
    const int quick = short_page ? 46 : 60;
    const int start = x, end = right;
    const int column = (inner - gutter) / 2;
    if (editing_available) {
      l.first = box(x, y, inner, quick);
      const int between = std::clamp(inner / 32, 8, 24);
      const int third = (inner - 2 * between) / 3;
      place(kInteractButton, start, y + 2, third, quick - 4);
      place(kKeyboardButton, start + third + between, y + 2, inner - 2 * (third + between), quick - 4);
      place(kPinButton, end - third, y + 2, third, quick - 4);
    }
    const int layout_y = y + (editing_available ? quick + gap : 0);
    const int minimum = stacked ? (editing_available ? 226 : 184) : 246;
    const int section = std::clamp(h - layout_y - preferred_footer, minimum, stacked ? 306 : 420);
    l.second = box(x, layout_y, inner, section);
    if (editing_available) place(kLayoutButton, end - 116, layout_y + 13, 116, 34);
    const int width = end - start;
    const int commands = stacked ? width : width - column - gutter;
    const int group = stacked ? std::clamp(width * 45 / 100, 122, 172) : std::min(186, commands - 92);
    const int map_width = width - (stacked ? group + 18 : commands + gutter);
    const int map_top = layout_y + 58;
    const int map_height = section - (stacked && editing_available ? 130 : 78);
    if (editing_available || context.has_preview)
      place(kPreviewMap, start, map_top, map_width, map_height);
    if (editing_available) {
      const int middle = map_top + map_height / 2;
      if (!stacked && context.other_active) {
        const int row2_y = map_top + map_height - 36;
        const int row1_y = row2_y - 44;
        const int zoom_y = map_top + std::max(36, (row1_y - map_top - 36) / 2 + 10);
        place(kSmaller, end - group, zoom_y, 36, 36);
        place(kLarger, end - 36, zoom_y, 36, 36);
        const int half_cmd = (commands - 8) / 2;
        const int col2_left = end - commands + half_cmd + 8;
        place(kCenter, end - commands, row1_y, half_cmd, 36);
        place(kFillScreen, col2_left, row1_y, end - col2_left, 36);
        place(kRaise, end - commands, row2_y, half_cmd, 36);
        place(kUndo, col2_left, row2_y, end - col2_left, 36);
      } else {
        const int zoom_y = stacked ? middle + 7 : middle - 20;
        place(kSmaller, end - group, zoom_y, 36, 36);
        place(kLarger, end - 36, zoom_y, 36, 36);
        const int button_y =
            stacked ? layout_y + section - 54 : middle + std::clamp(map_height / 3, 48, 78) - 18;
        const int count = context.other_active ? 4 : 3;
        const int btn_gap = stacked && context.other_active ? 6 : 8;
        const int command = (commands - btn_gap * (count - 1)) / count;
        int cursor = end - commands;
        place(kCenter, cursor, button_y, command, 36);
        cursor += command + btn_gap;
        place(kFillScreen, cursor, button_y, command, 36);
        cursor += command + btn_gap;
        if (context.other_active) {
          place(kRaise, cursor, button_y, command, 36);
          cursor += command + btn_gap;
        }
        place(kUndo, cursor, button_y, end - cursor, 36);
      }
    }
    bottom = layout_y + section;
  } else if (page == Page::Profile) {
    l.wrap_header = inner < 550;
    const int head = l.wrap_header ? 116 : 100;
    const int icon = 64;
    const int center = top + (l.wrap_header ? 38 : head / 2);
    l.game_header = box(x, top, inner, head);
    l.game_icon = box(x, center - icon / 2, icon, icon);
    place(kChoosePath, right - 112, center - 19, 112, 38);
    const int path_left = x + icon + (l.wrap_header ? 14 : 18);
    l.game_path = l.wrap_header ? box(x, top + head - 30, inner, 24)
                                : box(path_left, center + 14, std::max(0, right - 128 - path_left), 24);
    const int a = stacked ? inner : (inner - gutter) / 2;
    const int b = stacked ? inner : inner - a - gutter;
    const int reset = context.can_reset ? 64 : 0;
    const int section =
        stacked ? 264 : std::clamp(h - top - head - gap * 2 - reset - preferred_footer, 276, 380);
    const int section2 = stacked ? 316 : section;
    const int y = top + head + gap;
    const int y2 = stacked ? y + section + gap : y;
    const int x2 = stacked ? x : x + a + gutter;
    l.first = box(x, y, a, section);
    l.second = box(x2, y2, b, section2);
    const int row_h = (section - 56) / 4;
    const int right_rows = kAutoLaunchCheck - kAutoAttachCheck + 1;
    const int row_h2 = (section2 - 56) / right_rows;
    place(kMonitorCombo, x, y + 50 + (row_h - 38) / 2, a, 38);
    for (int i = 0; i < 3; ++i) {
      place(static_cast<ControlId>(kFullscreenCheck + i), x, y + 50 + row_h * (i + 1), a, row_h);
    }
    for (int i = 0; i < right_rows; ++i) {
      place(static_cast<ControlId>(kAutoAttachCheck + i), x2, y2 + 50 + row_h2 * i, b, row_h2);
    }
    bottom = y2 + section2 + gap;
    if (context.can_reset) {
      l.third = box(x, bottom, inner, reset);
      place(kResetLayoutButton, right - 112, bottom + (reset - 38) / 2, 112, 38);
      bottom += reset;
    }
  } else {
    const bool narrow = inner < 588;
    const bool keys = page == Page::Shortcuts;
    place(kBackButton, x, 16, 36, 36);
    const int y = top + 6;
    const int rows = keys ? kPauseKeyboardHotkeyEdit - kBossHotkeyEdit + 1 : 5;
    const bool short_keys = keys && !narrow && h < 534;
    const int min_row = keys ? (narrow ? 74 : short_keys ? 44 : 48) : 64;
    const int row = std::clamp((h - y - 174) / rows, min_row, keys ? 102 : 92);
    const int section = rows * row + 16;
    l.first = box(x, y, inner, section);
    for (int i = 0; i < rows; ++i) {
      const int start = y + 8 + row * i;
      if (keys) {
        const int field = narrow ? inner - 80 : std::clamp(inner * 31 / 100, 185, 284);
        const int field_y = narrow ? start + row - 39 : start + (row - 24) / 2;
        place(static_cast<ControlId>(kBossHotkeyEdit + i), right - field - 80, field_y, field, 24);
        place(static_cast<ControlId>(kRecordBoss + i), right - 70, field_y - 7, 70, 38);
      } else {
        place(static_cast<ControlId>(kLoginCheck + i), x, start, inner, row);
      }
    }
    const int buttons = y + section + (short_keys ? 12 : 20);
    if (keys) {
      place(kDefaultHotkeys, x, buttons, 144, 40);
      place(kSaveSettingsButton, right - 134, buttons, 134, 40);
    } else {
      const int btn_gap = inner < 420 ? 6 : 10;
      const int action = inner < 420 ? (inner - btn_gap * 2) / 3 : 124;
      place(kFolderButton, x, buttons, action, 40);
      place(kAdminTaskButton, x + action + btn_gap, buttons, action, 40);
      place(kExitButton, right - action, buttons, action, 40);
    }
    bottom = buttons + 40;
  }
  // Give up padding around the two-line hint before introducing a scrollbar.
  // Compact and desktop controls still fit at 520x640 and 1024x600.
  constexpr int minimum_footer = 52;
  const int virtual_height = std::max(bottom + minimum_footer, h);
  l.height = std::max(page_height, s(virtual_height));
  l.footer = box(x, bottom, inner, std::min(virtual_height - bottom, 92));

  const int rail_w = side - 1;
  const int rail_h = h;
  l.short_rail = rail_h < 490;
  const int list_top = l.short_rail ? 50 : 104;
  const int refresh_x = l.compact ? 39 : side - 44;
  const int toolbar = l.short_rail ? (l.compact ? 22 : 8) : 63;
  const int item_height = l.short_rail && l.compact ? 28 : 34;
  place(kRefreshButton, refresh_x, toolbar, 32, item_height);
  const int add_width = l.compact || l.short_rail ? 32 : 108;
  place(kAddGameButton, l.compact ? 5 : l.short_rail ? refresh_x - 38 : 12, toolbar, add_width, item_height);
  // Keep the controls for at least two installed games within reach on
  // short displays. These heights are independent of the main page scroll.
  const bool tight = rail_h < 420;
  const bool dense = rail_h < 550;
  const int row = tight ? 48 : dense ? 54 : kGameRow;
  l.row = s(row);
  const int nav = tight ? 34 : dense ? 40 : 50;
  const int nav_h = tight ? 32 : dense ? 38 : 44;
  const int preferences = rail_h - nav - (tight ? 4 : dense ? 8 : 16);
  const int shortcuts = preferences - nav;
  const int boss = shortcuts - nav - (dense ? 2 : 6);
  if (has_hosts) place(kBossButton, 0, boss, rail_w, nav_h);
  place(kShortcutsPage, 0, shortcuts, rail_w, nav_h);
  place(kPreferencesPage, 0, preferences, rail_w, nav_h);

  const int mixer_bottom = (has_hosts ? boss : shortcuts) - (dense ? 5 : 12);
  const int space = mixer_bottom - list_top - 2 * row - 6;
  const int preferred = tight ? 44 : dense ? 50 : 58;
  const int stride = std::clamp(space / std::max(1, context.running_games), 44, preferred);
  l.mixer_rows = std::clamp(context.running_games, 0, std::clamp(space / stride, 2, kMixerSlots));
  const int mixer_top = mixer_bottom - stride * l.mixer_rows;
  l.mixer = box(0, mixer_top, rail_w, mixer_bottom - mixer_top);
  const int margin_x = l.compact ? 5 : 15;
  const int bar_h = stride < 48 ? 23 : stride < 54 ? 25 : 28;
  for (int i = 0; i < l.mixer_rows; ++i) {
    place(static_cast<ControlId>(kVolumeTrackbar + i), margin_x, mixer_top + stride * (i + 1) - bar_h - 2,
          rail_w - margin_x * 2, bar_h);
  }
  const int capacity = std::max(2, (mixer_top - list_top - 6) / row);
  place(kGamesList, 0, list_top, rail_w, capacity * row);
  // The native list rounds each row separately at fractional DPI.
  auto& list = l.controls[ControlIndex(kGamesList)];
  list.bottom = std::min<LONG>(list.top + capacity * l.row, s(mixer_top));
  return l;
}

inline PanelViewport LayoutViewport(int width, int height, int bar_width, int bar_height, UINT dpi, Page page,
                                    RunState run, PanelContext context = {}) {
  bool vertical = false, horizontal = false;
  for (;;) {
    const int w = std::max(1, width - (vertical ? bar_width : 0));
    const int h = std::max(1, height - (horizontal ? bar_height : 0));
    auto layout = LayoutControls(w, h, dpi, page, run, width, context);
    const bool v = !vertical && layout.height > h;
    const bool u = !horizontal && layout.width > w;
    if (!v && !u) return {layout, w, h};
    vertical |= v;
    horizontal |= u;
  }
}

inline RECT ClampToWorkArea(const RECT& window, const RECT& work_area) {
  const LONG width = std::min(window.right - window.left, work_area.right - work_area.left);
  const LONG height = std::min(window.bottom - window.top, work_area.bottom - work_area.top);
  const LONG x = std::clamp(window.left, work_area.left, work_area.right - width);
  const LONG y = std::clamp(window.top, work_area.top, work_area.bottom - height);
  return {x, y, x + width, y + height};
}

}  // namespace wlp::app::ui
