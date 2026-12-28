#pragma once

#include "playback/core/replay/ReplayWorldSpec.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::core::protocol {

struct DimensionHeightBounds {
    int32_t                             minY{-64};
    int32_t                             maxY{320};
    bool                                custom{false};
    bool                                degraded{false};
    [[nodiscard]] static constexpr bool validRange(int32_t low, int32_t high) noexcept {
        return low >= -2048 && low < high && high <= 2048;
    }
};

struct DimensionProfile {
    int32_t               dimensionId{0};
    std::string           name;
    DimensionHeightBounds bounds;
    int32_t               generatorType{1};
};

struct LaunchWorldRequest {
    std::string  worldName;
    std::string  levelId;
    std::int32_t initialDimensionId{0};
    bool         usePersistentChunks{false};
    std::string  replayFilePath{};
    std::int32_t spawnX{0};
    std::int32_t spawnY{80};
    std::int32_t spawnZ{0};
    std::int32_t worldTime{1000};
    std::int64_t seed{0};
    bool         voidGenerator{true};
    std::int32_t networkVersion{0};
    bool         enableServerResourcePacks{false};
};

inline constexpr int32_t kFirstCustomDimensionId = 1000;
inline constexpr std::int32_t kWorldDefaultCloudHeight = 128;
inline constexpr std::string_view kWorldDefaultBiome = "minecraft:ocean";

enum class WorldDimensionKind : std::uint8_t { Invalid, Vanilla, Custom };
enum class WorldDimensionMatch : std::uint8_t { Missing, Exact, Conflict };

[[nodiscard]] constexpr WorldDimensionKind classifyWorldDimension(std::int32_t id) noexcept {
    if (core::replay::isReplayInitialDimension(id)) return WorldDimensionKind::Vanilla;
    if (id >= kFirstCustomDimensionId && id < UINT16_MAX) return WorldDimensionKind::Custom;
    return WorldDimensionKind::Invalid;
}

[[nodiscard]] constexpr std::string_view worldVanillaDimensionName(std::int32_t id) noexcept {
    switch (id) {
    case 0: return "minecraft:overworld";
    case 1: return "minecraft:nether";
    case 2: return "minecraft:the_end";
    default: return "";
    }
}

[[nodiscard]] inline bool validWorldCustomProfile(DimensionProfile const& profile) noexcept {
    return classifyWorldDimension(profile.dimensionId) == WorldDimensionKind::Custom && !profile.name.empty()
        && profile.name.find('\0') == std::string::npos
        && DimensionHeightBounds::validRange(profile.bounds.minY, profile.bounds.maxY);
}

[[nodiscard]] inline bool matchesWorldDimensionBounds(
    DimensionProfile const& profile,
    std::int32_t            low,
    std::int32_t            high
) noexcept {
    return profile.bounds.minY == low && profile.bounds.maxY == high;
}

[[nodiscard]] inline bool matchesWorldVanillaProfile(DimensionProfile const& profile) noexcept {
    return classifyWorldDimension(profile.dimensionId) == WorldDimensionKind::Vanilla
        && profile.name == worldVanillaDimensionName(profile.dimensionId) && profile.generatorType == 1;
}

[[nodiscard]] inline WorldDimensionMatch matchWorldDimensionIdentity(
    DimensionProfile const& profile,
    std::int32_t            id,
    std::string_view        name
) noexcept {
    bool const sameId   = profile.dimensionId == id;
    bool const sameName = profile.name == name;
    if (sameId != sameName) return WorldDimensionMatch::Conflict;
    return sameId ? WorldDimensionMatch::Exact : WorldDimensionMatch::Missing;
}

[[nodiscard]] inline WorldDimensionMatch matchWorldDimensionDefinitions(
    DimensionProfile const&           profile,
    std::span<DimensionProfile const> definitions
) noexcept {
    auto result = WorldDimensionMatch::Missing;
    for (auto const& definition : definitions) {
        auto const match = matchWorldDimensionIdentity(profile, definition.dimensionId, definition.name);
        if (match == WorldDimensionMatch::Missing) continue;
        if (match == WorldDimensionMatch::Conflict || result == WorldDimensionMatch::Exact
            || !matchesWorldDimensionBounds(profile, definition.bounds.minY, definition.bounds.maxY)
            || profile.generatorType != definition.generatorType)
            return WorldDimensionMatch::Conflict;
        result = WorldDimensionMatch::Exact;
    }
    return result;
}

[[nodiscard]] core::replay::ReplayWorldSpec
makeReplayLaunchSpec(LaunchWorldRequest const& request, std::filesystem::path replayFile);

// One store per session. A rejected replacement leaves the last valid packet intact.
class WorldConfigurationStore {
public:
    [[nodiscard]] std::vector<DimensionProfile> customRegistrationPlan() const;
    [[nodiscard]] std::vector<DimensionProfile> dimensionDefinitionPlan() const;
    void                                        reset() { *this = {}; }
    bool setStartGamePacket(std::string_view payload, std::string* outError = nullptr);
    bool setItemRegistryPacket(std::string_view payload, std::string* outError = nullptr);
    bool setDimensionDataPacket(std::string_view payload, std::string* outError = nullptr);
    // Recorded terrain supplies authoritative IDs and height ranges for replay registration.
    bool applyRecordedDimensions(std::span<DimensionProfile const> dimensions, std::string* outError = nullptr);

    [[nodiscard]] std::string const&                   startGamePacket() const noexcept { return mStartGame; }
    [[nodiscard]] std::string const&                   itemRegistryPacket() const noexcept { return mItemRegistry; }
    [[nodiscard]] std::string const&                   dimensionDataPacket() const noexcept { return mDimensionData; }
    [[nodiscard]] std::vector<DimensionProfile> const& profiles() const noexcept { return mProfiles; }

    [[nodiscard]] DimensionHeightBounds resolveHeightBounds(
        int32_t                                    dimensionId,
        std::optional<std::pair<int32_t, int32_t>> liveNativeRange = std::nullopt
    ) const noexcept;
    [[nodiscard]] std::optional<core::replay::ReplayWorldSpec>
    buildReplayWorldSpec(LaunchWorldRequest const& request, std::string* outError = nullptr) const;

private:
    std::string                   mStartGame, mItemRegistry, mDimensionData;
    std::vector<DimensionProfile> mProfiles;
};

} // namespace playback::core::protocol
