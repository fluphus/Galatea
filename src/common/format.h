// Minimal wide-string formatting helpers.
//
// C++20 does not ship std::format on all toolchains, but MSVC 19.29+ does.
// This is the single place that depends on <format>; a fallback can be added
// here without touching call sites.
#pragma once

#include <format>
#include <string>
#include <string_view>

namespace wlp {

// Formats a wide format string. Returns the raw format string on formatting
// errors instead of throwing (diagnostics must never take down the host).
template <typename... Args>
[[nodiscard]] std::wstring Format(std::wstring_view fmt, Args&&... args) {
  if constexpr (sizeof...(Args) == 0U) {
    return std::wstring(fmt);
  } else {
    // Named forwarding-reference parameters are lvalues; make_wformat_args
    // requires lvalues (it stores non-const references).
    try {
      return std::vformat(fmt, std::make_wformat_args(args...));
    } catch (const std::format_error&) {
      return std::wstring(fmt);
    }
  }
}

}  // namespace wlp
