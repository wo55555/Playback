#include "RecorderInternal.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/LocalPlayerRemap.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PacketCodec.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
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
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace playback::record {
using namespace playback::packet;

namespace {

#define PB_ASSERT_PACKET_ID(name)                                                                                      \
    static_assert(                                                                                                     \
        playback::core::protocol::PacketIds::name == static_cast<uint16_t>(MinecraftPacketIds::name),                  \
        "PacketIds::" #name " drifted from MinecraftPacketIds::" #name                                                 \
    )

PB_ASSERT_PACKET_ID(Disconnect);
PB_ASSERT_PACKET_ID(ResourcePacksInfo);
PB_ASSERT_PACKET_ID(ResourcePackStack);
PB_ASSERT_PACKET_ID(SetTime);
PB_ASSERT_PACKET_ID(StartGame);
PB_ASSERT_PACKET_ID(AddPlayer);
PB_ASSERT_PACKET_ID(AddActor);
PB_ASSERT_PACKET_ID(RemoveActor);
PB_ASSERT_PACKET_ID(AddItemActor);
PB_ASSERT_PACKET_ID(ServerPlayerPostMovePosition);
PB_ASSERT_PACKET_ID(TakeItemActor);
PB_ASSERT_PACKET_ID(MoveAbsoluteActor);
PB_ASSERT_PACKET_ID(MovePlayer);
PB_ASSERT_PACKET_ID(UpdateBlock);
PB_ASSERT_PACKET_ID(LevelSoundEventV1Deprecated);
PB_ASSERT_PACKET_ID(LevelEvent);
PB_ASSERT_PACKET_ID(TileEvent);
PB_ASSERT_PACKET_ID(ActorEvent);
PB_ASSERT_PACKET_ID(UpdateAttributes);
PB_ASSERT_PACKET_ID(PlayerEquipment);
PB_ASSERT_PACKET_ID(MobArmorEquipment);
PB_ASSERT_PACKET_ID(HurtArmor);
PB_ASSERT_PACKET_ID(SetActorData);
PB_ASSERT_PACKET_ID(SetActorMotion);
PB_ASSERT_PACKET_ID(SetActorLink);
PB_ASSERT_PACKET_ID(Respawn);
PB_ASSERT_PACKET_ID(ContainerOpen);
PB_ASSERT_PACKET_ID(ContainerClose);
PB_ASSERT_PACKET_ID(CraftingData);
PB_ASSERT_PACKET_ID(BlockActorData);
PB_ASSERT_PACKET_ID(FullChunkData);
PB_ASSERT_PACKET_ID(ChangeDimension);
PB_ASSERT_PACKET_ID(SetPlayerGameType);
PB_ASSERT_PACKET_ID(PlayerList);
PB_ASSERT_PACKET_ID(MapData);
PB_ASSERT_PACKET_ID(ChunkRadiusUpdated);
PB_ASSERT_PACKET_ID(GameRulesChanged);
PB_ASSERT_PACKET_ID(ShowCredits);
PB_ASSERT_PACKET_ID(AvailableCommands);
PB_ASSERT_PACKET_ID(UpdateTrade);
PB_ASSERT_PACKET_ID(UpdateEquip);
PB_ASSERT_PACKET_ID(Transfer);
PB_ASSERT_PACKET_ID(PlaySound);
PB_ASSERT_PACKET_ID(StopSound);
PB_ASSERT_PACKET_ID(ShowStoreOffer);
PB_ASSERT_PACKET_ID(PlayerSkin);
PB_ASSERT_PACKET_ID(ShowModalForm);
PB_ASSERT_PACKET_ID(ServerSettingsResponse);
PB_ASSERT_PACKET_ID(ShowProfile);
PB_ASSERT_PACKET_ID(SetDefaultGameType);
PB_ASSERT_PACKET_ID(RemoveObjective);
PB_ASSERT_PACKET_ID(SetDisplayObjective);
PB_ASSERT_PACKET_ID(UpdateBlockSynced);
PB_ASSERT_PACKET_ID(MoveDeltaActor);
PB_ASSERT_PACKET_ID(UpdateSoftEnum);
PB_ASSERT_PACKET_ID(SpawnParticleEffect);
PB_ASSERT_PACKET_ID(AvailableActorIDList);
PB_ASSERT_PACKET_ID(LevelSoundEventV2Deprecated);
PB_ASSERT_PACKET_ID(NetworkChunkPublisherUpdate);
PB_ASSERT_PACKET_ID(BiomeDefinitionList);
PB_ASSERT_PACKET_ID(LevelSoundEvent);
PB_ASSERT_PACKET_ID(LevelEventGeneric);
PB_ASSERT_PACKET_ID(OnScreenTextureAnimation);
PB_ASSERT_PACKET_ID(CreativeContent);
PB_ASSERT_PACKET_ID(PlayerArmorDamage);
PB_ASSERT_PACKET_ID(CodeBuilderPacket);
PB_ASSERT_PACKET_ID(UpdatePlayerGameType);
PB_ASSERT_PACKET_ID(MotionPredictionHints);
PB_ASSERT_PACKET_ID(CameraShake);
PB_ASSERT_PACKET_ID(CorrectPlayerMovePredictionPacket);
PB_ASSERT_PACKET_ID(ItemRegistryPacket);
PB_ASSERT_PACKET_ID(SyncActorProperty);
PB_ASSERT_PACKET_ID(NpcDialoguePacket);
PB_ASSERT_PACKET_ID(UpdateSubChunkBlocks);
PB_ASSERT_PACKET_ID(SubChunkPacket);
PB_ASSERT_PACKET_ID(SubChunkRequestPacket);
PB_ASSERT_PACKET_ID(DimensionDataPacket);
PB_ASSERT_PACKET_ID(ToastRequest);
PB_ASSERT_PACKET_ID(FeatureRegistryPacket);
PB_ASSERT_PACKET_ID(RequestNetworkSettings);
PB_ASSERT_PACKET_ID(PlayerClientInputPermissions);
PB_ASSERT_PACKET_ID(CameraPresets);
PB_ASSERT_PACKET_ID(CameraInstruction);
PB_ASSERT_PACKET_ID(CompressedBiomeDefinitionListDeprecated);
PB_ASSERT_PACKET_ID(TrimData);
PB_ASSERT_PACKET_ID(OpenSign);
PB_ASSERT_PACKET_ID(ClientboundCloseScreen);
PB_ASSERT_PACKET_ID(CameraAimAssist);
PB_ASSERT_PACKET_ID(CameraAimAssistPresets);
PB_ASSERT_PACKET_ID(ClientCameraAimAssist);
PB_ASSERT_PACKET_ID(PlayerVideoCapturePacket);
PB_ASSERT_PACKET_ID(ClientboundControlSchemeSetPacket);
PB_ASSERT_PACKET_ID(ClientboundDataDrivenUIShowScreen);
PB_ASSERT_PACKET_ID(ClientboundDataDrivenUICloseScreen);
PB_ASSERT_PACKET_ID(VoxelShapesPacket);
PB_ASSERT_PACKET_ID(CameraSpline);
PB_ASSERT_PACKET_ID(CameraAimAssistActorPriority);

static_assert(
    playback::core::protocol::PacketIds::CustomRuntimePacket
        == static_cast<uint16_t>(MinecraftPacketIds::LeviLaminaRuntimePacket),
    "PacketIds::CustomRuntimePacket drifted from the loader runtime packet id"
);

#undef PB_ASSERT_PACKET_ID

bool isSuccessfulSubChunkResult(SubChunkPacket::SubChunkRequestResult result) {
    return result == SubChunkPacket::SubChunkRequestResult::Success
        || result == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;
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

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    return game::compat::itemFromDescriptor(descriptor, palette);
}

void saveItemNbt(ItemStack const& item, SaveContext const& saveContext, bool& outWasNonEmpty, std::string& outNbt) {
    outNbt.clear();
    if (item.isNull() || !static_cast<bool>(item)) {
        outWasNonEmpty = false;
        return;
    }
    auto tag = item.save(saveContext);
    if (!tag) {
        outWasNonEmpty = false;
        return;
    }
    outNbt         = tag->toBinaryNbt(true);
    outWasNonEmpty = !outNbt.empty();
}

void appendPersistentBlockUpdates(
    Packet const&                                          packet,
    BlockPalette const&                                    palette,
    std::vector<core::format::PersistentBlockUpdateEntry>& entries
) {
    auto appendBlock = [&](BlockPos const& pos, uint32_t layer, uint runtimeId) {
        auto const& block    = palette.getBlock(runtimeId);
        auto        blockNbt = block.mSerializationId->toBinaryNbt(true);
        if (blockNbt.empty()) return;
        core::format::PersistentBlockUpdateEntry entry;
        entry.x        = pos.x;
        entry.y        = pos.y;
        entry.z        = pos.z;
        entry.layer    = layer;
        entry.blockNbt = std::move(blockNbt);
        entries.push_back(std::move(entry));
    };

    switch (packet.getId()) {
    case MinecraftPacketIds::UpdateBlock: {
        auto const& update = static_cast<UpdateBlockPacket const&>(packet);
        appendBlock(*update.mPos, static_cast<uint32_t>(update.mLayer), static_cast<uint>(update.mRuntimeId));
        break;
    }
    case MinecraftPacketIds::UpdateBlockSynced: {
        auto const& update = static_cast<UpdateBlockSyncedPacket const&>(packet);
        appendBlock(*update.mPos, static_cast<uint32_t>(update.mLayer), static_cast<uint>(update.mRuntimeId));
        break;
    }
    case MinecraftPacketIds::UpdateSubChunkBlocks: {
        auto const& changed = *static_cast<UpdateSubChunkBlocksPacket const&>(packet).mBlocksChanged;
        for (auto const& info : *changed.mStandards) {
            appendBlock(*info.mPos, 0u, static_cast<uint>(info.mRuntimeId));
        }
        for (auto const& info : *changed.mExtras) {
            appendBlock(*info.mPos, 1u, static_cast<uint>(info.mRuntimeId));
        }
        break;
    }
    default:
        break;
    }
}

void appendPersistentItemUpdates(
    Packet const&                                         packet,
    Level&                                                level,
    Player const*                                         localPlayer,
    std::optional<ActorUniqueID> const&                   recordedLocalId,
    std::optional<ActorRuntimeID> const&                  recordedLocalRuntimeId,
    std::vector<core::format::PersistentItemUpdateEntry>& entries
) {
    auto const packetId = packet.getId();
    if (packetId != MinecraftPacketIds::PlayerEquipment && packetId != MinecraftPacketIds::MobArmorEquipment) {
        return;
    }

    auto saveContext = SaveContextFactory::createCloneSaveContext();
    if (!saveContext) return;

    auto resolveIdentity = [&](ActorRuntimeID runtimeId, int64_t& outUniqueId, uint64_t& outRuntimeId) {
        auto const* actor = level.getRuntimeEntity(runtimeId, false);
        bool const  isLocalPlayer =
            (localPlayer && (actor == localPlayer || runtimeId.rawID == localPlayer->getRuntimeID().rawID))
            || (recordedLocalRuntimeId && runtimeId.rawID == recordedLocalRuntimeId->rawID);
        if (isLocalPlayer) {
            outUniqueId  = recordedLocalId ? recordedLocalId->rawID : RecordedPlayerUniqueIdValue;
            outRuntimeId = recordedLocalRuntimeId ? recordedLocalRuntimeId->rawID : RecordedPlayerRuntimeIdValue;
        } else {
            outUniqueId  = actor ? actor->getOrCreateUniqueID().rawID : 0;
            outRuntimeId = runtimeId.rawID;
        }
        return isLocalPlayer;
    };

    auto emitEntry =
        [&](int64_t uniqueId, uint64_t runtimeId, core::format::PersistentItemSlotKind slot, ItemStack const& item) {
            core::format::PersistentItemUpdateEntry entry;
            entry.actorUniqueId  = uniqueId;
            entry.actorRuntimeId = runtimeId;
            entry.slot           = slot;
            saveItemNbt(item, *saveContext, entry.wasNonEmpty, entry.itemNbt);
            entries.push_back(std::move(entry));
        };

    if (packetId == MinecraftPacketIds::PlayerEquipment) {
        auto const&                          equipment = static_cast<MobEquipmentPacket const&>(packet);
        core::format::PersistentItemSlotKind slotKind;
        if (equipment.mContainerId == ContainerID::Inventory) {
            slotKind = core::format::PersistentItemSlotKind::MainHand;
        } else if (equipment.mContainerId == ContainerID::Offhand) {
            slotKind = core::format::PersistentItemSlotKind::Offhand;
        } else {
            return;
        }

        int64_t    uniqueId  = 0;
        uint64_t   runtimeId = 0;
        bool const isLocal   = resolveIdentity(*equipment.mRuntimeId, uniqueId, runtimeId);
        if (isLocal && localPlayer) {
            ItemStack const& item = slotKind == core::format::PersistentItemSlotKind::MainHand
                                      ? localPlayer->getCarriedItem()
                                      : localPlayer->getOffhandSlot();
            emitEntry(uniqueId, runtimeId, slotKind, item);
        } else {
            ItemStack const item = itemFromDescriptor(*equipment.mItem, level.getBlockPalette());
            emitEntry(uniqueId, runtimeId, slotKind, item);
        }
        return;
    }

    auto const& armor     = static_cast<MobArmorEquipmentPacket const&>(packet);
    int64_t     uniqueId  = 0;
    uint64_t    runtimeId = 0;
    bool const  isLocal   = resolveIdentity(*armor.mRuntimeId, uniqueId, runtimeId);

    struct ArmorSlotMapping {
        core::format::PersistentItemSlotKind persistentSlot;
        SharedTypes::Legacy::EquipmentSlot   actorSlot;
        NetworkItemStackDescriptor const*    descriptor;
    };
    std::array<ArmorSlotMapping, 5> const slots{
        {
         {core::format::PersistentItemSlotKind::ArmorHead, SharedTypes::Legacy::EquipmentSlot::Head, &*armor.mHead},
         {core::format::PersistentItemSlotKind::ArmorChest,
             SharedTypes::Legacy::EquipmentSlot::Torso,
             &*armor.mTorso},
         {core::format::PersistentItemSlotKind::ArmorLegs, SharedTypes::Legacy::EquipmentSlot::Legs, &*armor.mLegs},
         {core::format::PersistentItemSlotKind::ArmorFeet, SharedTypes::Legacy::EquipmentSlot::Feet, &*armor.mFeet},
         {core::format::PersistentItemSlotKind::ArmorBody, SharedTypes::Legacy::EquipmentSlot::Body, &*armor.mBody},
         }
    };

    for (auto const& mapping : slots) {
        if (isLocal && localPlayer) {
            emitEntry(uniqueId, runtimeId, mapping.persistentSlot, localPlayer->getEquippedSlot(mapping.actorSlot));
        } else {
            ItemStack const item = itemFromDescriptor(*mapping.descriptor, level.getBlockPalette());
            emitEntry(uniqueId, runtimeId, mapping.persistentSlot, item);
        }
    }
}

} // namespace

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
    if (!isCapturingPackets()) return;

    auto  client      = playback::game::clientInstance();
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
    auto const packetId = static_cast<uint16_t>(MinecraftPacketIds::ItemRegistryPacket);
    bool       recorded = false;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        recorded = mConfigurationStore.contains(packetId);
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

        std::optional<uint16_t> supersedesId;
        if (semantics.supersedes) {
            supersedesId = static_cast<uint16_t>(*semantics.supersedes);
        }

        std::scoped_lock lock(mPendingGamePacketsMutex);

        if (semantics.startsConfigurationEpoch) {
            // The cached item table went with the epoch; a later synthetic one must not inherit its label.
            mItemRegistrySource         = ItemRegistrySource::None;
            mItemRegistryItems          = 0;
            mItemRegistryCustom         = 0;
            mItemRegistryComponentBased = 0;
        }

        mConfigurationStore.observe(
            static_cast<uint16_t>(packetType),
            std::move(stream.mBuffer),
            semantics.startsConfigurationEpoch,
            supersedesId,
            semantics.keepsSequence()
        );
    } catch (std::exception const& exception) {
        detail::getRecorderLogger()
            .error("Unable to serialize replay configuration packet {}: {}", packet.getName(), exception.what());
    } catch (...) {
        detail::getRecorderLogger().error("Unable to serialize replay configuration packet {}", packet.getName());
    }
}

