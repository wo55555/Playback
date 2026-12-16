#include "playback/core/recording/PassiveWorldCache.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/packet/PacketLifecycle.h"

#include <xxhash.h>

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
    mConfigStore.clear();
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
    mConfigStore.observe(packetId, std::move(payload), startsEpoch, supersedes, keepsSequence, kMaxConfigPackets);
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
        auto       parsedStart = isStartGame ? ports::packetCodec().parseStartGameIdentity(payload) : std::nullopt;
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
        auto entries = ports::packetCodec().parsePlayerListEntries(payload);
        for (auto& entry : entries) {
            if (entry.isRemove) continue;
            if (mStartGameIdentity && entry.uniqueId != mStartGameIdentity->entityUniqueId) continue;
            if (mStartGameIdentity || !mLocalPlayerCandidate) mLocalPlayerCandidate = std::move(entry);
            break;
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

ports::LocalPlayerRemapSpec PassiveWorldCache::buildLocalPlayerRemapSpec() const noexcept {
    ports::LocalPlayerRemapSpec spec;
    if (mStartGameIdentity) {
        spec.sourceUniqueId  = mStartGameIdentity->entityUniqueId;
        spec.sourceRuntimeId = mStartGameIdentity->runtimeId;
    } else if (mLocalPlayerCandidate) {
        spec.sourceUniqueId = mLocalPlayerCandidate->uniqueId;
    }
    if (mLocalPlayerCandidate && mLocalPlayerCandidate->uniqueId == spec.sourceUniqueId) {
        spec.sourceUuid = mLocalPlayerCandidate->uuid;
    }
    spec.targetUniqueId  = core::protocol::kRecordedPlayerUniqueId;
    spec.targetRuntimeId = core::protocol::kRecordedPlayerRuntimeId;
    spec.targetUuid      = core::protocol::kSyntheticRecordedPlayerUuid;
    return spec;
}

PassiveWorldSnapshot PassiveWorldCache::collectSnapshot(std::optional<ports::LocalPlayerRemapSpec> specOverride) const {
    PassiveWorldSnapshot snapshot;
    snapshot.configurationPackets = mConfigStore.packets();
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

    auto const spec          = specOverride.value_or(buildLocalPlayerRemapSpec());
    auto const appendPackets = [&](auto const& packets) {
        for (auto const& pkt : packets) {
            if (canRemapLocalPlayerPacket(pkt.packetId, spec)) {
                if (auto remapped = ports::packetCodec().remapLocalPlayerPacket(pkt.packetId, pkt.payload, spec)) {
                    snapshot.snapshotGamePackets.push_back({pkt.packetId, std::move(*remapped)});
                    continue;
                }
            }
            snapshot.snapshotGamePackets.push_back(pkt);
        }
    };
    appendPackets(mPlayerListPackets);
    appendPackets(mPlayerSkinPackets);

    return snapshot;
}

} // namespace playback::core::recording
