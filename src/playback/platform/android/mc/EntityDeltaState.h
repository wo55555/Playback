#pragma once

#include "playback/game/World.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace playback::platform::android::mc {

[[nodiscard]] uint8_t                    quantizeAngleByte(float degrees) noexcept;
[[nodiscard]] bool                       isValidMoveSample(game::EntityMoveSampleData const& sample) noexcept;
[[nodiscard]] game::SerializedPacketData encodeRemoveActorPacket(int64_t actorUniqueId);
[[nodiscard]] game::SerializedPacketData
encodeMoveActorAbsolutePacket(game::EntityMoveSampleData const& sample, uint64_t runtimeId);

[[nodiscard]] std::vector<game::LiveActorSnapshot> filterAndNormalizeActors(
    std::vector<game::LiveActorSnapshot> const& rawActors,
    int32_t                                     expectedDimensionId,
    game::LocalPlayerRemapData const&           remapSpec
);

// The recording session serializes packet observations and tick collection.
class EntityDeltaTracker {
public:
    static std::vector<game::LiveActorSnapshot> filterAndNormalizeActors(
        std::vector<game::LiveActorSnapshot> const& actors,
        int32_t                                     dimensionId,
        game::LocalPlayerRemapData const&           spec
    ) {
        return mc::filterAndNormalizeActors(actors, dimensionId, spec);
    }

    void observePacket(
        uint16_t                          packetId,
        std::string_view                  payload,
        int32_t                           currentDimId,
        game::LocalPlayerRemapData const& remapSpec,
        std::optional<int32_t>            stagedDimId = std::nullopt
    );
    void                                       promoteStaged(int32_t confirmedDimId);
    void                                       discardStaged(std::optional<int32_t> onlyDimId = std::nullopt);
    void                                       clear();
    [[nodiscard]] game::RecordingTickDeltaData collectDelta(
        std::vector<game::LiveActorSnapshot> const& liveActors,
        int32_t                                     expectedDimensionId,
        game::ActorPoseSample const*                pinnedPose,
        game::LocalPlayerRemapData const&           remapSpec
    );
    [[nodiscard]] game::RecordingTickDeltaData drainPersistentUpdates();

private:
    struct Actor {
        uint64_t                                  runtimeId{};
        std::optional<game::EntityMoveSampleData> lastMove;
    };
    struct Dimension {
        std::unordered_map<int64_t, Actor>          actors;
        std::unordered_map<uint64_t, int64_t>       byRuntime;
        std::vector<game::PersistentItemUpdateData> items;
        void                                        erase(int64_t id);
    };
    std::unordered_map<int32_t, Dimension> mDimensions;
    std::optional<int32_t>                 mActiveId;
    std::optional<int32_t>                 mStagedId;
    Dimension                              mStaged;
};

} // namespace playback::platform::android::mc