void Recorder::recordCompletedChunk(ChunkPos const& pos, Dimension const& dimension) {
    if (!isActive() || isPaused()) return;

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
    // timeline slot is reserved here; flushDeferredTerrainBeforeTick serializes every column completed this tick in
    // parallel.
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        if (mStagingDimensionId.has_value() && dimensionId == *mStagingDimensionId) {
            mDimensionTransitionPackets.push_back({DeferredChunkPacketId, {}});
            mDimensionTransitionDeferred.push_back({pos, dimensionId, dimensionMinHeight / 16, std::move(chunk)});
        } else {
            mPendingGamePackets.push_back({DeferredChunkPacketId, {}});
            mDeferredCompletedChunks.push_back({pos, dimensionId, dimensionMinHeight / 16, std::move(chunk)});
        }
    }

    std::scoped_lock lock(mPendingPortableChunksMutex);
    auto const       byDimension = mPendingPortableChunks.find(dimensionId);
    if (byDimension == mPendingPortableChunks.end()) return;
    byDimension->second.erase(pos);
    if (byDimension->second.empty()) mPendingPortableChunks.erase(byDimension);
}

std::string Recorder::encodePersistentColumnFromPackets(
    ChunkPos const&         pos,
    int32_t                 dimensionId,
    int                     minimumSubChunkY,
    LevelChunkPacket const& levelPacket,
    SubChunkPacket const&   subChunkPacket
) {
    core::format::PersistentChunkColumn persistentCol;
    persistentCol.chunkX           = pos.x;
    persistentCol.chunkZ           = pos.z;
    persistentCol.dimensionId      = dimensionId;
    persistentCol.minimumSubChunkY = minimumSubChunkY;
    persistentCol.biomesAndBorders = *levelPacket.mSerializedChunk;

    auto const& subChunkData = *subChunkPacket.mSubChunkData;
    persistentCol.subChunks.reserve(subChunkData.size());
    for (auto const& data : subChunkData) {
        core::format::PersistentSubChunkData persistentSub;
        auto const&                          offset = *data.mSubChunkPosOffset;
        persistentSub.offsetX                       = static_cast<int8_t>(offset.mX);
        persistentSub.offsetY                       = static_cast<int8_t>(offset.mY);
        persistentSub.offsetZ                       = static_cast<int8_t>(offset.mZ);
        persistentSub.allAir = static_cast<SubChunkPacket::SubChunkRequestResult const&>(data.mResult)
                            == SubChunkPacket::SubChunkRequestResult::SuccessAllAir;

        [&](auto const& serializedSub) {
            if constexpr (requires { serializedSub.has_value(); }) {
                if (serializedSub.has_value()) persistentSub.serializedSubChunk = *serializedSub;
            } else {
                persistentSub.serializedSubChunk = serializedSub;
            }
        }(*data.mSerializedSubChunk);

        auto const& hm      = *data.mHeightMapData;
        auto const  rawType = static_cast<int>(hm.mHeightMapType);
        persistentSub.heightMapType =
            (rawType >= 0 && rawType <= 3) ? static_cast<int8_t>(rawType) : static_cast<int8_t>(0);
        if (persistentSub.heightMapType == 1) {
            [&](auto const& hmValue) {
                if constexpr (requires { hmValue.has_value(); }) {
                    if (hmValue.has_value()) {
                        persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(hmValue->data()), 256);
                    } else {
                        persistentSub.heightMapType = 0;
                    }
                } else {
                    persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(hmValue.data()), 256);
                }
            }(*hm.mSubchunkHeightMap);
        }
        persistentCol.subChunks.push_back(std::move(persistentSub));
    }

    return core::format::encodePersistentChunkColumn(persistentCol);
}

