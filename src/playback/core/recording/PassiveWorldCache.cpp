#include "playback/core/recording/PassiveWorldCache.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/PacketLifecycle.h"

#include <utility>
#include <vector>

namespace playback::core::recording {

void PassiveWorldCache::clear() noexcept {
    ++mEpoch;
    mConfigStore.clear();
    mSyntheticConfigPacketIds.clear();
    mSetTimePacket.reset();
    mTerrainStats = {};
    mChunks.clear();
    mFullChunks.clear();
    mSubChunks.clear();
    mFullSeqByCoord.clear();
    mLatestSeqByCoord.clear();
    mChunkBytes = 0;
    mTrackedDimensionId.reset();
    mStartGameIdentity.reset();
    mPlayerListPackets.clear();
    mPlayerSkinPackets.clear();
    mObservedPlayersByUniqueId.clear();
    mLocalPlayerCandidate.reset();
}

void PassiveWorldCache::onWorldSessionChanged(uint64_t worldSessionId) noexcept {
    if (worldSessionId == 0 || (mWorldSessionId != 0 && mWorldSessionId != worldSessionId)) {
        clear();
    }
    mWorldSessionId = worldSessionId;
}

void PassiveWorldCache::setCurrentDimension(int32_t dimensionId) noexcept {
    if (dimensionId >= 0) mTrackedDimensionId = dimensionId;
    else mTrackedDimensionId.reset();
}

bool PassiveWorldCache::hasConfigurationPacket(uint16_t packetId) const noexcept {
    return mConfigStore.contains(packetId);
}

void PassiveWorldCache::observeSyntheticConfigurationPacket(uint16_t packetId, std::string payload) {
    if (mConfigStore.contains(packetId)) return;
    mConfigStore.observe(packetId, std::move(payload), packet::describePacketLifecycle(packetId), kConfigPolicy);
    if (mConfigStore.contains(packetId)) mSyntheticConfigPacketIds.insert(packetId);
}

void PassiveWorldCache::clearSyntheticConfigurationPackets() noexcept {
    for (auto packetId : mSyntheticConfigPacketIds) mConfigStore.erase(packetId);
    mSyntheticConfigPacketIds.clear();
}

void PassiveWorldCache::observePacket(
    uint16_t                packetId,
    std::string             payload,
    std::optional<uint32_t> serializationMode
) {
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
        if (auto const dimId = protocol::extractPacketDimension(packetId, payload);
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
        if (semantics.startsConfigurationEpoch) clear();
        if (mSyntheticConfigPacketIds.erase(packetId)) mConfigStore.erase(packetId);
        bool const isStartGame = (packetId == core::protocol::PacketIds::StartGame);
        auto       parsedStart = isStartGame ? protocol::parseStartGameIdentity(payload) : std::nullopt;
        mConfigStore.observe(packetId, std::move(payload), semantics, kConfigPolicy);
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
        std::vector<protocol::PlayerListEntrySummary> entries;
        if (protocol::parsePlayerListEntries(payload, entries)) {
            for (auto const& entry : entries) {
                std::erase_if(mObservedPlayersByUniqueId, [&](auto const& player) {
                    return player.second.uuid == entry.uuid && (entry.isRemove || player.first != entry.uniqueId);
                });
                if (mLocalPlayerCandidate && mLocalPlayerCandidate->uuid == entry.uuid
                    && (entry.isRemove || mLocalPlayerCandidate->uniqueId != entry.uniqueId)) {
                    mLocalPlayerCandidate.reset();
                }
                if (entry.isRemove) continue;
                if (!mObservedPlayersByUniqueId.contains(entry.uniqueId)
                    && mObservedPlayersByUniqueId.size() >= kMaxObservedPlayers) {
                    auto victim = mObservedPlayersByUniqueId.begin();
                    if (mLocalPlayerCandidate && victim->first == mLocalPlayerCandidate->uniqueId) ++victim;
                    mObservedPlayersByUniqueId.erase(victim);
                }
                mObservedPlayersByUniqueId.insert_or_assign(entry.uniqueId, entry);
                if (mStartGameIdentity.has_value() && entry.uniqueId == mStartGameIdentity->entityUniqueId) {
                    mLocalPlayerCandidate = entry;
                }
            }
        }
        if (mPlayerListPackets.size() >= kMaxPlayerListPackets) {
            mPlayerListPackets.pop_front();
        }
        mPlayerListPackets.push_back({packetId, std::move(payload), serializationMode});
        return;
    }

    if (isPlayerSkin) {
        if (mPlayerSkinPackets.size() >= kMaxPlayerSkinPackets) {
            mPlayerSkinPackets.pop_front();
        }
        mPlayerSkinPackets.push_back({packetId, std::move(payload), serializationMode});
        return;
    }

    observeTerrain(packetId, std::move(payload));
}

void PassiveWorldCache::eraseChunk(uint64_t seqId) {
    auto const  it    = mChunks.find(seqId);
    auto const& entry = it->second;
    if (entry.packetId == protocol::PacketIds::FullChunkData) {
        mFullChunks.erase(seqId);
        if (entry.fullKey) mFullSeqByCoord.erase(*entry.fullKey);
    } else {
        mSubChunks.erase(seqId);
        for (auto const& c : entry.coords) {
            auto owner = mLatestSeqByCoord.find({mEpoch, entry.dimensionId, c.x, c.y, c.z});
            if (owner != mLatestSeqByCoord.end() && owner->second == seqId) mLatestSeqByCoord.erase(owner);
        }
    }
    mChunkBytes -= entry.payload.size();
    mChunks.erase(it);
}

void PassiveWorldCache::observeTerrain(uint16_t packetId, std::string payload) {
    auto filter      = filterTerrainPacket(packetId, payload);
    auto dimensionId = filter.dimension;
    switch (filter.status) {
    case TerrainFilterStatus::DegradedBlobDependent:
        ++mTerrainStats.degradedBlobTerrainPackets;
        return;
    case TerrainFilterStatus::DegradedInvalid:
        if (filter.decoded) {
            ++mTerrainStats.degradedInvalidTerrainPackets;
            return;
        }
        ++mTerrainStats.degradedUnparsedTerrainPackets;
        dimensionId = protocol::extractPacketDimension(packetId, payload);
        break;
    case TerrainFilterStatus::Filtered:
        payload.swap(filter.filteredPayload);
        ++mTerrainStats.filteredSubChunkPackets;
        mTerrainStats.droppedSubChunkEntries += filter.droppedSubChunks;
        break;
    case TerrainFilterStatus::Accepted:
        break;
    case TerrainFilterStatus::NotTerrain:
        return;
    }
    if (payload.size() > kMaxChunkBytes) return;
    if (!dimensionId || *dimensionId < 0) dimensionId = mTrackedDimensionId;

    bool const full  = packetId == protocol::PacketIds::FullChunkData;
    auto const seqId = ++mNextSeqId;
    ChunkEntry entry{packetId, std::move(payload), dimensionId, std::nullopt, {}};
    if (filter.status == TerrainFilterStatus::DegradedInvalid) {
        // Without coordinates, only an immediately repeated packet is redundant.
        if (!mChunks.empty()) {
            auto const& last = mChunks.rbegin()->second;
            if (last.packetId == packetId && !last.fullKey && last.coords.empty() && last.dimensionId == dimensionId
                && last.payload == entry.payload)
                return;
        }
    } else if (full) {
        auto const& header = *filter.levelChunk;
        entry.fullKey.emplace(mEpoch, dimensionId, header.chunkX, header.chunkZ);
        if (auto old = mFullSeqByCoord.find(*entry.fullKey); old != mFullSeqByCoord.end()) eraseChunk(old->second);
        mFullSeqByCoord.emplace(*entry.fullKey, seqId);
    } else {
        entry.coords = std::move(filter.subChunkCoords);
        for (auto const& c : entry.coords) {
            auto [owner, inserted] = mLatestSeqByCoord.try_emplace(SubKey{mEpoch, dimensionId, c.x, c.y, c.z}, seqId);
            if (!inserted) {
                if (owner->second == seqId) continue;
                auto const oldSeqId = std::exchange(owner->second, seqId);
                if (--mChunks.at(oldSeqId).liveCoordCount == 0) eraseChunk(oldSeqId);
            }
            ++entry.liveCoordCount;
        }
    }

    mChunkBytes += entry.payload.size();
    mChunks.emplace(seqId, std::move(entry));
    auto& ids = full ? mFullChunks : mSubChunks;
    ids.insert(seqId);
    if (ids.size() > (full ? kMaxFullChunks : kMaxSubChunks)) eraseChunk(*ids.begin());
    while (mChunkBytes > kMaxChunkBytes) eraseChunk(mChunks.begin()->first);
}

protocol::LocalPlayerRemapSpec
PassiveWorldCache::buildLocalPlayerRemapSpec(std::optional<std::array<uint8_t, 16>> targetUuid) const noexcept {
    protocol::LocalPlayerRemapSpec spec;
    if (mStartGameIdentity) {
        spec.sourceUniqueId  = mStartGameIdentity->entityUniqueId;
        spec.sourceRuntimeId = mStartGameIdentity->runtimeId;
        if (mLocalPlayerCandidate && mLocalPlayerCandidate->uniqueId == spec.sourceUniqueId) {
            spec.sourceUuid = mLocalPlayerCandidate->uuid;
        }
    }
    spec.targetUniqueId  = core::protocol::kRecordedPlayerUniqueId;
    spec.targetRuntimeId = core::protocol::kRecordedPlayerRuntimeId;
    if (targetUuid == std::array<uint8_t, 16>{}) targetUuid.reset();
    spec.targetUuid = targetUuid.value_or(core::protocol::kSyntheticRecordedPlayerUuid);
    return spec;
}

PassiveWorldSnapshot PassiveWorldCache::collectSnapshot(
    std::optional<protocol::LocalPlayerRemapSpec> remapSpecOverride,
    std::optional<int32_t>                     targetDimensionId,
    std::optional<std::array<uint8_t, 16>>       targetUuid,
    protocol::NativeLocalPlayerRemapFn const&    nativeRemap
) const {
    PassiveWorldSnapshot snapshot;
    snapshot.configurationPackets = mConfigStore.packets();

    auto const matchesTargetDimension = [&](ChunkEntry const& entry) {
        return !targetDimensionId.has_value() || !entry.dimensionId.has_value()
            || *entry.dimensionId == *targetDimensionId;
    };

    snapshot.chunkPackets.reserve(mFullChunks.size() + mSubChunks.size());
    for (auto const& [seqId, entry] : mChunks) {
        if (!matchesTargetDimension(entry)) continue;
        snapshot.chunkPackets.push_back({entry.packetId, entry.payload});
        if (entry.packetId == protocol::PacketIds::FullChunkData) ++snapshot.fullChunkCount;
        else ++snapshot.subChunkCount;
    }

    snapshot.snapshotGamePackets.reserve(
        (mSetTimePacket.has_value() ? 1u : 0u) + mPlayerListPackets.size() + mPlayerSkinPackets.size()
    );
    if (mSetTimePacket.has_value()) {
        snapshot.snapshotGamePackets.push_back(*mSetTimePacket);
    }

    auto const defaults = buildLocalPlayerRemapSpec(targetUuid);
    auto       spec     = remapSpecOverride.value_or(defaults);
    if (targetUuid || spec.targetUuid == std::array<uint8_t, 16>{}) spec.targetUuid = defaults.targetUuid;
    auto const appendPackets = [&](auto const& packets) {
        for (auto const& pkt : packets) {
            using Status = protocol::LocalPlayerRemapStatus;
            auto remap =
                protocol::remapLocalPlayerPacket(pkt.packetId, pkt.payload, spec, pkt.serializationMode, nativeRemap);
            switch (remap.status) {
            case Status::Remapped:
                snapshot.snapshotGamePackets.push_back({pkt.packetId, std::move(remap.payload)});
                break;
            case Status::NotApplicable:
            case Status::NotMatched:
                snapshot.snapshotGamePackets.push_back({pkt.packetId, pkt.payload});
                break;
            case Status::SourceUnresolved:
                ++snapshot.droppedUnresolvedSnapshotPackets;
                break;
            case Status::Failed:
            case Status::Unsupported:
                ++snapshot.droppedFailedSnapshotPackets;
                break;
            }
        }
    };
    appendPackets(mPlayerListPackets);
    appendPackets(mPlayerSkinPackets);

    return snapshot;
}

} // namespace playback::core::recording
