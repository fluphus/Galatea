#pragma once

#include <algorithm>
#include <string_view>

namespace wlp::interaction::detail {

inline bool PlatformPopupClass(std::wstring_view name) noexcept {
    constexpr std::wstring_view suffix = L"QWindowToolSaveBits";
    if (!name.starts_with(L"Qt") || !name.ends_with(suffix) ||
        name.size() <= suffix.size() + 2) return false;
    const auto version = name.substr(2, name.size() - suffix.size() - 2);
    return version.size() <= 8 && std::all_of(version.begin(), version.end(), [](wchar_t c) {
        return c >= L'0' && c <= L'9';
    });
}

}  // namespace wlp::interaction::detail
