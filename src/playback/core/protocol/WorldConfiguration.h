#pragma once

#include "playback/core/replay/ReplayWorldSpec.h"

#include <cstdint>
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
