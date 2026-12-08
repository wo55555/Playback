#include "playback/core/recording/PassiveWorldCache.h"

#include "playback/core/format/PlaybackArchiveWriter.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/packet/PacketLifecycle.h"

#include <xxhash.h>

#include <array>
#include <utility>
#include <vector>

namespace playback::core::recording {

namespace {

template <typename Deque>
void evictOldestChunk(Deque& deque, std::unordered_set<uint64_t>& hashes, std::size_t& bytes) {
    auto const& oldest = deque.front();
    hashes.erase(oldest.hash);
    bytes -= oldest.payload.size();
    deque.pop_front();
}

template <typename Deque>
void insertDeduplicatedChunk(
    Deque&                        primaryDeque,
    std::unordered_set<uint64_t>& primaryHashes,
    std::size_t&                  primaryBytes,
    std::size_t                   maxPrimaryCount,
    Deque&                        secondaryDeque,
    std::unordered_set<uint64_t>& secondaryHashes,
    std::size_t&                  secondaryBytes,
    std::size_t                   maxTotalBytes,
    std::string                   payload
) {
    if (payload.size() > maxTotalBytes) {
        return;
    }

    uint64_t const hash = XXH3_64bits(payload.data(), payload.size());
    if (primaryHashes.contains(hash)) {
        return;
    }

    while (primaryDeque.size() >= maxPrimaryCount
           || (!primaryDeque.empty() && primaryBytes + secondaryBytes + payload.size() > maxTotalBytes)) {
        evictOldestChunk(primaryDeque, primaryHashes, primaryBytes);
    }
    while (!secondaryDeque.empty() && primaryBytes + secondaryBytes + payload.size() > maxTotalBytes) {
        evictOldestChunk(secondaryDeque, secondaryHashes, secondaryBytes);
    }

    primaryBytes += payload.size();
    primaryHashes.insert(hash);
    primaryDeque.push_back({hash, std::move(payload)});
}

} // namespace

void PassiveWorldCache::clear() noexcept {
    mConfigPackets.clear();
    mConfigPacketIndices.clear();
    mSetTimePacket.reset();
    mFullChunks.clear();
    mFullChunkHashes.clear();
    mFullChunkBytes = 0;
    mSubChunks.clear();
    mSubChunkHashes.clear();
    mSubChunkBytes = 0;
    mStartGameIdentity.reset();
    mPlayerListPackets.clear();
    mPlayerSkinPackets.clear();
    mLocalPlayerCandidate.reset();
}

void PassiveWorldCache::observeConfigurationPacket(
    uint16_t                packetId,
    std::string             payload,
    bool                    startsEpoch,
    std::optional<uint16_t> supersedes,
    bool                    keepsSequence
) {
    if (startsEpoch) {
        clear();
    }
    if (supersedes.has_value()) {
        uint16_t const supersededId = *supersedes;
        std::erase_if(mConfigPackets, [supersededId](core::format::SerializedPacket const& entry) {
            return entry.packetId == supersededId;
        });
        mConfigPacketIndices.clear();
        for (std::size_t idx = 0; idx < mConfigPackets.size(); ++idx) {
            mConfigPacketIndices.insert_or_assign(mConfigPackets[idx].packetId, idx);
        }
    }

    if (auto const existing = mConfigPacketIndices.find(packetId); existing != mConfigPacketIndices.end()) {
        auto& cached = mConfigPackets[existing->second];
        if (cached.payload != payload) {
            if (keepsSequence) {
                if (mConfigPackets.size() < kMaxConfigPackets) {
                    mConfigPacketIndices.insert_or_assign(packetId, mConfigPackets.size());
                    mConfigPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
                }
            } else {
                cached.payload = std::move(payload);
            }
        }
    } else if (mConfigPackets.size() < kMaxConfigPackets) {
        mConfigPacketIndices.emplace(packetId, mConfigPackets.size());
        mConfigPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
    }
}

void PassiveWorldCache::observePacket(uint16_t packetId, std::string payload) {
    bool const isFullChunk  = (packetId == core::protocol::PacketIds::FullChunkData);
    bool const isSubChunk   = (packetId == core::protocol::PacketIds::SubChunkPacket);
    bool const isSetTime    = (packetId == core::protocol::PacketIds::SetTime);
    bool const isPlayerList = (packetId == core::protocol::PacketIds::PlayerList);
    bool const isPlayerSkin = (packetId == core::protocol::PacketIds::PlayerSkin);
    auto const semantics    = packet::describePacketLifecycle(packetId);
    bool const isConfig     = semantics.isConfiguration();
    if (!isFullChunk && !isSubChunk && !isSetTime && !isPlayerList && !isPlayerSkin && !isConfig) {
        return;
    }

    if (isSetTime) {
        mSetTimePacket = core::format::SerializedPacket{packetId, std::move(payload)};
        return;
    }

    if (isConfig) {
        bool const isStartGame = (packetId == core::protocol::PacketIds::StartGame);
        auto       parsedStart = isStartGame ? core::protocol::parseStartGameIdentity(payload) : std::nullopt;
        observeConfigurationPacket(
            packetId,
            std::move(payload),
            semantics.startsConfigurationEpoch,
            semantics.supersedes,
            semantics.keepsSequence()
        );
        if (isStartGame) {
            mStartGameIdentity = std::move(parsedStart);
            if (mStartGameIdentity.has_value() && mLocalPlayerCandidate.has_value()
                && mLocalPlayerCandidate->uniqueId != mStartGameIdentity->entityUniqueId) {
                mLocalPlayerCandidate.reset();
            }
        }
        return;
    }

    if (isPlayerList) {
        auto entries = core::protocol::parsePlayerListHeaderEntries(payload);
        if (!entries.empty() && !entries[0].isRemove) {
            bool const matchesStartGame =
                mStartGameIdentity.has_value() && entries[0].uniqueId == mStartGameIdentity->entityUniqueId;
            if (matchesStartGame || (!mStartGameIdentity.has_value() && !mLocalPlayerCandidate.has_value())) {
                mLocalPlayerCandidate = std::move(entries[0]);
            }
        }
        if (mPlayerListPackets.size() >= kMaxPlayerListPackets) {
            mPlayerListPackets.pop_front();
        }
        mPlayerListPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        return;
    }

    if (isPlayerSkin) {
        if (mPlayerSkinPackets.size() >= kMaxPlayerSkinPackets) {
            mPlayerSkinPackets.pop_front();
        }
        mPlayerSkinPackets.push_back(core::format::SerializedPacket{packetId, std::move(payload)});
        return;
    }

    if (isFullChunk) {
        insertDeduplicatedChunk(
            mFullChunks,
            mFullChunkHashes,
            mFullChunkBytes,
            kMaxFullChunks,
            mSubChunks,
            mSubChunkHashes,
            mSubChunkBytes,
            kMaxChunkBytes,
            std::move(payload)
        );
        return;
    }

    insertDeduplicatedChunk(
        mSubChunks,
        mSubChunkHashes,
        mSubChunkBytes,
        kMaxSubChunks,
        mFullChunks,
        mFullChunkHashes,
        mFullChunkBytes,
        kMaxChunkBytes,
        std::move(payload)
    );
}

PassiveWorldSnapshot PassiveWorldCache::collectSnapshot() const {
    PassiveWorldSnapshot snapshot;
    snapshot.configurationPackets = mConfigPackets;
    snapshot.fullChunkCount       = mFullChunks.size();
    snapshot.subChunkCount        = mSubChunks.size();

    snapshot.chunkPackets.reserve(mFullChunks.size() + mSubChunks.size());
    for (auto const& entry : mFullChunks) {
        snapshot.chunkPackets.push_back(
            core::format::SerializedPacket{core::protocol::PacketIds::FullChunkData, entry.payload}
        );
    }
    for (auto const& entry : mSubChunks) {
        snapshot.chunkPackets.push_back(
            core::format::SerializedPacket{core::protocol::PacketIds::SubChunkPacket, entry.payload}
        );
    }

    snapshot.snapshotGamePackets.reserve(
        (mSetTimePacket.has_value() ? 1u : 0u) + mPlayerListPackets.size() + mPlayerSkinPackets.size()
    );
    if (mSetTimePacket.has_value()) {
        snapshot.snapshotGamePackets.push_back(*mSetTimePacket);
    }

    std::optional<int64_t> sourceUniqueId;
    if (mStartGameIdentity.has_value()) {
        sourceUniqueId = mStartGameIdentity->entityUniqueId;
    } else if (mLocalPlayerCandidate.has_value()) {
        sourceUniqueId = mLocalPlayerCandidate->uniqueId;
    }
    std::optional<std::array<uint8_t, 16>> sourceUuid;
    if (mLocalPlayerCandidate.has_value()
        && (!mStartGameIdentity.has_value() || mLocalPlayerCandidate->uniqueId == mStartGameIdentity->entityUniqueId)) {
        sourceUuid = mLocalPlayerCandidate->uuid;
    }

    for (auto const& pkt : mPlayerListPackets) {
        if (auto remapped = core::protocol::remapPlayerListFirstEntry(
                pkt.payload,
                sourceUniqueId,
                sourceUuid,
                core::protocol::kRecordedPlayerUniqueId,
                core::protocol::kSyntheticRecordedPlayerUuid
            )) {
            snapshot.snapshotGamePackets.push_back(core::format::SerializedPacket{pkt.packetId, std::move(*remapped)});
        } else {
            snapshot.snapshotGamePackets.push_back(pkt);
        }
    }
    for (auto const& pkt : mPlayerSkinPackets) {
        snapshot.snapshotGamePackets.push_back(pkt);
    }

    return snapshot;
}

void PassiveWorldCache::seedWriter(
    core::format::PlaybackArchiveWriter& writer,
    std::size_t*                         outConfigs,
    std::size_t*                         outFullChunks,
    std::size_t*                         outSubChunks
) const {
    PassiveWorldSnapshot snapshot = collectSnapshot();
    // Seed configuration and chunk entries before timeline packets so the writer places them in chunk 0's snapshot.
    for (auto& cfg : snapshot.configurationPackets) {
        writer.recordPacket(cfg.packetId, std::move(cfg.payload));
    }
    for (auto& chunk : snapshot.chunkPackets) {
        writer.recordPacket(chunk.packetId, std::move(chunk.payload));
    }
    for (auto& pkt : snapshot.snapshotGamePackets) {
        writer.recordSnapshotPacket(pkt.packetId, std::move(pkt.payload));
    }

    if (outConfigs != nullptr) {
        *outConfigs = snapshot.configurationPackets.size();
    }
    if (outFullChunks != nullptr) {
        *outFullChunks = snapshot.fullChunkCount;
    }
    if (outSubChunks != nullptr) {
        *outSubChunks = snapshot.subChunkCount;
    }
}

} // namespace playback::core::recording
