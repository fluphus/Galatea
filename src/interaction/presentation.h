#pragma once

#include <windows.h>
#include <initializer_list>

namespace wlp::interaction::detail {

// The desktop child always remains the identity and coordinate space of a
// session. Publish the presentation HWND only after its region and target
// are usable. Validate both ends before trusting a cross-process property.
inline constexpr wchar_t kFloatClass[] = L"Galatea.FloatingGame";
inline constexpr wchar_t kFloatSurface[] = L"Galatea.FloatingSurface.1";
inline constexpr wchar_t kFloatOrigin[] = L"Galatea.FloatingOrigin.1";
inline constexpr wchar_t kHoverClass[] = L"Galatea.GameCursor";
inline constexpr wchar_t kHoverSurface[] = L"Galatea.HoverSurface.1";
// A per-window WM_SETCURSOR policy. Outside this client Windows delegates
// to the window under the pointer, even when this property remains armed.
inline constexpr wchar_t kGameCursor[] = L"Galatea.GameCursor.1";
inline constexpr UINT kRefreshGameCursor = WM_APP + 98;
inline constexpr wchar_t kPinRequested[] = L"Galatea.PinRequested.1";

inline HWND FloatingSurface(HWND layer) {
    const HWND surface = static_cast<HWND>(::GetPropW(layer, kFloatSurface));
    if (!surface || ::GetPropW(surface, kFloatOrigin) != layer ||
        ::GetAncestor(surface, GA_ROOT) != surface) return nullptr;
    DWORD pid = 0, surface_pid = 0;
    wchar_t name[64]{};
    if (!::GetWindowThreadProcessId(layer, &pid) ||
        !::GetWindowThreadProcessId(surface, &surface_pid) || surface_pid != pid ||
        !::GetClassNameW(surface, name, 64) || ::lstrcmpW(name, kFloatClass)) return nullptr;
    return surface;
}

inline HWND HoverLayer(HWND surface) {
    const auto layer = static_cast<HWND>(::GetPropW(surface, kHoverSurface));
    if (!layer || ::GetPropW(layer, kHoverSurface) != surface) return nullptr;
    DWORD owner = 0, pid = 0;
    wchar_t name[64]{};
    if (!::GetWindowThreadProcessId(surface, &pid) || !::GetWindowThreadProcessId(layer, &owner) ||
        owner != pid || !::GetClassNameW(surface, name, 64) || ::lstrcmpW(name, kHoverClass)) return nullptr;
    return layer;
}

inline bool CursorModifier() {
    for (const int key : {VK_CONTROL, VK_MENU, VK_SHIFT, VK_LWIN, VK_RWIN})
        if (::GetAsyncKeyState(key) & 0x8000) return true;
    return false;
}

inline bool PinRequested(HWND layer) {
    return layer && ::GetPropW(layer, kPinRequested) != nullptr;
}

}  // namespace wlp::interaction::detail
