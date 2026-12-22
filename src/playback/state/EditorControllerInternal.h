#pragma once

#include "EditorController.h"

#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>

namespace playback::state::detail {

inline std::string replayPreferenceKey(std::filesystem::path const& path) {
    auto const utf8Path = path.lexically_normal().generic_u8string();
    return {reinterpret_cast<char const*>(utf8Path.data()), utf8Path.size()};
}

inline std::optional<ReplayFileIdentity> replayFileIdentity(std::filesystem::path const& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) return std::nullopt;
    auto const size = std::filesystem::file_size(path, ec);
    if (ec) return std::nullopt;
    auto const modified = std::filesystem::last_write_time(path, ec);
    if (ec) return std::nullopt;
    return ReplayFileIdentity{size, modified};
}

inline constexpr auto kAutosaveInterval = std::chrono::seconds(30);

} // namespace playback::state::detail
