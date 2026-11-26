#include "RecorderInternal.h"

#include "playback/game/compat/DimensionCompat.h"
#include "playback/packet/PacketLifecycle.h"

#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ActorEventPacket.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/AnimatePacket.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEffectPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetActorMotionPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/TakeItemActorPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorLink.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/BedrockBlockNames.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace playback::record {
using namespace playback::packet;

namespace {

bool isSuccessfulSubChunkResult(SubChunkPacket::SubChunkRequestResult result) {
    return result == SubChunkPacket::SubChunkRequestResult::Success
        || result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;
}

bool remapRuntimeId(ActorRuntimeID& id, ActorRuntimeID source, ActorRuntimeID target) {
    if (id.rawID != source.rawID) return false;
    id = target;
    return true;
}

bool packetCarriesBlockNetworkIds(MinecraftPacketIds packetId) {
    switch (packetId) {
    case MinecraftPacketIds::UpdateBlock:
    case MinecraftPacketIds::UpdateBlockSynced:
    case MinecraftPacketIds::UpdateSubChunkBlocks:
        return true;
    default:
        return false;
    }
}

// Sequential palette indices only mean something on the recording server, so store the portable hash instead.
bool portableBlockNetworkId(uint& runtimeId, BlockPalette const& palette) {
    auto const& sequentialBlocks = *palette.mBlockFromNetworkId;
    if (runtimeId >= sequentialBlocks.size()) return false;

    auto const* block = sequentialBlocks[runtimeId];
    if (!block || block->mSerializationIdHashForNetwork == 0) return false;
    if (runtimeId == block->mSerializationIdHashForNetwork) return false;

    runtimeId = block->mSerializationIdHashForNetwork;
    return true;
}

bool makeBlockNetworkIdsPortable(Packet& packet, BlockPalette const& palette) {
    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        return portableBlockNetworkId(static_cast<UpdateBlockPacket&>(packet).mRuntimeId, palette);
    case MinecraftPacketIds::UpdateBlockSynced:
        return portableBlockNetworkId(static_cast<UpdateBlockSyncedPacket&>(packet).mRuntimeId, palette);
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto& changed = *static_cast<UpdateSubChunkBlocksPacket&>(packet).mBlocksChanged;
        bool  updated = false;
        for (auto* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto& info : *blocks) {
                updated |= portableBlockNetworkId(info.mRuntimeId, palette);
            }
        }
        return updated;
    }
    default:
        return false;
    }
}

bool packetMayReferenceRecordedPlayer(MinecraftPacketIds packetId) {
    switch (packetId) {
    case MinecraftPacketIds::AddActor:
    case MinecraftPacketIds::AddPlayer:
    case MinecraftPacketIds::PlayerList:
    case MinecraftPacketIds::PlayerSkin:
    case MinecraftPacketIds::RemoveActor:
    case MinecraftPacketIds::TakeItemActor:
    case MinecraftPacketIds::ActorEvent:
    case MinecraftPacketIds::MobEffect:
    case MinecraftPacketIds::UpdateAttributes:
    case MinecraftPacketIds::PlayerEquipment:
    case MinecraftPacketIds::MobArmorEquipment:
    case MinecraftPacketIds::SetActorData:
    case MinecraftPacketIds::SetActorMotion:
    case MinecraftPacketIds::SetActorLink:
    case MinecraftPacketIds::Animate:
    case MinecraftPacketIds::PlayerAction:
    case MinecraftPacketIds::LevelSoundEvent:
    case MinecraftPacketIds::UpdatePlayerGameType:
        return true;
    default:
        return false;
    }
}