bool Recorder::serializeDeferredCompletedChunk(
    DeferredCompletedChunk const& job,
    Block const&                  air,
    SaveContext const&            saveContext,
    std::string&                  levelChunkPayload,
    std::string&                  subChunkPayload,
    std::string&                  persistentChunkPayload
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

    persistentChunkPayload =
        encodePersistentColumnFromPackets(pos, job.dimensionId, job.minimumSubChunkY, level, subChunkPacket);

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
        std::string persistentChunk;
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
                    result.ok = serializeDeferredCompletedChunk(
                        job,
                        *air,
                        *saveContext,
                        result.levelChunk,
                        result.subChunk,
                        result.persistentChunk
                    );
                } catch (std::exception const& exception) {
                    detail::getRecorderLogger()
                        .warn("Unable to capture completed chunk ({}, {}): {}", job.pos.x, job.pos.z, exception.what());
                } catch (...) {
                    detail::getRecorderLogger()
                        .warn("Unable to capture completed chunk ({}, {})", job.pos.x, job.pos.z);
                }
            }
        };

        runParallel(deferred.size() - 1, serializeJobs);
    }

    // Expand each reserved slot in place, deduplicating the way recordGamePacket would have when the column completed.
    std::vector<PlaybackSerializedGamePacket>    expanded;
    std::vector<std::pair<int32_t, std::string>> persistentChunks;
    expanded.reserve(pending.size() + deferred.size());
    persistentChunks.reserve(deferred.size());
    auto append = [&expanded](int32_t packetId, std::string&& payload) {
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
        auto const chunkDimId = game::compat::dimensionIdValue(deferred[nextDeferred].dimensionId);
        auto&      result     = results[nextDeferred++];
        if (!result.ok) continue;
        append(static_cast<int32_t>(MinecraftPacketIds::FullChunkData), std::move(result.levelChunk));
        if (!result.subChunk.empty()) {
            append(static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket), std::move(result.subChunk));
        }
        if (!result.persistentChunk.empty()) {
            persistentChunks.emplace_back(chunkDimId, std::move(result.persistentChunk));
        }
    }
    pending = std::move(expanded);

    std::scoped_lock lock(mPendingGamePacketsMutex);
    for (auto& [chunkDimId, chunk] : persistentChunks) {
        if (mStagingDimensionId.has_value() && chunkDimId == *mStagingDimensionId) {
            mDimensionTransitionPersistentChunks.push_back(std::move(chunk));
        } else {
            mPendingPersistentChunks.push_back(std::move(chunk));
        }
    }
}

