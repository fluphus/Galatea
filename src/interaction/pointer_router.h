#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "input_policy.h"

namespace wlp::interaction {

class PointerRouter {
public:
    PointerRouter();
    ~PointerRouter();

    PointerRouter(const PointerRouter&) = delete;
    PointerRouter& operator=(const PointerRouter&) = delete;

    bool Start(HWND layer, HWND target, DWORD target_pid, InputPolicy policy = {});
    void Stop();
    void SetMode(bool visible, bool passthrough, bool editing);
    // Opt-in per-game hover keyboard routing: forwards keystrokes while the
    // physical cursor rests over this game's exposed wallpaper picture.
    void SetKeyboardPassthrough(bool enabled);
    struct ReservedHotkey {
        UINT virtual_key = 0;
        UINT modifiers = 0;
        bool operator==(const ReservedHotkey&) const = default;
    };
    void SetReservedHotkeys(std::vector<ReservedHotkey> hotkeys);
    // Only enable for a managed full-size source whose transparency has
    // been verified. Ordinary windows use direct client messages.
    // A player may still normalize input against its original game viewport.
    // This does not change the client, capture frame, layout or popup sizes.
    void SetCursorAlignment(bool enabled, POINT parking, SIZE physical_client,
                            SIZE input = {});
    void Publish(const std::vector<RECT>& tiles, const std::vector<RECT>& drawn,
                 SIZE canvas, SIZE source);
    // Publish after the main geometry. Each rectangle maps the full popup
    // into its main tile in physical canvas pixels. Empty drawings pause
    // popup input. A null HWND withdraws the popup.
    void SetPopup(HWND popup, DWORD pid, SIZE source, const std::vector<RECT>& drawn);
    // Render-thread handshake. Input delivery alone never proves that
    // the game drew a software cursor. Coordinates are in the source frame.
    // A zero timestamp requests the current position. For WGC use the
    // frame's SystemRelativeTime in 100 ns units, not the delivery time.
    // motion counts distinct physical moves independently of asynchronous
    // positioning. Two identical confirmed pixels can still be in transit.
    std::optional<POINT> CursorSample(int64_t frame_stamp = 0, uint64_t* motion = nullptr);
    // Beginning of the current eligible, button-free hover (GetTickCount64).
    // Zero for gestures, popups and adapters without that opt-in.
    ULONGLONG CursorHoverStart();
    void ReportCursorPicture(bool seen);
    bool TakeLayout(std::size_t* index, RECT* rect, bool* finished);

    // Use 0 to clear a binding. Wheel up and down are 0x100 and 0x101.
    void SetBossHotkey(UINT virtual_key, UINT modifiers);
    bool TakeBossHotkey();

#if WLP_POINTER_QA
    // Routes a fixture event without generating system input or installing a hook.
    bool DispatchForTest(UINT message, POINT screen, DWORD mouse_data, bool alt);
    bool DispatchInputForTest(UINT message, const MSLLHOOKSTRUCT& event, UINT modifiers);
    bool DispatchThroughForTest(PointerRouter& next, UINT message, POINT screen,
                                DWORD mouse_data, bool alt);
    bool DispatchKeyForTest(UINT message, const KBDLLHOOKSTRUCT& event, UINT modifiers,
                            POINT cursor);
    bool DispatchKeyThroughForTest(PointerRouter& next, UINT message, const KBDLLHOOKSTRUCT& event,
                                   UINT modifiers, POINT cursor);
#endif

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace wlp::interaction
