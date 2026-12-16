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
    std::string                   payload,
    std::optional<int32_t>        dimensionId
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
    primaryDeque.push_back({hash, std::move(payload), dimensionId});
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
    mTrackedDimensionId.reset();
    mStartGameIdentity.reset();
    mPlayerListPackets.clear();
    mPlayerSkinPackets.clear();
    mObservedPlayersByUniqueId.clear();
    mLocalPlayerCandidate.reset();
}

void PassiveWorldCache::setCurrentDimension(int32_t dimensionId) noexcept { mTrackedDimensionId = dimensionId; }

void PassiveWorldCache::observeConfigurationPacket(
    uint16_t                packetId,
    std::string             payload,
    bool                    startsEpoch,
    std::optional<uint16_t> supersedes,
    bool                    keepsSequence,
    bool                    protectFromEviction
) {
    if (startsEpoch) {
        clear();
    }
    mConfigStore.observe(
        packetId,
        std::move(payload),
        startsEpoch,
        supersedes,
        keepsSequence,
        kMaxConfigPackets,
        protectFromEviction
    );
}

void PassiveWorldCache::observePacket(uint16_t packetId, std::string payload) {
    bool const isFullChunk       = (packetId == core::protocol::PacketIds::FullChunkData);
    bool const isSubChunk        = (packetId == core::protocol::PacketIds::SubChunkPacket);
    bool const isSetTime         = (packetId == core::protocol::PacketIds::SetTime);
    bool const isPlayerList      = (packetId == core::protocol::PacketIds::PlayerList);
    bool const isPlayerSkin      = (packetId == core::protocol::PacketIds::PlayerSkin);
    bool const isChangeDimension = (packetId == core::protocol::PacketIds::ChangeDimension);
    auto const semantics         = packet::describePacketLifecycle(packetId);
    bool const isConfig          = semantics.isConfiguration();
    if (!isFullChunk && !isSubChunk && !isSetTime && !isPlayerList && !isPlayerSkin && !isChangeDimension
        && !isConfig) {
        return;
    }

    if (isChangeDimension) {
        if (auto const dimId = ports::packetCodec().extractPacketDimension(packetId, payload);
            dimId.has_value() && *dimId >= 0) {
            mTrackedDimensionId = *dimId;
        }
        return;
    }

    if (isSetTime) {
        mSetTimePacket = core::format::SerializedPacket{packetId, std::move(payload)};
        return;
    }

    if (isConfig) {
        bool const isStartGame = (packetId == core::protocol::PacketIds::StartGame);
        auto       parsedStart = isStartGame ? ports::packetCodec().parseStartGameIdentity(payload) : std::nullopt;
        bool const protectFromEviction = (semantics.lifecycle == packet::PacketLifecycle::PreWorldHandshake);
        observeConfigurationPacket(
            packetId,
            std::move(payload),
            semantics.startsConfigurationEpoch,
            semantics.supersedes,
            semantics.keepsSequence(),
            protectFromEviction
        );
        if (isStartGame) {
            mStartGameIdentity = std::move(parsedStart);
            mLocalPlayerCandidate.reset();
            if (mStartGameIdentity.has_value()) {
                if (auto const it = mObservedPlayersByUniqueId.find(mStartGameIdentity->entityUniqueId);
                    it != mObservedPlayersByUniqueId.end()) {
                    mLocalPlayerCandidate = it->second;
                }
            }
        }
        return;
    }

    if (isPlayerList) {
        std::vector<ports::PlayerListEntrySummary> entries;
        if (ports::packetCodec().parsePlayerListEntries(payload, entries)) {
            for (auto const& entry : entries) {
                if (entry.isRemove) continue;
                if (mObservedPlayersByUniqueId.contains(entry.uniqueId)
                    || mObservedPlayersByUniqueId.size() < kMaxObservedPlayers) {
                    mObservedPlayersByUniqueId[entry.uniqueId] = entry;
                }
                if (mStartGameIdentity.has_value() && entry.uniqueId == mStartGameIdentity->entityUniqueId) {
                    mLocalPlayerCandidate = entry;
                }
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

    auto dimensionId = ports::packetCodec().extractPacketDimension(packetId, payload);
    if (!dimensionId.has_value() || *dimensionId < 0) {
        dimensionId = mTrackedDimensionId;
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
            std::move(payload),
            dimensionId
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
        std::move(payload),
        dimensionId
    );
}

ports::LocalPlayerRemapSpec PassiveWorldCache::buildLocalPlayerRemapSpec() const noexcept {
    ports::LocalPlayerRemapSpec spec;
    if (mStartGameIdentity) {
        spec.sourceUniqueId  = mStartGameIdentity->entityUniqueId;
        spec.sourceRuntimeId = mStartGameIdentity->runtimeId;
        if (mLocalPlayerCandidate && mLocalPlayerCandidate->uniqueId == spec.sourceUniqueId) {
            spec.sourceUuid = mLocalPlayerCandidate->uuid;
        }
    }
    spec.targetUniqueId  = core::protocol::kRecordedPlayerUniqueId;
    spec.targetRuntimeId = core::protocol::kRecordedPlayerRuntimeId;
    spec.targetUuid      = core::protocol::kSyntheticRecordedPlayerUuid;
    return spec;
}

PassiveWorldSnapshot PassiveWorldCache::collectSnapshot(
    std::optional<ports::LocalPlayerRemapSpec> specOverride,
    std::optional<int32_t>                     targetDimensionId
) const {
    PassiveWorldSnapshot snapshot;
    snapshot.configurationPackets = mConfigStore.packets();

    auto const matchesTargetDimension = [&](ChunkEntry const& entry) {
        return !targetDimensionId.has_value() || !entry.dimensionId.has_value()
            || *entry.dimensionId == *targetDimensionId;
    };

    snapshot.chunkPackets.reserve(mFullChunks.size() + mSubChunks.size());
    for (auto const& entry : mFullChunks) {
        if (!matchesTargetDimension(entry)) continue;
        snapshot.chunkPackets.push_back(
            core::format::SerializedPacket{core::protocol::PacketIds::FullChunkData, entry.payload}
        );
        ++snapshot.fullChunkCount;
    }
    for (auto const& entry : mSubChunks) {
        if (!matchesTargetDimension(entry)) continue;
        snapshot.chunkPackets.push_back(
            core::format::SerializedPacket{core::protocol::PacketIds::SubChunkPacket, entry.payload}
        );
        ++snapshot.subChunkCount;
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
                auto remap = ports::packetCodec().remapLocalPlayerPacket(pkt.packetId, pkt.payload, spec);
                if (remap.remapped()) {
                    snapshot.snapshotGamePackets.push_back({pkt.packetId, std::move(remap.payload)});
                    continue;
                }
                if (remap.failed()) {
                    // Skip packets that failed remapping so unredacted identity data is not written.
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
