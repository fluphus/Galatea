// Wallpaper project — services/common/Utf8Path.h
// Converts a UTF-8 std::string path into std::filesystem::path without the
// deprecated std::filesystem::u8path (C++20).  Keeps all config/log/state paths
// UTF-8 on disk and in JSON regardless of the process ANSI code page.
#pragma once

#include <filesystem>
#include <string>

namespace wp {

inline std::filesystem::path Utf8Path(const std::string& utf8) {
    const auto* begin = reinterpret_cast<const char8_t*>(utf8.data());
    return std::filesystem::path(std::u8string(begin, begin + utf8.size()));
}

}  // namespace wp
