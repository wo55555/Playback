#pragma once
#include <cstdio>
#include <filesystem>
#include <system_error>
namespace playback::io {
[[nodiscard]] bool
renameNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

// Fallbacks claim the destination exclusively, but partial output may be visible if copying fails.
[[nodiscard]] bool
publishFileNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

// Unlike publication, a move must remove the source or roll back the newly claimed destination.
[[nodiscard]] bool
moveFileNoReplace(std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept;

[[nodiscard]] bool publishDirectoryNoReplace(
    std::filesystem::path const& src,
    std::filesystem::path const& dst,
    std::error_code&             ec
) noexcept;

[[nodiscard]] std::FILE* openExclusiveBinaryFile(std::filesystem::path const& path, std::error_code& ec) noexcept;


} // namespace playback::io