void Recorder::recordLevelChunkPacket(LevelChunkPacket const& packet, std::string_view payload) {
    if (!isCapturingPackets()) return;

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
    {
        std::scoped_lock lock(mSnapshotDirtyColumnsMutex);
        mSnapshotDirtyColumns.clear();
    }
    std::scoped_lock pendingLock(mPendingGamePacketsMutex);
    mPendingPersistentChunks.clear();
    mPendingPersistentBlockUpdates.clear();
    mPendingPersistentBlockDimension.reset();
    mPendingPersistentItemUpdates.clear();
}

void Recorder::recordGamePacket(Packet const& packet, std::string_view payload) {
    auto const packetId = packet.getId();
    if (mBackendSessionActive.load(std::memory_order_acquire)) markSnapshotColumnsDirty(packet);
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

    if (!isCapturingPackets()) return;

    try {
        auto hasNullEntityData = [](auto const& pkt) {
            if constexpr (requires { pkt.mEntityData; }) {
                return pkt.mEntityData == nullptr;
            } else {
                return false;
            }
        };
        if (packetId == MinecraftPacketIds::AddActor && hasNullEntityData(static_cast<AddActorPacket const&>(packet))) {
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
            mEngine.notifyDimensionTransitionPending(game::compat::dimensionIdValue(*change.mDimensionId));
        }

        auto  clientInstance = playback::game::clientInstance();
        auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;

        std::vector<core::format::PersistentBlockUpdateEntry> persistentBlockEntries;
        std::optional<int32_t>                                persistentBlockDimension;
        std::vector<core::format::PersistentItemUpdateEntry>  persistentItemEntries;
        try {
            auto  level    = playback::game::clientLevel();
            auto* levelPtr = level ? &*level : (localPlayer ? &localPlayer->getLevel() : nullptr);
            if (levelPtr) {
                if (packetCarriesBlockNetworkIds(packetId)) {
                    appendPersistentBlockUpdates(packet, levelPtr->getBlockPalette(), persistentBlockEntries);
                    if (!persistentBlockEntries.empty()) {
                        if (localPlayer) {
                            persistentBlockDimension = game::compat::dimensionIdValue(localPlayer->getDimensionId());
                        } else if (mRecordingDimension) {
                            persistentBlockDimension = game::compat::dimensionIdValue(*mRecordingDimension);
                        } else {
                            persistentBlockDimension = 0;
                        }
                    }
                } else if (packetId == MinecraftPacketIds::PlayerEquipment
                           || packetId == MinecraftPacketIds::MobArmorEquipment) {
                    appendPersistentItemUpdates(
                        packet,
                        *levelPtr,
                        localPlayer,
                        mRecordedLocalPlayerId,
                        mRecordedLocalPlayerRuntimeId,
                        persistentItemEntries
                    );
                }
            }
        } catch (std::exception const& exception) {
            detail::getRecorderLogger()
                .warn("Unable to capture persistent update for {}: {}", packet.getName(), exception.what());
            persistentBlockEntries.clear();
            persistentItemEntries.clear();
        } catch (...) {
            detail::getRecorderLogger().warn("Unable to capture persistent update for {}", packet.getName());
            persistentBlockEntries.clear();
            persistentItemEntries.clear();
        }

        if (packetCarriesBlockNetworkIds(packetId)) {
            auto level = playback::game::clientLevel();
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

        auto const                        rawPacketId = static_cast<uint16_t>(packetId);
        ports::LocalPlayerRemapSpec const spec        = buildLiveLocalRemapSpec(localPlayer);
        std::optional<uint32_t>           mode;
        if constexpr (requires { packet.getSerializationMode(); }) {
            mode = static_cast<uint32_t>(packet.getSerializationMode());
        }

        std::scoped_lock       lock(mPendingGamePacketsMutex);
        std::optional<int32_t> stagedDimForPacket;
        if (mStagingDimensionId.has_value()) {
            auto const packetDimension = ports::packetCodec().extractPacketDimension(rawPacketId, stream.mBuffer);
            if (!packetDimension.has_value() || *packetDimension == *mStagingDimensionId) {
                stagedDimForPacket = *mStagingDimensionId;
            }
        }

        auto const decision =
            mDeferredSensitivePackets
                .processIncoming(rawPacketId, stream.mBuffer, mode, spec, ports::packetCodec(), stagedDimForPacket);
        if (decision == core::recording::SensitivePacketDecision::Deferred) {
            return;
        }
        if (decision == core::recording::SensitivePacketDecision::Drop) {
            detail::getRecorderLogger().warn(
                "Dropping incoming game packet {} because local player remap failed or deferred queue overflowed",
                packet.getName()
            );
            return;
        }

        if (stagedDimForPacket.has_value()) {
            mDimensionTransitionPackets.push_back({static_cast<int32_t>(packetId), std::move(stream.mBuffer)});
            if (!persistentBlockEntries.empty()) {
                int32_t const stagedBlockDim = *stagedDimForPacket;
                if (mDimensionTransitionPersistentBlockDimension
                    && *mDimensionTransitionPersistentBlockDimension != stagedBlockDim) {
                    mDimensionTransitionPersistentBlockUpdates.clear();
                }
                mDimensionTransitionPersistentBlockDimension = stagedBlockDim;
                for (auto& entry : persistentBlockEntries) {
                    mDimensionTransitionPersistentBlockUpdates.push_back(std::move(entry));
                }
            }
            for (auto& entry : persistentItemEntries) {
                mDimensionTransitionPersistentItemUpdates.push_back(std::move(entry));
            }
            return;
        }

        mPendingGamePackets.push_back({static_cast<int32_t>(packetId), std::move(stream.mBuffer)});
        if (!persistentBlockEntries.empty() && persistentBlockDimension) {
            if (mPendingPersistentBlockDimension && *mPendingPersistentBlockDimension != *persistentBlockDimension) {
                mPendingPersistentBlockUpdates.clear();
            }
            mPendingPersistentBlockDimension = *persistentBlockDimension;
            for (auto& entry : persistentBlockEntries) {
                mPendingPersistentBlockUpdates.push_back(std::move(entry));
            }
        }
        for (auto& entry : persistentItemEntries) {
            mPendingPersistentItemUpdates.push_back(std::move(entry));
        }
    } catch (std::exception const& exception) {
        detail::getRecorderLogger()
            .error("Unable to serialize incoming game packet {}: {}", packet.getName(), exception.what());
    } catch (...) {
        detail::getRecorderLogger().error("Unable to serialize incoming game packet {}", packet.getName());
    }
}

ports::LocalPlayerRemapSpec Recorder::buildLiveLocalRemapSpec(LocalPlayer const* localPlayer) const noexcept {
    ports::LocalPlayerRemapSpec spec;
    if (localPlayer && mRecordedLocalPlayerId && mRecordedLocalPlayerRuntimeId && mRecordedLocalPlayerUuid) {
        spec.sourceUniqueId  = localPlayer->getOrCreateUniqueID().rawID;
        spec.sourceRuntimeId = localPlayer->getRuntimeID().rawID;
        spec.sourceUuid      = std::bit_cast<std::array<uint8_t, 16>>(localPlayer->getUuid());
        spec.targetUniqueId  = mRecordedLocalPlayerId->rawID;
        spec.targetRuntimeId = mRecordedLocalPlayerRuntimeId->rawID;
        spec.targetUuid      = std::bit_cast<std::array<uint8_t, 16>>(*mRecordedLocalPlayerUuid);
    }
    return spec;
}

void Recorder::clearDimensionTransitionStagingLocked() {
    mDimensionTransitionPackets.clear();
    mDimensionTransitionDeferred.clear();
    mDimensionTransitionPersistentChunks.clear();
    mDimensionTransitionPersistentBlockUpdates.clear();
    mDimensionTransitionPersistentBlockDimension.reset();
    mDimensionTransitionPersistentItemUpdates.clear();
}

void Recorder::beginDimensionTransitionStaging(int32_t targetDimensionId) {
    std::scoped_lock lock(mPendingGamePacketsMutex);
    if (mStagingDimensionId && *mStagingDimensionId != targetDimensionId) {
        clearDimensionTransitionStagingLocked();
        (void)mDeferredSensitivePackets.discardStagedDimension(*mStagingDimensionId);
    }
    mStagingDimensionId = targetDimensionId;
}

void Recorder::abortDimensionTransitionStaging() {
    std::scoped_lock lock(mPendingGamePacketsMutex);
    clearDimensionTransitionStagingLocked();
    (void)mDeferredSensitivePackets.discardStagedDimension();
    mStagingDimensionId.reset();
}

void Recorder::partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) {
    (void)oldDimensionId;

    // Destination chunks can arrive on the same tick as ChangeDimension; hold them for the new dimension instead
    // of flushing them into the old chunk or dropping them with a superseded dimension.
    std::scoped_lock lock(mPendingGamePacketsMutex);
    if (mStagingDimensionId && *mStagingDimensionId != newDimensionId) {
        clearDimensionTransitionStagingLocked();
        (void)mDeferredSensitivePackets.discardStagedDimension(*mStagingDimensionId);
    }
    mStagingDimensionId = newDimensionId;

    std::vector<PlaybackSerializedGamePacket> newDimensionPackets;
    std::vector<DeferredCompletedChunk>       newDimensionDeferred;
    std::vector<PlaybackSerializedGamePacket> oldDimensionPackets;
    std::vector<DeferredCompletedChunk>       oldDimensionDeferred;
    if (keepOldPackets) {
        oldDimensionPackets.reserve(mPendingGamePackets.size());
    }
    size_t deferredIndex             = 0;
    bool   seenTargetChangeDimension = false;
    for (auto& pending : mPendingGamePackets) {
        bool belongsToNewDimension = seenTargetChangeDimension;
        if (pending.mPacketId == DeferredChunkPacketId) {
            if (deferredIndex < mDeferredCompletedChunks.size()) {
                auto& deferred = mDeferredCompletedChunks[deferredIndex];
                belongsToNewDimension =
                    belongsToNewDimension || game::compat::dimensionIdValue(deferred.dimensionId) == newDimensionId;
                if (belongsToNewDimension) {
                    newDimensionDeferred.push_back(std::move(deferred));
                } else if (keepOldPackets) {
                    oldDimensionDeferred.push_back(std::move(deferred));
                }
            }
            ++deferredIndex;
        } else if (!belongsToNewDimension) {
            if (auto const packetDimension = ports::packetCodec().extractPacketDimension(
                    static_cast<uint16_t>(pending.mPacketId),
                    pending.mPayload
                );
                packetDimension && *packetDimension == newDimensionId) {
                if (pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::ChangeDimension)) {
                    seenTargetChangeDimension = true;
                }
                belongsToNewDimension = true;
            }
        }
        if (belongsToNewDimension) {
            newDimensionPackets.push_back(std::move(pending));
        } else if (keepOldPackets) {
            oldDimensionPackets.push_back(std::move(pending));
        }
    }

    if (!newDimensionPackets.empty()) {
        if (mDimensionTransitionPackets.empty()) {
            mDimensionTransitionPackets = std::move(newDimensionPackets);
        } else {
            newDimensionPackets.insert(
                newDimensionPackets.end(),
                std::make_move_iterator(mDimensionTransitionPackets.begin()),
                std::make_move_iterator(mDimensionTransitionPackets.end())
            );
            mDimensionTransitionPackets = std::move(newDimensionPackets);
        }
    }
    if (!newDimensionDeferred.empty()) {
        if (mDimensionTransitionDeferred.empty()) {
            mDimensionTransitionDeferred = std::move(newDimensionDeferred);
        } else {
            newDimensionDeferred.insert(
                newDimensionDeferred.end(),
                std::make_move_iterator(mDimensionTransitionDeferred.begin()),
                std::make_move_iterator(mDimensionTransitionDeferred.end())
            );
            mDimensionTransitionDeferred = std::move(newDimensionDeferred);
        }
    }
    if (mPendingPersistentBlockDimension.has_value() && *mPendingPersistentBlockDimension == newDimensionId) {
        if (!mPendingPersistentBlockUpdates.empty()) {
            if (mDimensionTransitionPersistentBlockDimension
                && *mDimensionTransitionPersistentBlockDimension != newDimensionId) {
                mDimensionTransitionPersistentBlockUpdates.clear();
            }
            if (mDimensionTransitionPersistentBlockUpdates.empty()) {
                mDimensionTransitionPersistentBlockUpdates = std::move(mPendingPersistentBlockUpdates);
            } else {
                mPendingPersistentBlockUpdates.insert(
                    mPendingPersistentBlockUpdates.end(),
                    std::make_move_iterator(mDimensionTransitionPersistentBlockUpdates.begin()),
                    std::make_move_iterator(mDimensionTransitionPersistentBlockUpdates.end())
                );
                mDimensionTransitionPersistentBlockUpdates = std::move(mPendingPersistentBlockUpdates);
            }
            mDimensionTransitionPersistentBlockDimension = newDimensionId;
        }
        mPendingPersistentBlockUpdates.clear();
        mPendingPersistentBlockDimension.reset();
    }

    if (keepOldPackets) {
        mPendingGamePackets      = std::move(oldDimensionPackets);
        mDeferredCompletedChunks = std::move(oldDimensionDeferred);
    } else {
        mPendingGamePackets.clear();
        mDeferredCompletedChunks.clear();
        mPendingPersistentChunks.clear();
        mPendingPersistentBlockUpdates.clear();
        mPendingPersistentBlockDimension.reset();
        mPendingPersistentItemUpdates.clear();
    }
}

