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

[[nodiscard]] std::string pathFilenameUtf8(std::filesystem::path const& path) {
    auto const u8 = path.filename().u8string();
    return std::string(reinterpret_cast<char const*>(u8.data()), u8.size());
}

} // namespace

std::string_view replayWorldIdPrefix() noexcept { return kReplayWorldIdPrefix; }

bool isReplayWorldId(std::string_view levelId) noexcept {
    if (!levelId.starts_with(kReplayWorldIdPrefix)) return false;
    auto const suffix = levelId.substr(kReplayWorldIdPrefix.size());
    // Match the canonical lowercase spelling emitted by uuids::to_string, without allocating.
    if (suffix.size() != 36) return false;
    for (std::size_t i = 0; i < suffix.size(); ++i) {
        char const ch = suffix[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (ch != '-') return false;
        } else if (!(ch >= '0' && ch <= '9') && !(ch >= 'a' && ch <= 'f')) {
            return false;
        }
    }
    return true;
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
        if (!std::filesystem::is_directory(entry.symlink_status(entryEc)) || entryEc) continue;

        std::string name = pathFilenameUtf8(entry.path());
        if (isReplayWorldId(name) && (activeLevelId.empty() || name != activeLevelId)) {
            staleIds.push_back(std::move(name));
        }
    }

    std::sort(staleIds.begin(), staleIds.end());
    return staleIds;
}

} // namespace playback::core::replay
