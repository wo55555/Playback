#include "playback/core/replay/ReplayWorldSpec.h"

#include <uuid.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback::core::replay {

namespace {

constexpr std::string_view kReplayWorldIdPrefix = "__playback_replay_world__";

[[nodiscard]] bool isSafeIdChar(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '-' || ch == '_';
}

[[nodiscard]] std::string pathFilenameUtf8(std::filesystem::path const& path) {
    auto const u8 = path.filename().u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

} // namespace

std::string_view replayWorldIdPrefix() noexcept { return kReplayWorldIdPrefix; }

bool isReplayWorldId(std::string_view levelId) noexcept {
    if (!levelId.starts_with(kReplayWorldIdPrefix)) return false;
    auto const suffix = levelId.substr(kReplayWorldIdPrefix.size());
    if (suffix.empty()) return false;
    return std::all_of(suffix.begin(), suffix.end(), isSafeIdChar);
}

std::string createReplayWorldId() {
    thread_local std::mt19937 generator([] {
        std::random_device          device;
        std::array<unsigned int, 4> seeds{device(), device(), device(), device()};
        std::seed_seq               seq(seeds.begin(), seeds.end());
        return std::mt19937(seq);
    }());
    auto const                id = uuids::uuid_random_generator(generator)();
    return std::string(kReplayWorldIdPrefix) + uuids::to_string(id);
}

std::vector<std::string>
findStaleReplayWorldIds(std::filesystem::path const& worldsRoot, std::string_view activeLevelId) {
    std::vector<std::string> staleIds;
    if (worldsRoot.empty()) return staleIds;

    std::error_code ec;
    if (!std::filesystem::exists(worldsRoot, ec) || ec || !std::filesystem::is_directory(worldsRoot, ec) || ec) {
        return staleIds;
    }

    std::filesystem::directory_iterator it(worldsRoot, std::filesystem::directory_options::skip_permission_denied, ec);
    if (ec) return staleIds;

    for (auto const& entry : it) {
        std::error_code entryEc;
        if (!entry.is_directory(entryEc) || entryEc) continue;

        std::string name = pathFilenameUtf8(entry.path());
        if (isReplayWorldId(name) && (activeLevelId.empty() || name != activeLevelId)) {
            staleIds.push_back(std::move(name));
        }
    }

    std::sort(staleIds.begin(), staleIds.end());
    return staleIds;
}

} // namespace playback::core::replay
