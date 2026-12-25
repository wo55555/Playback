#pragma once

#include "playback/core/protocol/PacketModels.h"
#include "playback/core/recording/CaptureValues.h"
#include "playback/core/recording/RecordingTypes.h"

#include <cstdint>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::recording {

[[nodiscard]] std::vector<LiveActorSnapshot> filterAndNormalizeActors(
    std::vector<LiveActorSnapshot> const& rawActors,
    int32_t                               expectedDimensionId,
    protocol::LocalPlayerRemapSpec const& remapSpec
);

// The recording session serializes packet observations and tick collection.
class EntityDeltaTracker {
public:
    void observePacket(
        uint16_t                              packetId,
        std::string_view                      payload,
        int32_t                               currentDimId,
        protocol::LocalPlayerRemapSpec const& remapSpec,
        std::optional<int32_t>                stagedDimId = std::nullopt
    );
    void promoteStaged(int32_t confirmedDimId);
    void discardStaged(std::optional<int32_t> onlyDimId = std::nullopt);
    void clear();
    // Native registry-dependent decoders supply portable NBT here.
    void observePersistentUpdates(
        int32_t                                         current,
        std::vector<format::PersistentBlockUpdateEntry> blocks,
        std::vector<format::PersistentItemUpdateEntry>  items,
        protocol::LocalPlayerRemapSpec const&           spec,
        std::optional<int32_t>                          staged = {}
    );
    [[nodiscard]] RecordingTickDelta collectDelta(
        std::vector<LiveActorSnapshot> const& liveActors,
        int32_t                               expectedDimensionId,
        LivePoseSample const*                 pinnedPose,
        protocol::LocalPlayerRemapSpec const& remapSpec
    );
    [[nodiscard]] RecordingTickDelta drainPersistentUpdates();

private:
    struct Actor {
        uint64_t                                runtimeId{};
        std::optional<format::EntityMoveSample> lastMove;
    };
    struct Dimension {
        // AddPlayer only supplies a runtime ID until the next live actor read.
        std::unordered_set<uint64_t>                    observedPlayers;
        std::unordered_map<int64_t, Actor>              actors;
        std::unordered_map<uint64_t, int64_t>           byRuntime;
        std::vector<format::PersistentItemUpdateEntry>  items;
        std::vector<format::PersistentBlockUpdateEntry> blocks;
        void                                            erase(int64_t id);
    };
    Dimension&                             select(int32_t current, std::optional<int32_t> staged);
    std::unordered_map<int32_t, Dimension> mDimensions;
    std::optional<int32_t>                 mActiveId;
    std::optional<int32_t>                 mStagedId;
    Dimension                              mStaged;
};

} // namespace playback::core::recording