void Recorder::commitDimensionTransition(int32_t newDimensionId) {
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        bool const       matchesStaged = !mStagingDimensionId.has_value() || *mStagingDimensionId == newDimensionId;
        if (matchesStaged) {
            if (!mDimensionTransitionPackets.empty()) {
                mDimensionTransitionPackets.insert(
                    mDimensionTransitionPackets.end(),
                    std::make_move_iterator(mPendingGamePackets.begin()),
                    std::make_move_iterator(mPendingGamePackets.end())
                );
                mPendingGamePackets = std::move(mDimensionTransitionPackets);
            }
            if (!mDimensionTransitionDeferred.empty()) {
                mDimensionTransitionDeferred.insert(
                    mDimensionTransitionDeferred.end(),
                    std::make_move_iterator(mDeferredCompletedChunks.begin()),
                    std::make_move_iterator(mDeferredCompletedChunks.end())
                );
                mDeferredCompletedChunks = std::move(mDimensionTransitionDeferred);
            }
            if (!mDimensionTransitionPersistentChunks.empty()) {
                mDimensionTransitionPersistentChunks.insert(
                    mDimensionTransitionPersistentChunks.end(),
                    std::make_move_iterator(mPendingPersistentChunks.begin()),
                    std::make_move_iterator(mPendingPersistentChunks.end())
                );
                mPendingPersistentChunks = std::move(mDimensionTransitionPersistentChunks);
            }
            if (!mDimensionTransitionPersistentBlockUpdates.empty()
                && mDimensionTransitionPersistentBlockDimension.has_value()) {
                if (mPendingPersistentBlockDimension
                    && *mPendingPersistentBlockDimension != *mDimensionTransitionPersistentBlockDimension) {
                    mPendingPersistentBlockUpdates.clear();
                }
                mDimensionTransitionPersistentBlockUpdates.insert(
                    mDimensionTransitionPersistentBlockUpdates.end(),
                    std::make_move_iterator(mPendingPersistentBlockUpdates.begin()),
                    std::make_move_iterator(mPendingPersistentBlockUpdates.end())
                );
                mPendingPersistentBlockUpdates   = std::move(mDimensionTransitionPersistentBlockUpdates);
                mPendingPersistentBlockDimension = *mDimensionTransitionPersistentBlockDimension;
            }
            if (!mDimensionTransitionPersistentItemUpdates.empty()) {
                mDimensionTransitionPersistentItemUpdates.insert(
                    mDimensionTransitionPersistentItemUpdates.end(),
                    std::make_move_iterator(mPendingPersistentItemUpdates.begin()),
                    std::make_move_iterator(mPendingPersistentItemUpdates.end())
                );
                mPendingPersistentItemUpdates = std::move(mDimensionTransitionPersistentItemUpdates);
            }
        }
        clearDimensionTransitionStagingLocked();
        mDeferredSensitivePackets.promoteStagedDimension(newDimensionId);
        mStagingDimensionId.reset();
    }

    mRecordingDimension = game::compat::makeDimensionType(newDimensionId);
    mDimensionEnteredAt = std::chrono::steady_clock::now();
}