// Mirrors remapRecordedPlayerReferences on the live packet, so packets about other actors skip the decode round trip.
bool referencesRecordedPlayer(
    Packet const&    packet,
    ActorUniqueID    sourceUniqueId,
    ActorRuntimeID   sourceRuntimeId,
    mce::UUID const& sourceUuid
) {
    auto const runtime = [&sourceRuntimeId](ActorRuntimeID const& id) { return id.rawID == sourceRuntimeId.rawID; };
    auto const unique  = [&sourceUniqueId](ActorUniqueID const& id) { return id.rawID == sourceUniqueId.rawID; };
    switch (packet.getId()) {
    case MinecraftPacketIds::AddActor: {
        auto const& addActor = static_cast<AddActorPacket const&>(packet);
        return std::any_of(addActor.mLinks->begin(), addActor.mLinks->end(), [&unique](ActorLink const& link) {
            return unique(link.A) || unique(link.B);
        });
    }
    case MinecraftPacketIds::AddPlayer: {
        auto const& addPlayer   = static_cast<AddPlayerPacket const&>(packet);
        bool const  matchesUniq = [&](auto const& pkt) {
            if constexpr (requires { pkt.mEntityId; }) {
                return unique(pkt.mEntityId);
            } else {
                return unique(*pkt.mAbilitiesData->mTargetPlayer);
            }
        }(addPlayer);
        if (matchesUniq || runtime(addPlayer.mRuntimeId) || *addPlayer.mUuid == sourceUuid) {
            return true;
        }
        return std::any_of(addPlayer.mLinks->begin(), addPlayer.mLinks->end(), [&unique](ActorLink const& link) {
            return unique(link.A) || unique(link.B);
        });
    }
    case MinecraftPacketIds::PlayerList: {
        auto const& entries = *static_cast<PlayerListPacket const&>(packet).mEntries;
        return std::any_of(entries.begin(), entries.end(), [&](auto const& entry) {
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
            auto const* added = std::get_if<PlayerListPacketPayload::AddEntry>(&entry);
            return added && (unique(added->mId) || *added->mUUID == sourceUuid);
#else
            return unique(entry.mId) || *entry.mUUID == sourceUuid;
#endif
        });
    }
    case MinecraftPacketIds::RemoveActor:
        return unique(static_cast<RemoveActorPacket const&>(packet).mEntityId);
    case MinecraftPacketIds::TakeItemActor: {
        auto const& takeItem = static_cast<TakeItemActorPacket const&>(packet);
        return runtime(takeItem.mItemId) || runtime(takeItem.mActorId);
    }
    case MinecraftPacketIds::ActorEvent:
        return runtime(static_cast<ActorEventPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::MobEffect:
        return runtime(static_cast<MobEffectPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::UpdateAttributes:
        return runtime(static_cast<UpdateAttributesPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::PlayerEquipment:
        return runtime(static_cast<MobEquipmentPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::MobArmorEquipment:
        return runtime(static_cast<MobArmorEquipmentPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::SetActorData:
        return runtime(static_cast<SetActorDataPacket const&>(packet).mId);
    case MinecraftPacketIds::SetActorMotion:
        return runtime(static_cast<SetActorMotionPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::SetActorLink: {
        auto const& link = *static_cast<SetActorLinkPacket const&>(packet).mLink;
        return unique(link.A) || unique(link.B);
    }
    case MinecraftPacketIds::Animate:
        return runtime(static_cast<AnimatePacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::PlayerAction:
        return runtime(static_cast<PlayerActionPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::LevelSoundEvent:
        return unique(static_cast<LevelSoundEventPacket const&>(packet).mActor);
    case MinecraftPacketIds::UpdatePlayerGameType:
        return unique(static_cast<UpdatePlayerGameTypePacket const&>(packet).mTargetPlayer);
    default:
        return true;
    }
}

} // namespace

namespace detail {

bool remapUniqueId(ActorUniqueID& id, ActorUniqueID source, ActorUniqueID target) {
    if (id.rawID != source.rawID) return false;
    id = target;
    return true;
}

bool remapRecordedPlayerReferences(
    Packet&          packet,
    ActorUniqueID    sourceUniqueId,
    ActorRuntimeID   sourceRuntimeId,
    mce::UUID const& sourceUuid,
    ActorUniqueID    targetUniqueId,
    ActorRuntimeID   targetRuntimeId,
    mce::UUID const& targetUuid
) {
    switch (packet.getId()) {
    case MinecraftPacketIds::AddActor: {
        auto& addActor = static_cast<AddActorPacket&>(packet);
        bool  changed  = false;
        for (auto& link : *addActor.mLinks) {
            changed |= remapUniqueId(link.A, sourceUniqueId, targetUniqueId);
            changed |= remapUniqueId(link.B, sourceUniqueId, targetUniqueId);
        }
        return changed;
    }
    case MinecraftPacketIds::AddPlayer: {
        auto&      addPlayer   = static_cast<AddPlayerPacket&>(packet);
        bool const matchesUniq = [&](auto const& pkt) {
            if constexpr (requires { pkt.mEntityId; }) {
                return pkt.mEntityId->rawID == sourceUniqueId.rawID;
            } else {
                return pkt.mAbilitiesData->mTargetPlayer->rawID == sourceUniqueId.rawID;
            }
        }(addPlayer);
        bool changed = matchesUniq || addPlayer.mRuntimeId->rawID == sourceRuntimeId.rawID || *addPlayer.mUuid == sourceUuid;
        for (auto& link : *addPlayer.mLinks) {
            changed |= remapUniqueId(link.A, sourceUniqueId, targetUniqueId);
            changed |= remapUniqueId(link.B, sourceUniqueId, targetUniqueId);
        }
        if (!changed) return false;
        addPlayer.mUuid      = targetUuid;
        addPlayer.mRuntimeId = targetRuntimeId;
        [&](auto& pkt) {
            if constexpr (requires { pkt.mEntityId; }) {
                pkt.mEntityId = targetUniqueId;
            } else {
                pkt.mAbilitiesData->mTargetPlayer = targetUniqueId;
            }
        }(addPlayer);
        addPlayer.mPlatformOnlineId->clear();
        addPlayer.mDeviceId->clear();
        return true;
    }
    case MinecraftPacketIds::PlayerList: {
        bool  changed    = false;
        auto& playerList = static_cast<PlayerListPacket&>(packet);
        for (auto& entry : *playerList.mEntries) {
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
            if (auto entryP = std::get_if<PlayerListPacketPayload::AddEntry>(&entry)) {
                if (entryP->mId->rawID != sourceUniqueId.rawID && *entryP->mUUID != sourceUuid) continue;
                entryP->mId   = targetUniqueId;
                entryP->mUUID = targetUuid;
                entryP->mXUID->clear();
                entryP->mPlatformOnlineId->clear();
                changed = true;
            }
#else
            if (entry.mId->rawID != sourceUniqueId.rawID && *entry.mUUID != sourceUuid) continue;
            entry.mId   = targetUniqueId;
            entry.mUUID = targetUuid;
            entry.mXUID->clear();
            entry.mPlatformOnlineId->clear();
            changed = true;
#endif
        }
        return changed;
    }
    case MinecraftPacketIds::PlayerSkin: {
        auto& skinPacket = static_cast<PlayerSkinPacket&>(packet);
        if (*skinPacket.mUUID != sourceUuid) return false;
        skinPacket.mUUID = targetUuid;
        return true;
    }
    case MinecraftPacketIds::RemoveActor:
        return remapUniqueId(static_cast<RemoveActorPacket&>(packet).mEntityId, sourceUniqueId, targetUniqueId);
    case MinecraftPacketIds::TakeItemActor: {
        auto& takeItem  = static_cast<TakeItemActorPacket&>(packet);
        bool  changed   = remapRuntimeId(takeItem.mItemId, sourceRuntimeId, targetRuntimeId);
        changed        |= remapRuntimeId(takeItem.mActorId, sourceRuntimeId, targetRuntimeId);
        return changed;
    }
    case MinecraftPacketIds::ActorEvent:
        return remapRuntimeId(static_cast<ActorEventPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::MobEffect:
        return remapRuntimeId(static_cast<MobEffectPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::UpdateAttributes:
        return remapRuntimeId(
            static_cast<UpdateAttributesPacket&>(packet).mRuntimeId,
            sourceRuntimeId,
            targetRuntimeId
        );
    case MinecraftPacketIds::PlayerEquipment:
        return remapRuntimeId(static_cast<MobEquipmentPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::MobArmorEquipment:
        return remapRuntimeId(
            static_cast<MobArmorEquipmentPacket&>(packet).mRuntimeId,
            sourceRuntimeId,
            targetRuntimeId
        );
    case MinecraftPacketIds::SetActorData:
        return remapRuntimeId(static_cast<SetActorDataPacket&>(packet).mId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::SetActorMotion:
        return remapRuntimeId(static_cast<SetActorMotionPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::SetActorLink: {
        auto& link     = *static_cast<SetActorLinkPacket&>(packet).mLink;
        bool  changed  = remapUniqueId(link.A, sourceUniqueId, targetUniqueId);
        changed       |= remapUniqueId(link.B, sourceUniqueId, targetUniqueId);
        return changed;
    }
    case MinecraftPacketIds::Animate:
        return remapRuntimeId(static_cast<AnimatePacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::PlayerAction:
        return remapRuntimeId(static_cast<PlayerActionPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::LevelSoundEvent:
        return remapUniqueId(static_cast<LevelSoundEventPacket&>(packet).mActor, sourceUniqueId, targetUniqueId);
    case MinecraftPacketIds::UpdatePlayerGameType:
        return remapUniqueId(
            static_cast<UpdatePlayerGameTypePacket&>(packet).mTargetPlayer,
            sourceUniqueId,
            targetUniqueId
        );
    default:
        return false;
    }
}

} // namespace detail

void Recorder::recordReceivedPacket(Packet const& packet, std::string_view payload) {
    switch (packet.getId()) {
    // Spawns are rebuilt from the entity the handler creates.
    case MinecraftPacketIds::AddActor:
    case MinecraftPacketIds::AddItemActor:
        return;
    case MinecraftPacketIds::FullChunkData:
        recordLevelChunkPacket(static_cast<LevelChunkPacket const&>(packet), payload);
        return;
    default:
        recordGamePacket(packet, payload);
    }
}

void Recorder::recordHandledPacket(Packet const& packet) {
    switch (packet.getId()) {
    case MinecraftPacketIds::AddActor:
        recordSpawnedActor(*static_cast<AddActorPacket const&>(packet).mRuntimeId, packet);
        return;
    case MinecraftPacketIds::AddItemActor:
        recordSpawnedActor(*static_cast<AddItemActorPacket const&>(packet).mRuntimeId, packet);
        return;
    default:
        return;
    }
}

void Recorder::recordSpawnedActor(ActorRuntimeID runtimeId, Packet const& fallbackPacket) {
    if (!isActive()) return;

    auto  client      = ll::service::getClientInstance();
    auto* localPlayer = client ? client->getLocalPlayer() : nullptr;
    auto* actor       = localPlayer ? localPlayer->getLevel().getRuntimeEntity(runtimeId, false) : nullptr;
    if (!actor) {
        detail::getRecorderLogger().warn(
            "Unable to find spawned actor {} for timeline reconstruction; recording the original {}",
            runtimeId.rawID,
            fallbackPacket.getName()
        );
        recordGamePacket(fallbackPacket);
        return;
    }

    auto spawnPacket = actor->tryCreateAddActorPacket();
    if (!spawnPacket) {
        detail::getRecorderLogger().warn(
            "Unable to reconstruct a replayable spawn packet for actor {}; recording the original {}",
            runtimeId.rawID,
            fallbackPacket.getName()
        );
        recordGamePacket(fallbackPacket);
    } else {
        detail::syncAddActorPacketTransform(*spawnPacket, *actor);
        recordGamePacket(*spawnPacket);
    }

    if (!actor->hasCategory(ActorCategory::Mob)) return;

    PlaybackSetEquipmentPacket equipment(*actor, runtimeId);
    for (auto const& packet : equipment.createPackets()) {
        recordGamePacket(*packet);
    }
}

void Recorder::ensureRecordedItemRegistry(Level& level) {
    auto const packetId = static_cast<int32_t>(MinecraftPacketIds::ItemRegistryPacket);
    bool       recorded = false;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        recorded = mConfigurationPacketIndices.contains(packetId);
    }
    if (!recorded) {
        // Fallback for sessions joined before recording hooks were installed. It lacks the server's item components.
        try {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
            if (!packet) throw std::runtime_error("Unable to create the item registry packet");
            *static_cast<ItemRegistryPacket&>(*packet).mItems = ItemData::fromItemRegistry(level.getItemRegistry());
            mRecordingSyntheticItemRegistry                   = true;
            recordConfigurationPacket(*packet, describePacketLifecycle(MinecraftPacketIds::ItemRegistryPacket));
            mRecordingSyntheticItemRegistry = false;
        } catch (std::exception const& error) {
            mRecordingSyntheticItemRegistry = false;
            detail::getRecorderLogger().error("Unable to record the item registry: {}", error.what());
        } catch (...) {
            mRecordingSyntheticItemRegistry = false;
            detail::getRecorderLogger().error("Unable to record the item registry");
        }
    }

    char const* source = "none";
    if (mItemRegistrySource == ItemRegistrySource::Original) source = "original";
    else if (mItemRegistrySource == ItemRegistrySource::Synthetic) source = "synthetic";
    detail::getRecorderLogger().info(
        "Recorded item registry items={} custom={} componentBased={} source={}",
        mItemRegistryItems,
        mItemRegistryCustom,
        mItemRegistryComponentBased,
        source
    );
}

void Recorder::recordConfigurationPacket(
    Packet const&                   packet,
    PacketLifecycleSemantics const& semantics,
    std::string_view                payload
) {
    try {
        if (!semantics.isConfiguration()) return;

        auto const packetType = packet.getId();

        if (packetType == MinecraftPacketIds::ItemRegistryPacket) {
            int total          = 0;
            int custom         = 0;
            int componentBased = 0;
            for (auto const& item : *static_cast<ItemRegistryPacket const&>(packet).mItems) {
                ++total;
                if (!item.mName->getString().starts_with("minecraft:")) ++custom;
                if (static_cast<bool>(item.mIsComponentBased)) ++componentBased;
            }
            mItemRegistryItems          = total;
            mItemRegistryCustom         = custom;
            mItemRegistryComponentBased = componentBased;
            mItemRegistrySource =
                mRecordingSyntheticItemRegistry ? ItemRegistrySource::Synthetic : ItemRegistrySource::Original;
        }

        BinaryStream stream;
        if (payload.empty()) packet.write(stream);
        else stream.mBuffer.assign(payload);

        auto const       packetId = static_cast<int32_t>(packetType);
        std::scoped_lock lock(mPendingGamePacketsMutex);

        if (semantics.startsConfigurationEpoch) {
            mConfigurationPackets.clear();
            mConfigurationPacketIndices.clear();
            // The cached item table went with the epoch; a later synthetic one must not inherit its label.
            mItemRegistrySource         = ItemRegistrySource::None;
            mItemRegistryItems          = 0;
            mItemRegistryCustom         = 0;
            mItemRegistryComponentBased = 0;
        }

        if (semantics.supersedes) {
            auto const supersededPacketId = static_cast<int32_t>(*semantics.supersedes);
            mConfigurationPackets.erase(
                std::remove_if(
                    mConfigurationPackets.begin(),
                    mConfigurationPackets.end(),
                    [supersededPacketId](auto const& cached) { return cached.mPacketId == supersededPacketId; }
                ),
                mConfigurationPackets.end()
            );
            mConfigurationPacketIndices.clear();
            for (size_t index = 0; index < mConfigurationPackets.size(); ++index) {
                mConfigurationPacketIndices.insert_or_assign(mConfigurationPackets[index].mPacketId, index);
            }
        }

        auto const existing = mConfigurationPacketIndices.find(packetId);
        if (existing != mConfigurationPacketIndices.end()) {
            auto& cached = mConfigurationPackets[existing->second];
            if (cached.mPayload == stream.mBuffer) return;
            if (semantics.keepsSequence()) {
                mConfigurationPacketIndices.insert_or_assign(packetId, mConfigurationPackets.size());
                mConfigurationPackets.push_back({packetId, std::move(stream.mBuffer)});
            } else {
                cached.mPayload = std::move(stream.mBuffer);
            }
            return;
        }

        mConfigurationPacketIndices.emplace(packetId, mConfigurationPackets.size());
        mConfigurationPackets.push_back({packetId, std::move(stream.mBuffer)});
    } catch (std::exception const& exception) {
        detail::getRecorderLogger().error(
            "Unable to serialize replay configuration packet {}: {}",
            packet.getName(),
            exception.what()
        );
    } catch (...) {
        detail::getRecorderLogger().error("Unable to serialize replay configuration packet {}", packet.getName());
    }
}

void Recorder::recordCompletedChunk(ChunkPos const& pos, Dimension const& dimension) {
    if (mState.load(std::memory_order_acquire) != State::Recording) return;

    auto const dimensionId = game::compat::dimensionIdValue(dimension.getDimensionId());
    {
        std::scoped_lock lock(mPendingPortableChunksMutex);
        auto const       byDimension = mPendingPortableChunks.find(dimensionId);
        if (byDimension == mPendingPortableChunks.end() || !byDimension->second.contains(pos)) return;
    }

    if (!dimension.mChunkSource) return;
    auto chunk = dimension.mChunkSource->getExistingChunk(pos);
    if (!chunk || chunk->mIsEmptyClientChunk
        || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return;
    }

    auto const dimensionMinHeight = static_cast<int>(dimension.mHeightRange->mMin);
    auto const dimensionMaxHeight = static_cast<int>(dimension.mHeightRange->mMax);
    auto const subChunkCount      = static_cast<size_t>(dimension.getHeightInSubchunks());
    if (dimensionMinHeight % 16 != 0 || dimensionMaxHeight <= dimensionMinHeight
        || static_cast<size_t>((dimensionMaxHeight - dimensionMinHeight) / 16) != subChunkCount
        || chunk->mSubChunks->empty()) {
        return;
    }

    // This runs inside the engine's chunk-completion continuation on the main thread, once per column. Only the
    // timeline slot is reserved here; flushGamePackets serializes every column completed this tick in parallel.
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        mPendingGamePackets.push_back({DeferredChunkPacketId, {}});
        mDeferredCompletedChunks.push_back({pos, dimensionId, dimensionMinHeight / 16, std::move(chunk)});
    }

    std::scoped_lock lock(mPendingPortableChunksMutex);
    auto const       byDimension = mPendingPortableChunks.find(dimensionId);
    if (byDimension == mPendingPortableChunks.end()) return;
    byDimension->second.erase(pos);
    if (byDimension->second.empty()) mPendingPortableChunks.erase(byDimension);
}

bool Recorder::serializeDeferredCompletedChunk(
    DeferredCompletedChunk const& job,
    Block const&                  air,
    SaveContext const&            saveContext,
    std::string&                  levelChunkPayload,
    std::string&                  subChunkPayload
) {
    auto const& pos   = job.pos;
    auto const& chunk = *job.chunk;
    // The column may have been discarded later in the tick; the shared_ptr keeps it alive but its storage is stale.
    if (chunk.mIsEmptyClientChunk || chunk.mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
        return false;
    }

    auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    auto subBase   = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!levelBase || !subBase || levelBase->getId() != MinecraftPacketIds::FullChunkData
        || subBase->getId() != MinecraftPacketIds::SubChunkPacket) {
        return false;
    }

    auto& level           = static_cast<LevelChunkPacket&>(*levelBase);
    level.mPos            = pos;
    level.mDimensionId    = job.dimensionId;
    level.mCacheEnabled   = false;
    level.mSubChunksCount = 0;
    [](auto& pkt) {
        if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
            pkt.mClientNeedsToRequestSubchunks = true;
        }
    }(level);
    level.mClientRequestSubChunkLimit = -1;
    level.mCacheMetadata->clear();

    BinaryStream     levelPayload;
    VarIntDataOutput levelOutput(levelPayload);
    chunk.serializeBiomes(levelOutput);
    if (!chunk.serializeBorderBlocks(levelOutput)) levelOutput.writeByte(0);
    level.mSerializedChunk = std::move(levelPayload.mBuffer);

    auto const& subChunks         = *chunk.mSubChunks;
    auto&       subChunkPacket    = static_cast<SubChunkPacket&>(*subBase);
    subChunkPacket.mCacheEnabled  = false;
    subChunkPacket.mDimensionType = job.dimensionId;
    subChunkPacket.mCenterPos     = SubChunkPos{pos.x, job.minimumSubChunkY, pos.z};
    subChunkPacket.mSubChunkData->clear();
    subChunkPacket.mSubChunkData->reserve(subChunks.size());

    for (auto const& subChunk : subChunks) {
        if (subChunk.isPlaceHolderSubChunk()) continue;
        if (subChunk.mSubChunkState != SubChunk::SubChunkState::Normal
            && subChunk.mSubChunkState != SubChunk::SubChunkState::RequestFinished
            && subChunk.mSubChunkState != SubChunk::SubChunkState::ProcessedSubChunk) {
            continue;
        }

        int const actualAbsoluteY = static_cast<int>(static_cast<schar>(subChunk.mAbsoluteIndex));
        int const relativeY       = actualAbsoluteY - job.minimumSubChunkY;
        if (relativeY < std::numeric_limits<schar>::min() || relativeY > std::numeric_limits<schar>::max()) continue;

        BinaryStream   serializedSubChunk;
        constexpr bool optionalBlobId =
            !std::is_integral_v<std::remove_cvref_t<decltype(SubChunkPacket::SubChunkPacketData::mBlobId)>>;
        bool const allAir = !optionalBlobId && subChunk.isUniform(air);
        if (!allAir) {
            VarIntDataOutput subChunkOutput(serializedSubChunk);
            subChunk.serialize(subChunkOutput, false);
        }
        VarIntDataOutput blockActorOutput(serializedSubChunk);
        chunk.serializeBlockEntitiesForSubChunk(
            blockActorOutput,
            SubChunkPos{pos.x, actualAbsoluteY, pos.z},
            saveContext
        );

        SubChunkPacket::SubChunkPosOffset offset{};
        offset.mY         = static_cast<schar>(relativeY);
        auto const result = allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                   : SubChunkPacket::SubChunkRequestResult::Success;
        subChunkPacket.mSubChunkData->emplace_back(offset, result);
        auto& data               = subChunkPacket.mSubChunkData->back();
        data.mSerializedSubChunk = std::move(serializedSubChunk.mBuffer);
        [](auto& d) {
            if constexpr (!std::is_integral_v<std::remove_cvref_t<decltype(d.mBlobId)>>) {
                d.mBlobId = std::nullopt;
            } else {
                d.mBlobId = 0;
            }
        }(data);
        chunk.populateHeightMapDataForSubChunkPacket(static_cast<short>(actualAbsoluteY), data);
    }

    BinaryStream levelStream;
    level.write(levelStream);
    levelChunkPayload = std::move(levelStream.mBuffer);

    subChunkPayload.clear();
    if (!subChunkPacket.mSubChunkData->empty()) {
        BinaryStream subChunkStream;
        subChunkPacket.write(subChunkStream);
        subChunkPayload = std::move(subChunkStream.mBuffer);
    }
    return true;
}

void Recorder::resolveDeferredCompletedChunks(
    std::vector<PlaybackSerializedGamePacket>& pending,
    std::vector<DeferredCompletedChunk>&       deferred
) {
    struct Result {
        std::string levelChunk;
        std::string subChunk;
        bool        ok{};
    };
    std::vector<Result> results(deferred.size());

    // Block reads tolerate concurrent workers because SubChunk::_setBlock retires replaced storage through a delayed
    // free queue; the block actor list only changes on the main thread, which waits here like in a chunk snapshot.
    auto air = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    if (air) {
        std::atomic<size_t> nextJob{0};
        auto                serializeJobs = [&deferred, &results, &nextJob, air]() {
            auto saveContext = SaveContextFactory::createNetworkSaveContext();
            if (!saveContext) return;
            for (size_t index = nextJob.fetch_add(1, std::memory_order_relaxed); index < deferred.size();
                 index        = nextJob.fetch_add(1, std::memory_order_relaxed)) {
                auto const& job    = deferred[index];
                auto&       result = results[index];
                try {
                    result.ok =
                        serializeDeferredCompletedChunk(job, *air, *saveContext, result.levelChunk, result.subChunk);
                } catch (std::exception const& exception) {
                    detail::getRecorderLogger()
                        .warn("Unable to capture completed chunk ({}, {}): {}", job.pos.x, job.pos.z, exception.what());
                } catch (...) {
                    detail::getRecorderLogger().warn("Unable to capture completed chunk ({}, {})", job.pos.x, job.pos.z);
                }
            }
        };

        runParallel(deferred.size() - 1, serializeJobs);
    }

    // Expand each reserved slot in place, deduplicating the way recordGamePacket would have when the column completed.
    std::vector<PlaybackSerializedGamePacket> expanded;
    expanded.reserve(pending.size() + deferred.size());
    uint64_t levelChunkCount = 0;
    uint64_t subChunkCount   = 0;
    auto     append          = [&expanded](int32_t packetId, std::string&& payload) {
        for (auto const& [existingId, existingPayload] : expanded) {
            if (existingId == packetId && existingPayload == payload) return false;
        }
        expanded.push_back({packetId, std::move(payload)});
        return true;
    };

    size_t nextDeferred = 0;
    for (auto& packet : pending) {
        if (packet.mPacketId != DeferredChunkPacketId) {
            // A native chunk packet recorded after a reserved slot was only deduplicated against the empty placeholder.
            bool const chunkPacket = packet.mPacketId == static_cast<int32_t>(MinecraftPacketIds::FullChunkData)
                                  || packet.mPacketId == static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket);
            if (chunkPacket && nextDeferred > 0) {
                append(packet.mPacketId, std::move(packet.mPayload));
            } else {
                expanded.push_back(std::move(packet));
            }
            continue;
        }
        if (nextDeferred >= results.size()) continue;
        auto& result = results[nextDeferred++];
        if (!result.ok) continue;
        if (append(static_cast<int32_t>(MinecraftPacketIds::FullChunkData), std::move(result.levelChunk))) {
            ++levelChunkCount;
        }
        if (!result.subChunk.empty()
            && append(static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket), std::move(result.subChunk))) {
            ++subChunkCount;
        }
    }
    pending = std::move(expanded);

    std::scoped_lock lock(mPendingGamePacketsMutex);
    mRecordedGamePacketCounts[static_cast<int32_t>(MinecraftPacketIds::FullChunkData)]  += levelChunkCount;
    mRecordedGamePacketCounts[static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket)] += subChunkCount;
}

void Recorder::recordLevelChunkPacket(LevelChunkPacket const& packet, std::string_view payload) {
    auto const state = mState.load(std::memory_order_acquire);
    if (state != State::Recording && state != State::Closing) return;

    auto const& pos         = *packet.mPos;
    auto const  dimensionId = game::compat::dimensionIdValue(*packet.mDimensionId);
    markSnapshotColumnDirty(pos);
    bool const requestMode = [](auto const& pkt) {
        if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
            return static_cast<bool>(pkt.mClientNeedsToRequestSubchunks);
        } else {
            return pkt.mClientRequestSubChunkLimit->has_value();
        }
    }(packet);
    bool const cacheEnabled = static_cast<bool>(packet.mCacheEnabled);
    if (requestMode && !cacheEnabled) {
        {
            std::scoped_lock lock(mPendingPortableChunksMutex);
            auto const       byDimension = mPendingPortableChunks.find(dimensionId);
            if (byDimension != mPendingPortableChunks.end()) {
                byDimension->second.erase(pos);
                if (byDimension->second.empty()) mPendingPortableChunks.erase(byDimension);
            }
        }
        recordGamePacket(packet, payload);
        return;
    }

    std::scoped_lock lock(mPendingPortableChunksMutex);
    mPendingPortableChunks[dimensionId].emplace(pos);
}

void Recorder::markSnapshotColumnDirty(ChunkPos const& pos) {
    std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
    mSnapshotDirtyColumns.insert(pos);
}

void Recorder::markSnapshotColumnsDirty(Packet const& packet) {
    auto mark = [this](BlockPos const& pos) { markSnapshotColumnDirty(ChunkPos{pos}); };

    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock:
        mark(*static_cast<UpdateBlockPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateBlockSynced:
        mark(*static_cast<UpdateBlockSyncedPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& changed = *static_cast<UpdateSubChunkBlocksPacket const&>(packet).mBlocksChanged;
        mark(*static_cast<UpdateSubChunkBlocksPacket const&>(packet).mSubChunkBlockPosition);
        for (auto const* blocks : {&*changed.mStandards, &*changed.mExtras}) {
            for (auto const& info : *blocks) mark(*info.mPos);
        }
        break;
    }
    case MinecraftPacketIds::BlockActorData:
        mark(*static_cast<BlockActorDataPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::TileEvent:
        mark(*static_cast<BlockEventPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::FullChunkData:
        markSnapshotColumnDirty(*static_cast<LevelChunkPacket const&>(packet).mPos);
        break;
    case MinecraftPacketIds::SubChunkPacket: {
        auto const& subChunkPacket = static_cast<SubChunkPacket const&>(packet);
        auto const& center         = *subChunkPacket.mCenterPos;
        for (auto const& entry : *subChunkPacket.mSubChunkData) {
            auto const& offset = *entry.mSubChunkPosOffset;
            markSnapshotColumnDirty(
                ChunkPos{center.x + static_cast<int>(offset.mX), center.z + static_cast<int>(offset.mZ)}
            );
        }
        break;
    }
    default:
        break;
    }
}

void Recorder::resetSnapshotColumnCache() {
    mSnapshotColumnCache.clear();
    mSnapshotColumnCacheDimension.reset();
    mSnapshotCarriedDirtyColumns.clear();
    std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
    mSnapshotDirtyColumns.clear();
}

void Recorder::recordGamePacket(Packet const& packet, std::string_view payload) {
    auto const packetId = packet.getId();
    if (mState.load(std::memory_order_acquire) != State::Idle) markSnapshotColumnsDirty(packet);
    auto const semantics = describePacketLifecycle(packetId);
    switch (semantics.lifecycle) {
    case PacketLifecycle::Ignore:
        return;
    case PacketLifecycle::PreWorldHandshake:
    case PacketLifecycle::SnapshotLatest:
    case PacketLifecycle::SnapshotSequence:
        recordConfigurationPacket(packet, semantics, payload);
        return;
    case PacketLifecycle::Timeline:
        break;
    }

    auto const state             = mState.load(std::memory_order_acquire);
    auto const recordingTimeline = state == State::Recording || state == State::Closing;
    if (!recordingTimeline) return;

    try {
        auto hasNullEntityData = [](auto const& pkt) {
            if constexpr (requires { pkt.mEntityData; }) {
                return pkt.mEntityData == nullptr;
            } else {
                return false;
            }
        };
        if (packetId == MinecraftPacketIds::AddActor
            && hasNullEntityData(static_cast<AddActorPacket const&>(packet))) {
            return;
        }
        if (packetId == MinecraftPacketIds::AddItemActor
            && hasNullEntityData(static_cast<AddItemActorPacket const&>(packet))) {
            return;
        }
        if (packetId == MinecraftPacketIds::FullChunkData
            && static_cast<bool>(static_cast<LevelChunkPacket const&>(packet).mCacheEnabled)) {
            return;
        }
        BinaryStream stream;
        if (packetId == MinecraftPacketIds::SubChunkPacket) {
            auto const& subChunkPacket = static_cast<SubChunkPacket const&>(packet);
            if (static_cast<bool>(subChunkPacket.mCacheEnabled)) return;
            auto const& entries = *subChunkPacket.mSubChunkData;
            if (entries.empty()) return;

            // Copying the packet duplicates every serialized subchunk, so only filter when something must go.
            bool const allSuccessful = std::all_of(entries.begin(), entries.end(), [](auto const& entry) {
                return isSuccessfulSubChunkResult(
                    static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult)
                );
            });
            if (allSuccessful) {
                packet.write(stream);
            } else {
                auto filteredPacket = subChunkPacket;

                std::vector<SubChunkPacket::SubChunkPacketData> successfulEntries;
                successfulEntries.reserve(entries.size());
                for (auto const& entry : entries) {
                    if (isSuccessfulSubChunkResult(
                            static_cast<SubChunkPacket::SubChunkRequestResult const&>(entry.mResult)
                        )) {
                        successfulEntries.emplace_back(entry);
                    }
                }
                if (successfulEntries.empty()) return;
                *filteredPacket.mSubChunkData = std::move(successfulEntries);
                filteredPacket.write(stream);
            }
        } else if (payload.empty()) {
            packet.write(stream);
        } else {
            stream.mBuffer.assign(payload);
        }

        if (packetId == MinecraftPacketIds::ChangeDimension) {
            auto const& change = static_cast<ChangeDimensionPacket const&>(packet);
            mDimensionTransitionTargetId.store(
                game::compat::dimensionIdValue(*change.mDimensionId),
                std::memory_order_release
            );
            mDimensionTransitionPending.store(true, std::memory_order_release);
        }

        auto  clientInstance = ll::service::getClientInstance();
        auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;

        if (packetCarriesBlockNetworkIds(packetId)) {
            auto level = ll::service::getMultiPlayerLevel();
            if (level && !level->blockNetworkIdsAreHashes()) {
                auto                 portablePacket = MinecraftPackets::createPacket(packetId);
                ReadOnlyBinaryStream input(stream.mBuffer, false);
                if (!portablePacket || !portablePacket->read(input) || !input.ensureReadCompleted()) {
                    detail::getRecorderLogger().warn(
                        "Unable to decode {} for block network ID normalization",
                        packet.getName()
                    );
                } else if (makeBlockNetworkIdsPortable(*portablePacket, level->getBlockPalette())) {
                    BinaryStream portableStream;
                    portablePacket->write(portableStream);
                    stream.mBuffer = std::move(portableStream.mBuffer);
                }
            }
        }

        if (localPlayer && mRecordedLocalPlayerId && mRecordedLocalPlayerRuntimeId && mRecordedLocalPlayerUuid
            && packetMayReferenceRecordedPlayer(packetId)
            && referencesRecordedPlayer(
                packet,
                localPlayer->getOrCreateUniqueID(),
                localPlayer->getRuntimeID(),
                localPlayer->getUuid()
            )) {
            auto                 remappedPacket = MinecraftPackets::createPacket(packetId);
            ReadOnlyBinaryStream input(stream.mBuffer, false);
            bool                 readOk = false;
            if (remappedPacket) readOk = static_cast<bool>(remappedPacket->read(input));
            bool const completed = static_cast<bool>(input.ensureReadCompleted());
            if (!remappedPacket || !readOk || !completed) {
                detail::getRecorderLogger().warn(
                    "Unable to decode {} for recorded-player ID remapping",
                    packet.getName()
                );
            } else {
                if (detail::remapRecordedPlayerReferences(
                        *remappedPacket,
                        localPlayer->getOrCreateUniqueID(),
                        localPlayer->getRuntimeID(),
                        localPlayer->getUuid(),
                        *mRecordedLocalPlayerId,
                        *mRecordedLocalPlayerRuntimeId,
                        *mRecordedLocalPlayerUuid
                    )) {
                    BinaryStream remappedStream;
                    remappedPacket->write(remappedStream);
                    stream.mBuffer = std::move(remappedStream.mBuffer);
                }
            }
        }

        std::scoped_lock lock(mPendingGamePacketsMutex);
        mPendingGamePackets.push_back({static_cast<int32_t>(packetId), std::move(stream.mBuffer)});
        auto& recordedCount = mRecordedGamePacketCounts[static_cast<int32_t>(packetId)];
        ++recordedCount;
    } catch (std::exception const& exception) {
        detail::getRecorderLogger().error(
            "Unable to serialize incoming game packet {}: {}",
            packet.getName(),
            exception.what()
        );
    } catch (...) {
        detail::getRecorderLogger().error("Unable to serialize incoming game packet {}", packet.getName());
    }
}

} // namespace playback::record
