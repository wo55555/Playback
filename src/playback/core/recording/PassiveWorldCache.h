#pragma once

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace playback::core::format {
class PlaybackArchiveWriter;
}

namespace playback::core::recording {

struct PassiveWorldSnapshot {
    std::vector<core::format::SerializedPacket> configurationPackets;
    std::vector<core::format::SerializedPacket> chunkPackets;
    std::vector<core::format::SerializedPacket> snapshotGamePackets;
    std::size_t                                 fullChunkCount{0};
    std::size_t                                 subChunkCount{0};
};

// Bounded passive cache of configuration, time, and chunk packets observed while in a live world.
// Used to seed a PlaybackArchiveWriter snapshot when recording starts mid-session.
class PassiveWorldCache {
public:
    static constexpr std::size_t kMaxConfigPackets     = 512u;
    static constexpr std::size_t kMaxFullChunks        = 4096u;
    static constexpr std::size_t kMaxSubChunks         = 8192u;
    static constexpr std::size_t kMaxChunkBytes        = 24u * 1024u * 1024u;
    static constexpr std::size_t kMaxPlayerListPackets = 128u;
    static constexpr std::size_t kMaxPlayerSkinPackets = 64u;

    void clear() noexcept;

    void observePacket(uint16_t packetId, std::string payload);

    [[nodiscard]] PassiveWorldSnapshot collectSnapshot() const;

    void seedWriter(
        core::format::PlaybackArchiveWriter& writer,
        std::size_t*                         outConfigs    = nullptr,
        std::size_t*                         outFullChunks = nullptr,
        std::size_t*                         outSubChunks  = nullptr
    ) const;

    [[nodiscard]] std::size_t configCount() const noexcept { return mConfigPackets.size(); }
    [[nodiscard]] std::size_t fullChunkCount() const noexcept { return mFullChunks.size(); }
    [[nodiscard]] std::size_t subChunkCount() const noexcept { return mSubChunks.size(); }
    [[nodiscard]] std::size_t chunkBytes() const noexcept { return mFullChunkBytes + mSubChunkBytes; }
    [[nodiscard]] bool        hasSetTime() const noexcept { return mSetTimePacket.has_value(); }
    [[nodiscard]] std::optional<protocol::StartGameIdentity> const& startGameIdentity() const noexcept {
        return mStartGameIdentity;
    }
    [[nodiscard]] std::optional<protocol::PlayerListEntrySummary> const& localPlayerIdentity() const noexcept {
        return mLocalPlayerCandidate;
    }
    [[nodiscard]] bool empty() const noexcept {
        return mConfigPackets.empty() && mFullChunks.empty() && mSubChunks.empty() && !mSetTimePacket.has_value()
            && mPlayerListPackets.empty() && mPlayerSkinPackets.empty() && !mStartGameIdentity.has_value();
    }

private:
    struct ChunkEntry {
        uint64_t    hash{};
        std::string payload;
    };

    void observeConfigurationPacket(
        uint16_t                packetId,
        std::string             payload,
        bool                    startsEpoch,
        std::optional<uint16_t> supersedes,
        bool                    keepsSequence
    );

    std::vector<core::format::SerializedPacket>     mConfigPackets;
    std::unordered_map<uint16_t, std::size_t>       mConfigPacketIndices;
    std::optional<core::format::SerializedPacket>   mSetTimePacket;
    std::deque<ChunkEntry>                          mFullChunks;
    std::unordered_set<uint64_t>                    mFullChunkHashes;
    std::size_t                                     mFullChunkBytes{0};
    std::deque<ChunkEntry>                          mSubChunks;
    std::unordered_set<uint64_t>                    mSubChunkHashes;
    std::size_t                                     mSubChunkBytes{0};
    std::optional<protocol::StartGameIdentity>      mStartGameIdentity;
    std::deque<core::format::SerializedPacket>      mPlayerListPackets;
    std::deque<core::format::SerializedPacket>      mPlayerSkinPackets;
    std::optional<protocol::PlayerListEntrySummary> mLocalPlayerCandidate;
};

} // namespace playback::core::recording
