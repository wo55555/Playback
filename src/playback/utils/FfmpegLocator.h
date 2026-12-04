#pragma once

#include "playback/ports/PlatformHost.h"

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

namespace playback::utils {

// Quotes a single argument following Windows CreateProcessW / CommandLineToArgvW backslash+quote rules.
[[nodiscard]] inline std::wstring quoteWindowsArg(std::wstring_view arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring_view::npos) return std::wstring(arg);
    std::wstring result;
    result.reserve(arg.size() + 2);
    result.push_back(L'"');
    size_t backslashes = 0;
    for (wchar_t const ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
            continue;
        }
        if (ch == L'"') {
            result.append(backslashes * 2 + 1, L'\\');
            result.push_back(L'"');
            backslashes = 0;
            continue;
        }
        result.append(backslashes, L'\\');
        backslashes = 0;
        result.push_back(ch);
    }
    result.append(backslashes * 2, L'\\');
    result.push_back(L'"');
    return result;
}

#if defined(_WIN32)
namespace detail {

[[nodiscard]] inline std::optional<std::filesystem::path> findFfmpegInDir(std::filesystem::path const& dir) {
    if (dir.empty()) return std::nullopt;
    std::error_code ec;
    auto const      inTools = dir / "tools" / "ffmpeg.exe";
    if (std::filesystem::is_regular_file(inTools, ec)) return inTools;
    auto const direct = dir / "ffmpeg.exe";
    if (std::filesystem::is_regular_file(direct, ec)) return direct;
    return std::nullopt;
}

} // namespace detail
#endif

// Locates ffmpeg.exe: checks extraSearchDir (if non-empty), then platformHost().modDir(), then PATH.
[[nodiscard]] inline std::optional<std::filesystem::path> locateFfmpeg(
    std::filesystem::path const& extraSearchDir = {}
) {
#if defined(_WIN32)
    if (auto found = detail::findFfmpegInDir(extraSearchDir)) return found;
    if (auto found = detail::findFfmpegInDir(ports::platformHost().modDir())) return found;

    DWORD const required = SearchPathW(nullptr, L"ffmpeg.exe", nullptr, 0, nullptr, nullptr);
    if (required == 0) return std::nullopt;
    std::vector<wchar_t> buffer(static_cast<size_t>(required) + 1);
    DWORD const          copied =
        SearchPathW(nullptr, L"ffmpeg.exe", nullptr, static_cast<DWORD>(buffer.size()), buffer.data(), nullptr);
    if (copied == 0 || copied >= buffer.size()) return std::nullopt;
    return std::filesystem::path(std::wstring(buffer.data(), copied));
#else
    (void)extraSearchDir;
    return std::nullopt;
#endif
}

// Returns the cached ffmpeg executable path (modDir/tools/ffmpeg.exe, modDir/ffmpeg.exe, or PATH), or empty if absent.
[[nodiscard]] inline std::filesystem::path const& cachedFfmpegExecutable() {
    static std::filesystem::path const path = locateFfmpeg().value_or(std::filesystem::path{});
    return path;
}

} // namespace playback::utils
