#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace playback::core::replay {

struct ReplayWorldSpec {
    std::string           levelName{"Playback Replay"};
    int32_t               spawnX{0};
    int32_t               spawnY{72};
    int32_t               spawnZ{0};
    int64_t               timeOfDay{6000};
    int64_t               randomSeed{0};
    bool                  useVoidGenerator{false}; // true -> GeneratorType::Void (5), false -> GeneratorType::Flat (2)
    int32_t               networkVersion{0};       // optional; if <= 0, omitted so Bedrock uses its current version
    std::filesystem::path replayFile;              // optional path for mounting embedded server resource packs
    int32_t               initialDimensionId{0};
};

[[nodiscard]] std::string_view replayWorldIdPrefix() noexcept;
[[nodiscard]] bool             isReplayWorldId(std::string_view levelId) noexcept;
[[nodiscard]] std::string      createReplayWorldId();

[[nodiscard]] inline bool isValidReplayLaunchTarget(std::string_view levelId, std::int32_t initialDimensionId) noexcept {
    return isReplayWorldId(levelId) && initialDimensionId >= 0 && initialDimensionId <= 2;
}

// Lists existing directories in worldsRoot whose filename matches isReplayWorldId(...),
// excluding activeLevelId if non-empty.
[[nodiscard]] std::vector<std::string>
findStaleReplayWorldIds(std::filesystem::path const& worldsRoot, std::string_view activeLevelId = {});

} // namespace playback::core::replay
