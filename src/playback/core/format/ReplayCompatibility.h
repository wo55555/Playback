#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace playback::core::format {

enum class ReplayCompatibilityMode : uint8_t {
    SameProtocol,
    Upgrade,
    Downgrade,
    Incompatible,
};

enum class UnknownFramePolicy : uint8_t {
    StrictError,
    DropAndCount,
};

struct ReplayVersionInfo {
    int         schemaVersion{1};
    int         protocolVersion{0};
    int         storageVersion{0};
    std::string gameVersion;
};

struct ReplayCompatibilityReport {
    ReplayCompatibilityMode mode{ReplayCompatibilityMode::Incompatible};
    uint32_t                droppedFrames{0};
    uint32_t                droppedPackets{0};
    uint32_t                droppedBlocks{0};
    uint32_t                droppedEntities{0};
    uint32_t                droppedItems{0};

    [[nodiscard]] constexpr uint32_t totalDropped() const noexcept {
        return droppedFrames + droppedPackets + droppedBlocks + droppedEntities + droppedItems;
    }

    [[nodiscard]] constexpr bool hasDrops() const noexcept { return totalDropped() > 0; }
};

[[nodiscard]] constexpr ReplayCompatibilityMode classifyReplayCompatibility(
    int replaySchemaVersion,
    int runtimeSchemaVersion,
    int replayProtocolVersion,
    int runtimeProtocolVersion
) noexcept {
    if (replaySchemaVersion != runtimeSchemaVersion || replayProtocolVersion <= 0 || runtimeProtocolVersion <= 0) {
        return ReplayCompatibilityMode::Incompatible;
    }
    if (replayProtocolVersion == runtimeProtocolVersion) {
        return ReplayCompatibilityMode::SameProtocol;
    }
    if (replayProtocolVersion < runtimeProtocolVersion) {
        return ReplayCompatibilityMode::Upgrade;
    }
    return ReplayCompatibilityMode::Downgrade;
}

[[nodiscard]] constexpr UnknownFramePolicy unknownFramePolicyFor(ReplayCompatibilityMode mode) noexcept {
    switch (mode) {
    case ReplayCompatibilityMode::Upgrade:
    case ReplayCompatibilityMode::Downgrade:
        return UnknownFramePolicy::DropAndCount;
    case ReplayCompatibilityMode::SameProtocol:
    case ReplayCompatibilityMode::Incompatible:
    default:
        return UnknownFramePolicy::StrictError;
    }
}

[[nodiscard]] constexpr std::string_view compatibilityModeName(ReplayCompatibilityMode mode) noexcept {
    switch (mode) {
    case ReplayCompatibilityMode::SameProtocol:
        return "same_protocol";
    case ReplayCompatibilityMode::Upgrade:
        return "upgrade";
    case ReplayCompatibilityMode::Downgrade:
        return "downgrade";
    case ReplayCompatibilityMode::Incompatible:
    default:
        return "incompatible";
    }
}

} // namespace playback::core::format
