#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <string_view>

namespace playback::core::util {

// Converts a filesystem path to UTF-8 without going through the platform ANSI code page.
[[nodiscard]] inline std::string pathToUtf8(std::filesystem::path const& path) {
    auto const u8 = path.u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

// Constructs a filesystem path from UTF-8 text portably on Windows and POSIX/Android.
[[nodiscard]] inline std::filesystem::path utf8ToPath(std::string_view utf8) {
    std::u8string u8(utf8.size(), u8'\0');
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        u8[i] = static_cast<char8_t>(static_cast<unsigned char>(utf8[i]));
    }
    return std::filesystem::path(u8);
}

[[nodiscard]] inline std::string normalizeForwardSlashes(std::string_view value) {
    std::string normalized(value);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    return normalized;
}

} // namespace playback::core::util