void Recorder::onDimensionChanged(int32_t oldDimensionId, int32_t newDimensionId) {
    {
        std::scoped_lock lock(mPendingPortableChunksMutex);
        mPendingPortableChunks.erase(oldDimensionId);
    }
    mRecordingDimension = game::compat::makeDimensionType(newDimensionId);
    mDimensionEnteredAt = std::chrono::steady_clock::now();
}

void Recorder::flushDeferredTerrainBeforeTick(
    std::vector<core::format::SerializedPacket>& packets,
    std::vector<std::string>&                    persistentChunks
) {
    std::vector<PlaybackSerializedGamePacket> pending;
    std::vector<DeferredCompletedChunk>       deferred;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        pending.swap(mPendingGamePackets);
        deferred.swap(mDeferredCompletedChunks);
    }

    if (!deferred.empty()) {
        resolveDeferredCompletedChunks(pending, deferred);
    }

    if (auto clientInstance = playback::game::clientInstance()) {
        auto* localPlayer = clientInstance->getLocalPlayer();
        if (localPlayer && mRecordedLocalPlayerId && mRecordedLocalPlayerRuntimeId && mRecordedLocalPlayerUuid) {
            auto const       spec = buildLiveLocalRemapSpec(localPlayer);
            std::scoped_lock lock(mPendingGamePacketsMutex);
            mDeferredSensitivePackets.drainResolved(spec, ports::packetCodec(), packets);
        }
    }

    if (!pending.empty()) {
        packets.reserve(packets.size() + pending.size());
        for (auto& packet : pending) {
            if (packet.mPacketId == DeferredChunkPacketId) continue;
            packets.push_back(
                core::format::SerializedPacket{
                    static_cast<uint16_t>(packet.mPacketId),
                    std::move(packet.mPayload),
                }
            );
        }
    }

    std::vector<std::string> pendingPersistentChunks;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        pendingPersistentChunks.swap(mPendingPersistentChunks);
    }
    if (!pendingPersistentChunks.empty()) {
        persistentChunks.reserve(persistentChunks.size() + pendingPersistentChunks.size());
        for (auto& chunk : pendingPersistentChunks) {
            persistentChunks.push_back(std::move(chunk));
        }
    }
}

