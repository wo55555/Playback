#pragma once

#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/game/World.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::platform::android::mc {

struct DimensionHeightBounds {
    int32_t minY{-64};
    int32_t maxY{320};
    bool    custom{false};
    bool    degraded{false};
};

struct DimensionProfile {
    int32_t               dimensionId{0};
    std::string           name;
    DimensionHeightBounds bounds;
    int32_t               generatorType{1};
};

[[nodiscard]] bool validateStartGamePacket(std::string_view payload, std::string* outError = nullptr);
[[nodiscard]] bool validateItemRegistryPacket(std::string_view payload, std::string* outError = nullptr);
[[nodiscard]] bool parseDimensionDataPacket(
    std::string_view               payload,
    std::vector<DimensionProfile>& outProfiles,
    std::string*                   outError = nullptr
);

// One store per session. A rejected replacement leaves the last valid packet intact.
class WorldConfigurationStore {
public:
    void reset() { *this = {}; }
    bool setStartGamePacket(std::string_view payload, std::string* outError = nullptr);
    bool setItemRegistryPacket(std::string_view payload, std::string* outError = nullptr);
    bool setDimensionDataPacket(std::string_view payload, std::string* outError = nullptr);

    [[nodiscard]] std::string const&                   startGamePacket() const noexcept { return mStartGame; }
    [[nodiscard]] std::string const&                   itemRegistryPacket() const noexcept { return mItemRegistry; }
    [[nodiscard]] std::string const&                   dimensionDataPacket() const noexcept { return mDimensionData; }
    [[nodiscard]] std::vector<DimensionProfile> const& profiles() const noexcept { return mProfiles; }

    [[nodiscard]] DimensionHeightBounds resolveHeightBounds(
        int32_t                                    dimensionId,
        std::optional<std::pair<int32_t, int32_t>> liveNativeRange = std::nullopt
    ) const noexcept;
    [[nodiscard]] std::optional<core::replay::ReplayWorldSpec>
    buildReplayWorldSpec(game::LaunchWorldRequest const& request, std::string* outError = nullptr) const;

private:
    std::string                   mStartGame, mItemRegistry, mDimensionData;
    std::vector<DimensionProfile> mProfiles;
};

} // namespace playback::platform::android::mc
