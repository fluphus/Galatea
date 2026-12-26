#pragma once

#include <windows.h>
#include <oleacc.h>
#include <wrl/client.h>

#include <algorithm>
#include <limits>
#include <new>
#include <optional>
#include <vector>

namespace wlp::interaction::detail {
namespace desktop_msaa_detail {

class Children {
public:
    explicit Children(LONG count) : values(static_cast<std::size_t>(count)) {}
    ~Children() {
        for (auto& value : values) ::VariantClear(&value);
    }

    Children(const Children&) = delete;
    Children& operator=(const Children&) = delete;

    std::vector<VARIANT> values;
};

inline VARIANT ChildId(LONG id) {
    VARIANT item{};
    item.vt = VT_I4;
    item.lVal = id;
    return item;
}

inline std::optional<LONG> Role(IAccessible* object, VARIANT item) {
    VARIANT role{};
    const HRESULT result = object->get_accRole(item, &role);
    const auto value = result == S_OK && role.vt == VT_I4 ? std::optional{role.lVal} : std::nullopt;
    ::VariantClear(&role);
    return value;
}

inline bool Offscreen(IAccessible* object, VARIANT item) {
    VARIANT state{};
    const HRESULT result = object->get_accState(item, &state);
    const bool offscreen = result == S_OK && state.vt == VT_I4 &&
                           (state.lVal & (STATE_SYSTEM_OFFSCREEN | STATE_SYSTEM_INVISIBLE)) != 0;
    ::VariantClear(&state);
    return offscreen;
}

}  // namespace desktop_msaa_detail

// The caller supplies a validated SysListView32, its physical client rect,
// and a native item count. Recheck all three before publishing the snapshot.
inline std::optional<std::vector<RECT>> ReadStandardIconBounds(HWND list, RECT list_rect,
                                                               int count) try {
    using Microsoft::WRL::ComPtr;
    using namespace desktop_msaa_detail;
    if (!list || ::IsRectEmpty(&list_rect) || count < 0 || count > 8192) return std::nullopt;
    if (count == 0) return std::vector<RECT>{};

    ComPtr<IAccessible> root;
    if (::AccessibleObjectFromWindow(list, static_cast<DWORD>(OBJID_CLIENT),
                                    IID_PPV_ARGS(root.GetAddressOf())) != S_OK || !root ||
        Role(root.Get(), ChildId(CHILDID_SELF)) != ROLE_SYSTEM_LIST) return std::nullopt;

    LONG reported = 0, obtained = 0;
    if (root->get_accChildCount(&reported) != S_OK || reported < count || reported > count + 1) {
        return std::nullopt;
    }
    Children children(reported);
    if (::AccessibleChildren(root.Get(), 0, reported, children.values.data(), &obtained) != S_OK ||
        obtained != reported) return std::nullopt;

    std::vector<RECT> bounds;
    std::vector<LONG> ids;
    bounds.reserve(static_cast<std::size_t>(count));
    ids.reserve(static_cast<std::size_t>(count));
    int items = 0;
    bool saw_window = false;
    for (const auto& child : children.values) {
        ComPtr<IAccessible> child_object;
        IAccessible* object = root.Get();
        VARIANT item = ChildId(CHILDID_SELF);
        if (child.vt == VT_I4 && child.lVal > CHILDID_SELF) {
            item = child;
            ids.push_back(child.lVal);
        } else if (child.vt == VT_DISPATCH && child.pdispVal &&
                   child.pdispVal->QueryInterface(IID_PPV_ARGS(child_object.GetAddressOf())) == S_OK &&
                   child_object) {
            object = child_object.Get();
        } else {
            return std::nullopt;
        }

        const auto role = Role(object, item);
        // Explorer can add its list header window to the MSAA enumeration.
        if (role == ROLE_SYSTEM_WINDOW && !saw_window && reported == count + 1) {
            saw_window = true;
            continue;
        }
        if (role != ROLE_SYSTEM_LISTITEM || ++items > count) return std::nullopt;

        LONG x = 0, y = 0, width = 0, height = 0;
        const HRESULT located = object->accLocation(&x, &y, &width, &height, item);
        if (FAILED(located)) return std::nullopt;
        if (width <= 0 || height <= 0) {
            if (!Offscreen(object, item)) return std::nullopt;
            continue;
        }
        if (located != S_OK || x > (std::numeric_limits<LONG>::max)() - width ||
            y > (std::numeric_limits<LONG>::max)() - height) return std::nullopt;

        const RECT rect{x, y, x + width, y + height};
        RECT clipped{};
        if (::IntersectRect(&clipped, &list_rect, &rect)) bounds.push_back(clipped);
    }
    std::sort(ids.begin(), ids.end());
    if (items != count || std::adjacent_find(ids.begin(), ids.end()) != ids.end()) return std::nullopt;
    return bounds;
} catch (const std::bad_alloc&) {
    return std::nullopt;
}

}  // namespace wlp::interaction::detail