void Recorder::drainPendingPersistentUpdates(ports::RecordingTickDelta& out) {
    std::vector<core::format::PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::optional<int32_t>                                persistentBlockDimension;
    std::vector<core::format::PersistentItemUpdateEntry>  persistentItemUpdates;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        persistentBlockUpdates.swap(mPendingPersistentBlockUpdates);
        persistentBlockDimension = std::exchange(mPendingPersistentBlockDimension, std::nullopt);
        persistentItemUpdates.swap(mPendingPersistentItemUpdates);
    }

    if (!persistentBlockUpdates.empty() && persistentBlockDimension) {
        if (out.persistentBlockDimension && *out.persistentBlockDimension != *persistentBlockDimension) {
            out.persistentBlockUpdates.clear();
        }
        out.persistentBlockDimension = *persistentBlockDimension;
        out.persistentBlockUpdates.reserve(out.persistentBlockUpdates.size() + persistentBlockUpdates.size());
        for (auto& entry : persistentBlockUpdates) {
            out.persistentBlockUpdates.push_back(std::move(entry));
        }
    }

    if (!persistentItemUpdates.empty()) {
        out.persistentItemUpdates.reserve(out.persistentItemUpdates.size() + persistentItemUpdates.size());
        for (auto& entry : persistentItemUpdates) {
            out.persistentItemUpdates.push_back(std::move(entry));
        }
    }
}

void Recorder::appendLocalPersistentItemUpdates(
    Packet const&                                         packet,
    std::vector<core::format::PersistentItemUpdateEntry>& out
) {
    try {
        auto  clientInstance = playback::game::clientInstance();
        auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
        auto  level          = playback::game::clientLevel();
        auto* levelPtr       = level ? &*level : (localPlayer ? &localPlayer->getLevel() : nullptr);
        if (!levelPtr) return;
        appendPersistentItemUpdates(
            packet,
            *levelPtr,
            localPlayer,
            mRecordedLocalPlayerId,
            mRecordedLocalPlayerRuntimeId,
            out
        );
    } catch (std::exception const& exception) {
        detail::getRecorderLogger()
            .warn("Unable to capture persistent update for {}: {}", packet.getName(), exception.what());
    } catch (...) {
        detail::getRecorderLogger().warn("Unable to capture persistent update for {}", packet.getName());
    }
}

void Recorder::collectPendingPacketsDelta(ports::RecordingTickDelta& out) {
    flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks);
    drainPendingPersistentUpdates(out);
}

} // namespace playback::record
