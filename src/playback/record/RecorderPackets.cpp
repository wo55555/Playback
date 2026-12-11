#include "RecorderInternal.h"

#include "playback/core/protocol/PacketIds.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/packet/PacketLifecycle.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ActorEventPacket.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/AnimateEntityPacket.h"
#include "mc/network/packet/AnimatePacket.h"
#include "mc/network/packet/BlockActorDataPacket.h"
#include "mc/network/packet/BlockEventPacket.h"
#include "mc/network/packet/BossEventPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/EmoteListPacket.h"
#include "mc/network/packet/EmotePacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/LevelSoundEventPacket.h"
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEffectPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/MotionPredictionHintsPacket.h"
#include "mc/network/packet/MovementEffectPacket.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerLocationPacket.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/PlayerUpdateEntityOverridesPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RespawnPacket.h"
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
#include "mc/network/packet/SetScorePacketPayload.h"
#else
#include "mc/network/packet/ScorePacketInfo.h"
#endif
#include "mc/network/packet/ScoreboardIdentityPacketInfo.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetActorMotionPacket.h"
#include "mc/network/packet/SetScorePacket.h"
#include "mc/network/packet/SetScoreboardIdentityPacket.h"
#include "mc/network/packet/SpawnParticleEffectPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/TakeItemActorPacket.h"
#include "mc/network/packet/UpdateAbilitiesPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/ActorLink.h"
#include "mc/world/actor/player/PlayerListEntry.h"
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
    case MinecraftPacketIds::TriggerAnimation:
    case MinecraftPacketIds::PlayerAction:
    case MinecraftPacketIds::LevelSoundEvent:
    case MinecraftPacketIds::UpdatePlayerGameType:
    case MinecraftPacketIds::UpdateAbilitiesPacket:
    case MinecraftPacketIds::Emote:
    case MinecraftPacketIds::EmoteList:
    case MinecraftPacketIds::Respawn:
    case MinecraftPacketIds::PlayerUpdateEntityOverridesPacket:
    case MinecraftPacketIds::PlayerLocation:
    case MinecraftPacketIds::MovementEffect:
    case MinecraftPacketIds::MotionPredictionHints:
    case MinecraftPacketIds::SpawnParticleEffect:
    case MinecraftPacketIds::BossEvent:
    case MinecraftPacketIds::SetScore:
    case MinecraftPacketIds::SetScoreboardIdentity:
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
    case MinecraftPacketIds::PlayerSkin:
        return *static_cast<PlayerSkinPacket const&>(packet).mUUID == sourceUuid;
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
    case MinecraftPacketIds::TriggerAnimation: {
        auto const& runtimeIds = *static_cast<AnimateEntityPacket const&>(packet).mRuntimeIds;
        return std::any_of(runtimeIds.begin(), runtimeIds.end(), runtime);
    }
    case MinecraftPacketIds::PlayerAction:
        return runtime(static_cast<PlayerActionPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::LevelSoundEvent:
        return unique(static_cast<LevelSoundEventPacket const&>(packet).mActor);
    case MinecraftPacketIds::UpdatePlayerGameType:
        return unique(static_cast<UpdatePlayerGameTypePacket const&>(packet).mTargetPlayer);
    case MinecraftPacketIds::UpdateAbilitiesPacket:
        return unique(*static_cast<UpdateAbilitiesPacket const&>(packet).mData->mTargetPlayer);
    case MinecraftPacketIds::Emote:
        return runtime(static_cast<EmotePacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::EmoteList:
        return runtime(static_cast<EmoteListPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::Respawn:
        return runtime(static_cast<RespawnPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::PlayerUpdateEntityOverridesPacket:
        return unique(static_cast<PlayerUpdateEntityOverridesPacket const&>(packet).mId);
    case MinecraftPacketIds::PlayerLocation:
        return unique(static_cast<PlayerLocationPacket const&>(packet).mId);
    case MinecraftPacketIds::MovementEffect:
        return runtime(static_cast<MovementEffectPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::MotionPredictionHints:
        return runtime(static_cast<MotionPredictionHintsPacket const&>(packet).mRuntimeId);
    case MinecraftPacketIds::SpawnParticleEffect:
        return unique(static_cast<SpawnParticleEffectPacket const&>(packet).mActorId);
    case MinecraftPacketIds::BossEvent:
        return unique(static_cast<BossEventPacket const&>(packet).mBossID);
    case MinecraftPacketIds::SetScore: {
        auto const& setScore = static_cast<SetScorePacket const&>(packet);
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
        auto const& scoreInfo = *setScore.mScoreInfo;
        return std::any_of(scoreInfo.begin(), scoreInfo.end(), [&](auto const& info) {
            if (auto const* playerScore = std::get_if<ChangePlayerScore>(&info)) {
                return playerScore->mPlayerId->mActorUniqueId == sourceUniqueId.rawID;
            }
            if (auto const* entityScore = std::get_if<ChangeEntityScore>(&info)) {
                return unique(entityScore->mEntityId);
            }
            return false;
        });
#else
        if (setScore.mType != ScorePacketType::Change) return false;
        auto const& scoreInfo = *setScore.mScoreInfo;
        return std::any_of(scoreInfo.begin(), scoreInfo.end(), [&](auto const& info) {
            if (info.mIdentityType == IdentityDefinition::Type::Player) {
                return info.mPlayerId->mActorUniqueId == sourceUniqueId.rawID;
            }
            if (info.mIdentityType == IdentityDefinition::Type::Entity) {
                return unique(info.mEntityId);
            }
            return false;
        });
#endif
    }
    case MinecraftPacketIds::SetScoreboardIdentity: {
        auto const& identity = static_cast<SetScoreboardIdentityPacket const&>(packet);
        if (identity.mType != ScoreboardIdentityPacketType::Update) return false;
        return std::any_of(identity.mIdentityInfo->begin(), identity.mIdentityInfo->end(), [&](auto const& info) {
            return [&](auto const& entry) {
                if constexpr (requires { entry.mPlayerId->mActorUniqueId; }) {
                    return entry.mPlayerId->mActorUniqueId == sourceUniqueId.rawID;
                } else {
                    auto const& playerId = *entry.mPlayerId;
                    return playerId && *playerId == sourceUniqueId.rawID;
                }
            }(info);
        });
    }
    default:
        return true;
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
        bool const isRecordedPlayer =
            matchesUniq || addPlayer.mRuntimeId->rawID == sourceRuntimeId.rawID || *addPlayer.mUuid == sourceUuid;
        bool linksChanged = false;
        for (auto& link : *addPlayer.mLinks) {
            linksChanged |= remapUniqueId(link.A, sourceUniqueId, targetUniqueId);
            linksChanged |= remapUniqueId(link.B, sourceUniqueId, targetUniqueId);
        }
        if (isRecordedPlayer) {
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
        }
        return isRecordedPlayer || linksChanged;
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
    case MinecraftPacketIds::TriggerAnimation: {
        auto& animateEntity = static_cast<AnimateEntityPacket&>(packet);
        bool  changed       = false;
        for (auto& runtimeId : *animateEntity.mRuntimeIds) {
            changed |= remapRuntimeId(runtimeId, sourceRuntimeId, targetRuntimeId);
        }
        return changed;
    }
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
    case MinecraftPacketIds::UpdateAbilitiesPacket:
        return remapUniqueId(
            *static_cast<UpdateAbilitiesPacket&>(packet).mData->mTargetPlayer,
            sourceUniqueId,
            targetUniqueId
        );
    case MinecraftPacketIds::Emote: {
        auto& emote = static_cast<EmotePacket&>(packet);
        if (!remapRuntimeId(emote.mRuntimeId, sourceRuntimeId, targetRuntimeId)) return false;
        emote.mXuid->clear();
        emote.mPlatformId->clear();
        return true;
    }
    case MinecraftPacketIds::EmoteList:
        return remapRuntimeId(static_cast<EmoteListPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::Respawn:
        return remapRuntimeId(static_cast<RespawnPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::PlayerUpdateEntityOverridesPacket:
        return remapUniqueId(
            static_cast<PlayerUpdateEntityOverridesPacket&>(packet).mId,
            sourceUniqueId,
            targetUniqueId
        );
    case MinecraftPacketIds::PlayerLocation:
        return remapUniqueId(static_cast<PlayerLocationPacket&>(packet).mId, sourceUniqueId, targetUniqueId);
    case MinecraftPacketIds::MovementEffect:
        return remapRuntimeId(static_cast<MovementEffectPacket&>(packet).mRuntimeId, sourceRuntimeId, targetRuntimeId);
    case MinecraftPacketIds::MotionPredictionHints:
        return remapRuntimeId(
            static_cast<MotionPredictionHintsPacket&>(packet).mRuntimeId,
            sourceRuntimeId,
            targetRuntimeId
        );
    case MinecraftPacketIds::SpawnParticleEffect:
        return remapUniqueId(static_cast<SpawnParticleEffectPacket&>(packet).mActorId, sourceUniqueId, targetUniqueId);
    case MinecraftPacketIds::BossEvent:
        return remapUniqueId(static_cast<BossEventPacket&>(packet).mBossID, sourceUniqueId, targetUniqueId);
    case MinecraftPacketIds::SetScore: {
        auto& setScore = static_cast<SetScorePacket&>(packet);
#if __has_include("mc/network/packet/SetScorePacketPayload.h")
        bool changed = false;
        for (auto& info : *setScore.mScoreInfo) {
            if (auto* playerScore = std::get_if<ChangePlayerScore>(&info)) {
                if (playerScore->mPlayerId->mActorUniqueId == sourceUniqueId.rawID) {
                    playerScore->mPlayerId->mActorUniqueId = targetUniqueId.rawID;
                    changed                                = true;
                }
            } else if (auto* entityScore = std::get_if<ChangeEntityScore>(&info)) {
                changed |= remapUniqueId(entityScore->mEntityId, sourceUniqueId, targetUniqueId);
            }
        }
        return changed;
#else
        if (setScore.mType != ScorePacketType::Change) return false;
        bool changed = false;
        for (auto& info : *setScore.mScoreInfo) {
            if (info.mIdentityType == IdentityDefinition::Type::Player) {
                if (info.mPlayerId->mActorUniqueId == sourceUniqueId.rawID) {
                    info.mPlayerId->mActorUniqueId = targetUniqueId.rawID;
                    changed                        = true;
                }
            } else if (info.mIdentityType == IdentityDefinition::Type::Entity) {
                changed |= remapUniqueId(info.mEntityId, sourceUniqueId, targetUniqueId);
            }
        }
        return changed;
#endif
    }
    case MinecraftPacketIds::SetScoreboardIdentity: {
        auto& identity = static_cast<SetScoreboardIdentityPacket&>(packet);
        if (identity.mType != ScoreboardIdentityPacketType::Update) return false;
        bool changed = false;
        for (auto& info : *identity.mIdentityInfo) {
            changed |= [&](auto& entry) {
                if constexpr (requires { entry.mPlayerId->mActorUniqueId; }) {
                    if (entry.mPlayerId->mActorUniqueId != sourceUniqueId.rawID) return false;
                    entry.mPlayerId->mActorUniqueId = targetUniqueId.rawID;
                    return true;
                } else {
                    auto& playerId = *entry.mPlayerId;
                    if (!playerId || *playerId != sourceUniqueId.rawID) return false;
                    playerId = targetUniqueId.rawID;
                    return true;
                }
            }(info);
        }
        return changed;
    }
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
        mPendingGamePackets.push_back({DeferredChunkPacketId, {}});
        mDeferredCompletedChunks.push_back({pos, dimensionId, dimensionMinHeight / 16, std::move(chunk)});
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
    std::vector<PlaybackSerializedGamePacket> expanded;
    std::vector<std::string>                  persistentChunks;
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
        auto& result = results[nextDeferred++];
        if (!result.ok) continue;
        append(static_cast<int32_t>(MinecraftPacketIds::FullChunkData), std::move(result.levelChunk));
        if (!result.subChunk.empty()) {
            append(static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket), std::move(result.subChunk));
        }
        if (!result.persistentChunk.empty()) {
            persistentChunks.push_back(std::move(result.persistentChunk));
        }
    }
    pending = std::move(expanded);

    std::scoped_lock lock(mPendingGamePacketsMutex);
    for (auto& chunk : persistentChunks) {
        mPendingPersistentChunks.push_back(std::move(chunk));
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
            if (remappedPacket) {
                remappedPacket->setSerializationMode(packet.getSerializationMode());
                readOk = static_cast<bool>(remappedPacket->read(input));
            }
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

void Recorder::partitionDimensionTransition(int32_t oldDimensionId, int32_t newDimensionId, bool keepOldPackets) {
    (void)oldDimensionId;

    // Destination chunks can arrive on the same tick as ChangeDimension; hold them for the new dimension instead
    // of flushing them into the old chunk or dropping them with a superseded dimension.
    std::vector<PlaybackSerializedGamePacket> newDimensionPackets;
    std::vector<DeferredCompletedChunk>       newDimensionDeferred;
    {
        std::scoped_lock                          lock(mPendingGamePacketsMutex);
        std::vector<PlaybackSerializedGamePacket> oldDimensionPackets;
        std::vector<DeferredCompletedChunk>       oldDimensionDeferred;
        if (keepOldPackets) {
            oldDimensionPackets.reserve(mPendingGamePackets.size());
        }
        size_t deferredIndex             = 0;
        bool   seenTargetChangeDimension = false;
        for (auto& pending : mPendingGamePackets) {
            bool belongsToNewDimension = seenTargetChangeDimension;
            if (!seenTargetChangeDimension
                && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::ChangeDimension)) {
                auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::ChangeDimension);
                ReadOnlyBinaryStream input(pending.mPayload, false);
                if (packet && packet->read(input) && input.ensureReadCompleted()
                    && game::compat::dimensionIdValue(*static_cast<ChangeDimensionPacket const&>(*packet).mDimensionId)
                           == newDimensionId) {
                    seenTargetChangeDimension = true;
                    belongsToNewDimension     = true;
                }
            }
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
            } else if (!belongsToNewDimension
                       && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::FullChunkData)) {
                auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
                ReadOnlyBinaryStream input(pending.mPayload, false);
                if (packet && packet->read(input)) {
                    belongsToNewDimension =
                        game::compat::dimensionIdValue(*static_cast<LevelChunkPacket const&>(*packet).mDimensionId)
                        == newDimensionId;
                }
            } else if (!belongsToNewDimension
                       && pending.mPacketId == static_cast<int32_t>(MinecraftPacketIds::SubChunkPacket)) {
                auto                 packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
                ReadOnlyBinaryStream input(pending.mPayload, false);
                if (packet && packet->read(input)) {
                    belongsToNewDimension =
                        game::compat::dimensionIdValue(*static_cast<SubChunkPacket const&>(*packet).mDimensionType)
                        == newDimensionId;
                }
            }
            if (belongsToNewDimension) {
                newDimensionPackets.push_back(std::move(pending));
            } else if (keepOldPackets) {
                oldDimensionPackets.push_back(std::move(pending));
            }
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

    std::scoped_lock stashLock(mDimensionTransitionStashMutex);
    mDimensionTransitionPackets  = std::move(newDimensionPackets);
    mDimensionTransitionDeferred = std::move(newDimensionDeferred);
}

void Recorder::commitDimensionTransition(int32_t newDimensionId) {
    std::vector<PlaybackSerializedGamePacket> stashedPackets;
    std::vector<DeferredCompletedChunk>       stashedDeferred;
    {
        std::scoped_lock stashLock(mDimensionTransitionStashMutex);
        stashedPackets  = std::move(mDimensionTransitionPackets);
        stashedDeferred = std::move(mDimensionTransitionDeferred);
        mDimensionTransitionPackets.clear();
        mDimensionTransitionDeferred.clear();
    }

    if (!stashedPackets.empty() || !stashedDeferred.empty()) {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        if (!stashedPackets.empty()) {
            stashedPackets.insert(
                stashedPackets.end(),
                std::make_move_iterator(mPendingGamePackets.begin()),
                std::make_move_iterator(mPendingGamePackets.end())
            );
            mPendingGamePackets = std::move(stashedPackets);
        }
        if (!stashedDeferred.empty()) {
            stashedDeferred.insert(
                stashedDeferred.end(),
                std::make_move_iterator(mDeferredCompletedChunks.begin()),
                std::make_move_iterator(mDeferredCompletedChunks.end())
            );
            mDeferredCompletedChunks = std::move(stashedDeferred);
        }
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
