#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/recording/ConfigurationPacketStore.h"
#include "playback/core/recording/TerrainPacketFilter.h"
#include "playback/core/protocol/PacketCodec.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace playback::core::recording {

struct PassiveWorldSnapshot {
    std::vector<core::format::SerializedPacket> configurationPackets;
    std::vector<core::format::SerializedPacket> chunkPackets;
    std::vector<core::format::SerializedPacket> snapshotGamePackets;
    std::size_t                                 fullChunkCount{0};
    std::size_t                                 subChunkCount{0};
    std::size_t                                 droppedUnresolvedSnapshotPackets{0};
    std::size_t                                 droppedFailedSnapshotPackets{0};
};

// Bounded passive cache of configuration, time, and chunk packets observed while in a live world.
// Used to collect a PassiveWorldSnapshot via collectSnapshot() when recording starts mid-session.
class PassiveWorldCache {
public:
    static constexpr std::size_t kMaxConfigPackets     = 512u;
    static constexpr std::size_t kMaxFullChunks        = 4096u;
    static constexpr std::size_t kMaxSubChunks         = 8192u;
    static constexpr std::size_t kMaxChunkBytes        = 24u * 1024u * 1024u;
    static constexpr std::size_t kMaxPlayerListPackets = 128u;
    static constexpr std::size_t kMaxPlayerSkinPackets = 64u;
    static constexpr std::size_t kMaxObservedPlayers   = 256u;

    void clear() noexcept;
    void onWorldSessionChanged(uint64_t worldSessionId) noexcept;
    void setCurrentDimension(int32_t dimensionId) noexcept;

    [[nodiscard]] bool hasConfigurationPacket(uint16_t packetId) const noexcept;
    void               observeSyntheticConfigurationPacket(uint16_t packetId, std::string payload);
    void               clearSyntheticConfigurationPackets() noexcept;

    void
    observePacket(uint16_t packetId, std::string payload, std::optional<uint32_t> serializationMode = std::nullopt);

    [[nodiscard]] protocol::LocalPlayerRemapSpec
    buildLocalPlayerRemapSpec(std::optional<std::array<uint8_t, 16>> targetUuid = std::nullopt) const noexcept;
    [[nodiscard]] PassiveWorldSnapshot collectSnapshot(
        std::optional<protocol::LocalPlayerRemapSpec> remapSpecOverride = std::nullopt,
        std::optional<int32_t>                     targetDimensionId = std::nullopt,
        std::optional<std::array<uint8_t, 16>>       targetUuid = std::nullopt,
        protocol::NativeLocalPlayerRemapFn const&    nativeRemap = {},
        bool                                         includeChunkPackets = true
    ) const;

    [[nodiscard]] TerrainFilterStats const&      terrainStats() const noexcept { return mTerrainStats; }
    [[nodiscard]] ConfigurationStoreStats const& configStats() const noexcept { return mConfigStore.stats(); }
    [[nodiscard]] std::size_t                    configCount() const noexcept { return mConfigStore.size(); }
    [[nodiscard]] std::size_t                    fullChunkCount() const noexcept { return mFullChunks.size(); }
    [[nodiscard]] std::size_t                    subChunkCount() const noexcept { return mSubChunks.size(); }
    [[nodiscard]] std::size_t                    chunkBytes() const noexcept { return mChunkBytes; }
    [[nodiscard]] bool                           hasSetTime() const noexcept { return mSetTimePacket.has_value(); }
    [[nodiscard]] std::optional<protocol::StartGameIdentity> const& startGameIdentity() const noexcept {
        return mStartGameIdentity;
    }
    [[nodiscard]] std::optional<protocol::PlayerListEntrySummary> const& localPlayerIdentity() const noexcept {
        return mLocalPlayerCandidate;
    }
    [[nodiscard]] bool empty() const noexcept {
        return mConfigStore.empty() && mFullChunks.empty() && mSubChunks.empty() && !mSetTimePacket.has_value()
            && mPlayerListPackets.empty() && mPlayerSkinPackets.empty() && !mStartGameIdentity.has_value();
    }

private:
    static constexpr ConfigurationStorePolicy kConfigPolicy{kMaxConfigPackets};
    using FullKey = std::tuple<uint64_t, std::optional<int32_t>, int32_t, int32_t>;
    using SubKey  = std::tuple<uint64_t, std::optional<int32_t>, int32_t, int32_t, int32_t>;

    struct PlayerPacket {
        uint16_t                packetId;
        std::string             payload;
        std::optional<uint32_t> serializationMode;
    };

    struct ChunkEntry {
        uint16_t                          packetId;
        std::string                       payload;
        std::optional<int32_t>            dimensionId;
        std::optional<FullKey>            fullKey;
        std::vector<protocol::SubChunkCoord> coords;
        std::size_t                       liveCoordCount{0};
    };

    void observeTerrain(uint16_t packetId, std::string payload);
    void eraseChunk(uint64_t seqId);

    uint64_t                                                   mEpoch{0};
    uint64_t                                                   mWorldSessionId{0};
    ConfigurationPacketStore                                   mConfigStore;
    std::set<uint16_t>                                         mSyntheticConfigPacketIds;
    std::optional<core::format::SerializedPacket>              mSetTimePacket;
    TerrainFilterStats                                         mTerrainStats;
    uint64_t                                                   mNextSeqId{0};
    std::map<uint64_t, ChunkEntry>                             mChunks;
    std::set<uint64_t>                                         mFullChunks;
    std::set<uint64_t>                                         mSubChunks;
    std::map<FullKey, uint64_t>                                mFullSeqByCoord;
    std::map<SubKey, uint64_t>                                 mLatestSeqByCoord;
    std::size_t                                                mChunkBytes{0};
    std::optional<int32_t>                                     mTrackedDimensionId;
    std::optional<protocol::StartGameIdentity>                    mStartGameIdentity;
    std::deque<PlayerPacket>                                   mPlayerListPackets;
    std::deque<PlayerPacket>                                   mPlayerSkinPackets;
    std::unordered_map<int64_t, protocol::PlayerListEntrySummary> mObservedPlayersByUniqueId;
    std::optional<protocol::PlayerListEntrySummary>               mLocalPlayerCandidate;
};

} // namespace playback::core::recording
