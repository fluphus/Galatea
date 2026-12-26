#pragma once

#include <windows.h>

#include <array>
#include <optional>

namespace wlp::interaction::detail {

// A cursor-reading client polls ScreenToClient(GetCursorPos()). The real
// pointer belongs to the user. Only a verified invisible, mouse-transparent
// capture source may translate, and its physical client size is invariant.
inline constexpr LONG_PTR kInvisibleCaptureBits =
    WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT;

bool InvisibleCapture(HWND hwnd);

std::optional<POINT> MapCursorInput(POINT physical, SIZE client, SIZE input);

struct CursorPlacement {
    POINT parking{};
    SIZE client{};
    SIZE input{};  // The game's input extent. Empty uses the physical client.
};

struct AlignedMousePacket {
    UINT message = 0;
    WPARAM keys = 0;
    POINT client{};
};

enum class AlignmentStep { Idle, Waiting, Move, Press, Release, Wheel, Rejected };

// Pumped on the router's message thread after returning from the LL callback.
// Only contiguous moves coalesce. A down/up cannot be merged or reordered.
// All operations are local to one bound HWND. No hardware input is generated.
class CursorAlignment {
public:
    void Configure(HWND target, CursorPlacement placement);
    bool enabled() const { return target_ != nullptr; }
    bool busy() const {
        return pending() || pressed_ != 0 || hovering_ || displaced_ || parking_ ||
               recovering_ || retire_at_ != 0;
    }
    bool pending() const { return count_ != 0; }
    bool hovering() const { return hovering_; }
    bool recovering() const { return recovering_; }
    // An async move can arrive even after the original gesture was cancelled.
    // Check only a managed idle source. Never compete with a live translation.
    void CheckParking();
    // A completed async translation can correspond to an earlier pointer
    // sample. Return the matching source pixel alongside the delivered move.
    AlignmentStep TrackHover(ULONGLONG now, POINT cursor, POINT physical, HWND foreground, POINT& frame);
    void EndHover(bool target_alive);
    bool Enqueue(UINT message, WPARAM keys, POINT physical, ULONGLONG now);
    AlignmentStep Pump(ULONGLONG now, POINT cursor, HWND foreground);
    void Cancel(bool target_alive);
    DWORD Timeout(ULONGLONG now) const;

private:
    struct Pending {
        AlignedMousePacket packet{};
        ULONGLONG queued = 0;
        ULONGLONG press_ready_at = 0;
    };

    struct PointerPosition {
        POINT screen;
        POINT client;
        POINT frame{};
    };

    enum class Confirmation { Ready, Waiting, Lost };

    bool ReadWindow(WINDOWINFO* info) const;
    bool ReadTarget(WINDOWINFO* info) const;
    bool Translate(POINT origin);
    bool MoveOnMonitor(RECT window, POINT origin);
    bool Align(ULONGLONG now, RECT window, POINT origin);
    Confirmation ConfirmPosition(ULONGLONG now, POINT origin);
    void ReturnToParking(bool target_alive, bool defer = true);
    void PumpParking(ULONGLONG now, HWND foreground);
    void ForgetPlacement();
    void BeginRecovery();
    void RecoverParking(ULONGLONG now, HWND foreground);
    AlignmentStep Reject();
    void Pop();

    HWND target_ = nullptr;
    DWORD thread_ = 0;
    DWORD pid_ = 0;
    CursorPlacement placement_{};
    std::array<Pending, 32> queue_{};
    std::size_t first_ = 0;
    std::size_t count_ = 0;
    WPARAM pressed_ = 0;
    POINT last_client_{};
    POINT request_{};
    POINT previous_origin_{};
    std::optional<PointerPosition> last_pointer_;
    std::optional<PointerPosition> hover_request_;
    DWORD_PTR hover_delivery_ = 0;
    ULONGLONG hover_sent_at_ = 0;
    std::optional<ULONGLONG> parking_started_at_;
    bool hovering_ = false;
    bool displaced_ = false;
    bool awaiting_position_ = false;
    bool return_after_move_ = false;
    bool parking_ = false;
    bool recovering_ = false;
    DWORD_PTR recovery_probe_ = 0;
    ULONGLONG retry_at_ = 0;
    ULONGLONG retire_at_ = 0;
    ULONGLONG position_at_ = 0;
    ULONGLONG release_after_ = 0;
};

}  // namespace wlp::interaction::detail
