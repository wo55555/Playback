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

[[nodiscard]] constexpr bool isReplayInitialDimension(std::int32_t id) noexcept {
    return id >= 0 && id <= 2;
}

[[nodiscard]] inline bool isValidReplayLaunchTarget(std::string_view levelId, std::int32_t initialDimensionId) noexcept {
    return isReplayWorldId(levelId) && isReplayInitialDimension(initialDimensionId);
}

enum class ReplayCreationMode : std::uint8_t { Spectator };
enum class ReplayCreationGenerator : std::uint8_t { Flat, Void };
enum class ReplayCommandAccess : std::uint8_t { Owner };
enum class ReplayPlayerAccess : std::uint8_t { Operator };

struct ReplayCreationRules {
    ReplayCreationMode      mode;
    ReplayCreationGenerator generator;
    ReplayCommandAccess     commands;
    ReplayPlayerAccess      player;
    bool                    forceMode;
    bool                    immutable;
    bool                    multiplayer;
    bool                    lan;
    bool                    disableInteractions;
    bool                    cheatsEnabled;
    bool                    commandsEnabled;
    bool                    lockTime;
    bool                    lockGameRules;
};

[[nodiscard]] constexpr ReplayCreationRules replayCreationRules(bool useVoid) noexcept {
    return {
        .mode                = ReplayCreationMode::Spectator,
        .generator           = useVoid ? ReplayCreationGenerator::Void : ReplayCreationGenerator::Flat,
        .commands            = ReplayCommandAccess::Owner,
        .player              = ReplayPlayerAccess::Operator,
        .forceMode           = false,
        .immutable           = false,
        .multiplayer         = false,
        .lan                 = false,
        .disableInteractions = false,
        .cheatsEnabled       = true,
        .commandsEnabled     = true,
        .lockTime            = true,
        .lockGameRules       = true,
    };
}

// Lists existing directories in worldsRoot whose filename matches isReplayWorldId(...),
// excluding activeLevelId if non-empty.
[[nodiscard]] std::vector<std::string>
findStaleReplayWorldIds(std::filesystem::path const& worldsRoot, std::string_view activeLevelId = {});

} // namespace playback::core::replay
