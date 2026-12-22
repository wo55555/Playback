#include "Context.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/LevelSeed64.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/dimension/DimensionDefinitionGroup.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/phys/HitResult.h"
#include "mc/world/phys/HitResultType.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PlayerNametagCodec.h"
#include "playback/core/protocol/PlayerSkinService.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/platform/windows/game/compat/EntityCompat.h"
#include "playback/platform/windows/game/compat/McSdkCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/game/compat/SubChunkCompat.h"
#include "playback/platform/windows/visuals/ReplayEntityInterpolator.h"

#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/util/VarIntDataOutput.h"
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/SubChunkPos.h"
#include "mc/world/level/block/BedrockBlockNames.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/chunk/SubChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/LevelData.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/GeneratorType.h"
#if __has_include("mc/world/level/dimension/DimensionIdType.h")
#include "mc/world/level/dimension/DimensionIdType.h"
#elif __has_include("mc/common/DimensionIdType.h")
#include "mc/common/DimensionIdType.h"
#endif
#include <stdexcept>

#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
#include "mc/network/packet/InventorySlotPacketPayload.h"
#endif
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
#include "mc/network/packet/UpdateAttributesPacketPayload.h"
#endif
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/deps/core/math/Vec2.h"
#include "mc/legacy/ActorRuntimeID.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/attribute/Attribute.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeInstanceConstRef.h"
#include "mc/world/attribute/AttributeInstanceHandle.h"
#include "mc/world/attribute/AttributeModifier.h"
#include "mc/world/attribute/BaseAttributeMap.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/item/ItemStack.h"
#include "mc/world/item/NetworkItemStackDescriptor.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include <bit>

#include "mc/client/renderer/chunks/RenderChunkCoordinator.h"
#include "mc/deps/ecs/gamerefs_entity/EntityContext.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/vanilla_components/StateVectorComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/platform/UUID.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/level/BlockPos.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"

#if __has_include("mc/network/packet/MobEquipmentPacketPayload.h")
// These headers declare descriptor assignment without supplying its definition.
NetworkItemStackDescriptor& NetworkItemStackDescriptor::operator=(NetworkItemStackDescriptor const&) = default;
#endif

namespace playback::game::world {
using namespace native;
namespace {
using core::replay::RecordedDimensionHeightRange;
using game::compat::dimensionIdValue;
using game::compat::makeDimensionType;
constexpr int32_t kFirstCustomDimensionId = 1000;
std::atomic<int32_t> replayDefaultGameType{0};

// Older headers expose an empty name store. Keep the legacy layout confined to
// those stubs; a new, nonempty SDK layout must provide its own typed access.
struct DimensionIdTypeHash {
    size_t operator()(DimensionIdType const& id) const noexcept { return static_cast<size_t>(dimensionIdValue(id)); }
};

struct DimensionBidirectionalMapLayout {
    std::unordered_map<std::string, DimensionIdType>                      mRight;
    std::unordered_map<DimensionIdType, std::string, DimensionIdTypeHash> mLeft;
};
static_assert(sizeof(DimensionBidirectionalMapLayout) == 128 && alignof(DimensionBidirectionalMapLayout) == 8);

struct DimensionNameIdStoreLayout {
    DimensionIdType                 mFirstCustomId;
    DimensionIdType                 mMaxId;
    DimensionIdType                 mNextCustomId;
    DimensionBidirectionalMapLayout mNameIdMap;
    DimensionBidirectionalMapLayout mUnclaimedNameIdMap;
};

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W"                                                                                  \
                                 "invalid-"                                                                            \
                                 "offsetof"
#endif
static_assert(offsetof(DimensionNameIdStoreLayout, mFirstCustomId) == 0);
static_assert(offsetof(DimensionNameIdStoreLayout, mMaxId) == 2);
static_assert(offsetof(DimensionNameIdStoreLayout, mNextCustomId) == 4);
static_assert(offsetof(DimensionNameIdStoreLayout, mNameIdMap) == 8);
static_assert(offsetof(DimensionNameIdStoreLayout, mUnclaimedNameIdMap) == 136);
#ifdef __clang__
#pragma clang diagnostic pop
#endif
static_assert(sizeof(DimensionNameIdStoreLayout) == 264);

template <typename Store>
[[nodiscard]] auto* resolveDimensionNameIdStore(Store* rawStore) noexcept {
    if constexpr (requires {
                      rawStore->mNameIdMap.mRight;
                      rawStore->mNameIdMap.mLeft;
                      rawStore->mNextCustomId;
                      rawStore->mMaxId;
                  }) {
        static_assert(sizeof(Store) == sizeof(DimensionNameIdStoreLayout));
        return rawStore;
    } else {
        static_assert(std::is_empty_v<Store>);
        if (reinterpret_cast<std::uintptr_t>(rawStore) % alignof(DimensionNameIdStoreLayout) != 0)
            return static_cast<DimensionNameIdStoreLayout*>(nullptr);
        return reinterpret_cast<DimensionNameIdStoreLayout*>(rawStore);
    }
}

template <typename Def>
[[nodiscard]] std::optional<RecordedDimensionHeightRange>
extractDimensionDefinitionHeightRange(Def const& def) noexcept {
    int32_t minimum{};
    int64_t maximum{};
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        if (def.mHeightRange <= 0) return std::nullopt;
        minimum = def.mMinY;
        maximum = static_cast<int64_t>(def.mMinY) + static_cast<int64_t>(def.mHeightRange);
    } else {
        minimum = def.mHeightMinimum;
        maximum = static_cast<int64_t>(def.mHeightMaximum);
    }
    if (!std::in_range<int32_t>(maximum)) return std::nullopt;
    auto const end = static_cast<int32_t>(maximum);
    if (!core::replay::isValidRecordedHeightRange(minimum, end)) return std::nullopt;
    return RecordedDimensionHeightRange{minimum, end};
}

template <typename Def>
void applyDimensionDefinitionFields(Def& def, DimensionProfile const& custom, Def const* src = nullptr) {
    if constexpr (requires {
                      def.mMinY;
                      def.mHeightRange;
                  }) {
        def.mMinY        = custom.bounds.minY;
        def.mHeightRange = custom.bounds.maxY - custom.bounds.minY;
    } else {
        def.mHeightMinimum = custom.bounds.minY;
        def.mHeightMaximum = custom.bounds.maxY;
    }
    if constexpr (requires { def.mCloudHeight; }) {
        if (src) def.mCloudHeight = src->mCloudHeight;
        else def.mCloudHeight = 128;
    }
    if constexpr (requires { def.mRenderClouds; }) {
        if (src) def.mRenderClouds = src->mRenderClouds;
    }
    if constexpr (requires { def.mPackId; }) {
        if (src) def.mPackId = src->mPackId;
    }
    if constexpr (requires { def.mDefaultBiome; }) {
        if (src) def.mDefaultBiome = src->mDefaultBiome;
        if (def.mDefaultBiome->empty()) def.mDefaultBiome = std::string{"minecraft:ocean"};
    }
    def.mGeneratorType = static_cast<GeneratorType>(custom.generatorType);
    if constexpr (requires { def.mDimensionType; }) def.mDimensionType = makeDimensionType(custom.dimensionId);
}
std::string encodePersistentColumnFromPackets(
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
            auto copyHeightMap = [&](auto const& map) {
                auto const bytes = std::as_bytes(std::span{map});
                static_assert(decltype(bytes)::extent == 256);
                persistentSub.heightMapBytes.assign(reinterpret_cast<char const*>(bytes.data()), bytes.size());
            };
            [&](auto const& hmValue) {
                if constexpr (requires { hmValue.has_value(); }) {
                    if (hmValue.has_value()) {
                        copyHeightMap(*hmValue);
                    } else {
                        persistentSub.heightMapType = 0;
                    }
                } else {
                    copyHeightMap(hmValue);
                }
            }(*hm.mSubchunkHeightMap);
        }
        persistentCol.subChunks.push_back(std::move(persistentSub));
    }
    return core::format::encodePersistentChunkColumn(persistentCol);
}
struct LiveActorTransform {
    ::Vec3 position;
    ::Vec2 rotation;
    float  headYaw, bodyYaw;
};
LiveActorTransform readLiveActorTransform(Actor const& actor) {
    auto        position     = actor.getPosition();
    auto        rotation     = actor.getRotation();
    auto const& context      = actor.getEntityContext();
    auto const  interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    // The interpolation target can lead passengers by three ticks. Keep vehicle and rider together.
    bool const useInterpolator = interpolator && !actor.hasPassenger();
    if (useInterpolator) {
        if (interpolator->mPositionSteps > 0) position = *interpolator->mPos;
        if (interpolator->mRotationSteps > 0) rotation = *interpolator->mRot;
    }
    float headYaw = rotation.y;
    if (auto const head = context.tryGetComponent<ActorHeadRotationComponent>()) headYaw = head->mYHeadRot;
    if (useInterpolator && interpolator->mHeadYawSteps > 0) headYaw = interpolator->mHeadYaw;
    float bodyYaw = rotation.y;
    if (auto const body = context.tryGetComponent<MobBodyRotationComponent>()) bodyYaw = body->mYBodyRot;
    return {position, rotation, headYaw, bodyYaw};
}

void syncAddActorPacketTransform(::Packet& packet, Actor const& actor) {
    // Client spawn data is stale by the time a later snapshot is taken.
    switch (packet.getId()) {
    case MinecraftPacketIds::AddItemActor: {
        auto& addItem     = static_cast<AddItemActorPacket&>(packet);
        addItem.mPos      = readLiveActorTransform(actor).position;
        addItem.mVelocity = actor.getPosDelta();
        break;
    }
    case MinecraftPacketIds::AddActor: {
        auto const transform    = readLiveActorTransform(actor);
        auto&      addActor     = static_cast<AddActorPacket&>(packet);
        addActor.mPos           = transform.position;
        addActor.mRot           = transform.rotation;
        addActor.mYHeadRotation = transform.headYaw;
        addActor.mYBodyRotation = transform.bodyYaw;
        break;
    }
    default:
        break;
    }
}

void appendPersistentBlockUpdates(
    ::Packet const&                                        packet,
    Level&                                                 level,
    std::vector<core::format::PersistentBlockUpdateEntry>& entries
) {
    auto const& palette          = level.getBlockPalette();
    auto const& sequentialBlocks = *palette.mBlockFromNetworkId;
    bool const  hashes           = level.blockNetworkIdsAreHashes();
    auto        resolve          = [&](uint runtimeId) -> Block const* {
        if (hashes) {
            auto const& block = palette.getBlock(runtimeId);
            if (block.mSerializationIdHashForNetwork == runtimeId) return &block;
        } else if (runtimeId < sequentialBlocks.size()) {
            return sequentialBlocks[runtimeId];
        }
        // ::Packet normalization may already have replaced a sequential ID with its portable hash.
        for (auto const* block : sequentialBlocks) {
            if (block && block->mSerializationIdHashForNetwork == runtimeId) return block;
        }
        return nullptr;
    };
    auto appendBlock = [&](BlockPos const& pos, uint32_t layer, uint runtimeId) {
        auto const* block = resolve(runtimeId);
        if (!block) return;
        auto nbt = block->mSerializationId->toBinaryNbt(true);
        if (nbt.empty()) return;
        core::format::PersistentBlockUpdateEntry entry;
        entry.x        = pos.x;
        entry.y        = pos.y;
        entry.z        = pos.z;
        entry.layer    = layer;
        entry.blockNbt = std::move(nbt);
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
        for (auto const& info : *changed.mStandards) appendBlock(*info.mPos, 0u, static_cast<uint>(info.mRuntimeId));
        for (auto const& info : *changed.mExtras) appendBlock(*info.mPos, 1u, static_cast<uint>(info.mRuntimeId));
        break;
    }
    default:
        break;
    }
}

void appendPersistentItemUpdates(
    ::Packet const&                                       packet,
    Level&                                                level,
    std::vector<core::format::PersistentItemUpdateEntry>& entries
) {
    using Slot      = core::format::PersistentItemSlotKind;
    using Equipment = SharedTypes::Legacy::EquipmentSlot;
    bool const hand = packet.getId() == MinecraftPacketIds::PlayerEquipment;
    if (!hand && packet.getId() != MinecraftPacketIds::MobArmorEquipment) return;
    auto saveContext = SaveContextFactory::createCloneSaveContext();
    if (!saveContext) return;

    ActorRuntimeID const runtimeId = hand ? *static_cast<MobEquipmentPacket const&>(packet).mRuntimeId
                                          : *static_cast<MobArmorEquipmentPacket const&>(packet).mRuntimeId;
    auto const*          actor     = level.getRuntimeEntity(runtimeId, false);
    auto const           uniqueId  = actor ? actor->getOrCreateUniqueID().rawID : 0;
    auto                 emit      = [&](Slot slot, ItemStack const& item) {
        core::format::PersistentItemUpdateEntry entry{};
        entry.actorUniqueId  = uniqueId;
        entry.actorRuntimeId = runtimeId.rawID;
        entry.slot           = slot;
        if (!item.isNull() && static_cast<bool>(item)) {
            if (auto tag = item.save(*saveContext)) entry.itemNbt = tag->toBinaryNbt(true);
        }
        entry.wasNonEmpty = !entry.itemNbt.empty();
        entries.push_back(std::move(entry));
    };
    if (hand) {
        auto const& equipment = static_cast<MobEquipmentPacket const&>(packet);
        Slot        slot;
        if (equipment.mContainerId == ContainerID::Inventory) slot = Slot::MainHand;
        else if (equipment.mContainerId == ContainerID::Offhand) slot = Slot::Offhand;
        else return;
        emit(slot, game::compat::itemFromDescriptor(*equipment.mItem, level.getBlockPalette()));
        return;
    }

    auto const& armor     = static_cast<MobArmorEquipmentPacket const&>(packet);
    auto        emitArmor = [&](Slot slot, Equipment, NetworkItemStackDescriptor const& descriptor) {
        emit(slot, game::compat::itemFromDescriptor(descriptor, level.getBlockPalette()));
    };
    emitArmor(Slot::ArmorHead, Equipment::Head, *armor.mHead);
    emitArmor(Slot::ArmorChest, Equipment::Torso, *armor.mTorso);
    emitArmor(Slot::ArmorLegs, Equipment::Legs, *armor.mLegs);
    emitArmor(Slot::ArmorFeet, Equipment::Feet, *armor.mFeet);
    emitArmor(Slot::ArmorBody, Equipment::Body, *armor.mBody);
}
std::shared_ptr<::Packet> makeHudSlotPacket(ContainerID container, int slot, ItemStack const& item) {
#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
    return std::make_shared<InventorySlotPacket>(InventorySlotPacketPayload(container, slot, item));
#else
    return std::make_shared<InventorySlotPacket>(container, static_cast<uint>(slot), item);
#endif
}

std::shared_ptr<::Packet> makeHudAttributePacket(Player& player, ActorRuntimeID runtimeId) {
    auto const attributes = {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
    std::vector<AttributeInstanceHandle> handles;
    handles.reserve(attributes.size());
    for (auto const* attribute : attributes) {
        auto const instance = player.getAttribute(*attribute);
        if (!instance.mPtr) continue;
        AttributeInstanceHandle handle;
        handle.mAttributeID = attribute->mIDValue;
        handles.push_back(handle);
    }
    auto const zeroTick = []() noexcept { return std::bit_cast<PlayerInputTick>(uint64_t{0}); };
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
    // Construct the payload in place: AttributeModifier has no exported copy constructor.
    return std::shared_ptr<UpdateAttributesPacket>(new UpdateAttributesPacket(
        UpdateAttributesPacketPayload(runtimeId, *player.getAttributes(), handles, zeroTick())
    ));
#else
    return std::make_shared<UpdateAttributesPacket>(runtimeId, *player.getAttributes(), handles, zeroTick());
#endif
}
void pinMotion(
    Actor&        actor,
    ::Vec3 const& pos,
    ::Vec3 const& prev,
    Vec2 const&   rot,
    float         head,
    float         body,
    bool          riding
) {
    auto& context = actor.getEntityContext();
    actor.setYHeadRotations(head, head);
    if (auto yaw = context.tryGetComponent<MobBodyRotationComponent>()) {
        yaw->mYBodyRot  = body;
        yaw->mYBodyRotO = body;
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rot;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rot;
    if (auto rotation = context.tryGetComponent<RenderRotationComponent>()) rotation->mRot = rot;
    // The vehicle owns the passenger's position, including the seat offset.
    if (!riding) {
        auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
        state.mPos      = pos;
        state.mPosPrev  = prev;
        state.mPosDelta = pos - prev;
        if (auto position = context.tryGetComponent<RenderPositionComponent>()) position->mValue = pos;
        visuals::syncReplayEntityBoundingBox(actor, {pos.x, pos.y, pos.z});
    }
    if (auto interp = context.tryGetComponent<MovementInterpolatorComponent>()) {
        if (!riding) {
            *interp->mPos          = pos;
            interp->mPositionSteps = 0;
        }
        *interp->mRot          = rot;
        interp->mHeadYaw       = head;
        interp->mRotationSteps = 0;
        interp->mHeadYawSteps  = 0;
    }
}
bool putItem(Level& level, Actor* actor, core::format::PersistentItemUpdateEntry const& entry) {
    auto apply = [&](ItemStack const& item) {
        using Slot  = core::format::PersistentItemSlotKind;
        using Armor = SharedTypes::Legacy::ArmorSlot;
        switch (entry.slot) {
        case Slot::MainHand:
            actor->setCarriedItem(item);
            break;
        case Slot::Offhand:
            actor->setOffhandSlot(item);
            break;
        case Slot::ArmorHead:
            actor->setArmor(Armor::Head, item);
            break;
        case Slot::ArmorChest:
            actor->setArmor(Armor::Torso, item);
            break;
        case Slot::ArmorLegs:
            actor->setArmor(Armor::Legs, item);
            break;
        case Slot::ArmorFeet:
            actor->setArmor(Armor::Feet, item);
            break;
        case Slot::ArmorBody:
            actor->setArmor(Armor::Body, item);
            break;
        default:
            return false;
        }
        return true;
    };
    if (!entry.wasNonEmpty) return apply(ItemStack::EMPTY_ITEM());
    auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
    if (!tag) return false;
    ItemStack item = ItemStack::fromTag(*tag, level);
    return !item.isNull() && apply(item);
}
std::shared_ptr<LevelChunk> column(ColumnKey k) {
    auto& source = local()->getDimension().mChunkSource;
    return source ? source->getExistingChunk(ChunkPos{k.first, k.second}) : nullptr;
}
ColumnState stateOf(std::shared_ptr<LevelChunk> const& chunk) {
    if (!chunk) return {false, true, {}};
    return {
        chunk->mLoadState->load(std::memory_order_acquire) == ChunkState::Loaded,
        static_cast<bool>(chunk->mIsEmptyClientChunk),
        {}
    };
}
Packet encode(::Packet const& packet) {
    BinaryStream stream;
    packet.write(stream);
    return {static_cast<uint16_t>(packet.getId()), std::move(stream.mBuffer)};
}
void appendEquipment(std::vector<Packet>& out, Actor& actor) {
    if (!actor.isPlayer() && !actor.hasCategory(ActorCategory::Mob)) return;
    auto const runtime = actor.getRuntimeID();
    int const slot = actor.isPlayer() ? static_cast<Player&>(actor).getSelectedItemSlot() : 0;
    out.push_back(encode(MobEquipmentPacket(runtime, actor.getCarriedItem(), slot, slot, ContainerID::Inventory)));
    out.push_back(encode(MobEquipmentPacket(runtime, actor.getOffhandSlot(), 0, 0, ContainerID::Offhand)));

    using Slot = SharedTypes::Legacy::EquipmentSlot;
    auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::MobArmorEquipment);
    if (!packet) throw std::runtime_error("Unable to create snapshot armor packet");
    auto& armor = static_cast<MobArmorEquipmentPacket&>(*packet);
    armor.mRuntimeId = runtime;
    armor.mHead  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Head));
    armor.mTorso = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Torso));
    armor.mLegs  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Legs));
    armor.mFeet  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Feet));
    armor.mBody  = NetworkItemStackDescriptor(actor.getEquippedSlot(Slot::Body));
    out.push_back(encode(armor));
}

GameType replayGameType(LayeredAbilities const& abilities) {
    if (abilities.getBool(AbilitiesIndex::NoClip)) return GameType::Spectator;
    if (abilities.getBool(AbilitiesIndex::Instabuild)) return GameType::Creative;
    if (abilities.getBool(AbilitiesIndex::Build) || abilities.getBool(AbilitiesIndex::Mine)) return GameType::Survival;
    for (auto const& layer : *abilities.mLayers) {
        for (auto const& ability : *layer.mAbilities) {
            if (ability.mType == Ability::Type::Bool && ability.mValue->mBoolVal) return GameType::Adventure;
        }
    }
    return static_cast<GameType>(core::protocol::resolvePlayerGameType(5, replayDefaultGameType.load()));
}

template <class PlayerPacket>
void sanitizeReplayPlayer(PlayerPacket& player) {
    if (player.mPlayerGameType != GameType::Default && player.mPlayerGameType != GameType::Undefined) return;
    if constexpr (requires { player.mAbilities; }) {
        player.mPlayerGameType = replayGameType(*player.mAbilities);
    } else {
        LayeredAbilities abilities;
        player.mAbilitiesData->fillIn(abilities);
        player.mPlayerGameType = replayGameType(abilities);
    }
}

template <class RemotePlayer>
void repairReplayNametag(RemotePlayer& player, std::string_view name) {
    if (player.getNameTag().empty()) {
        player.setNameTag(core::protocol::resolveSpawnPlayerName(name, player.getOrCreateUniqueID().rawID));
    }
    static_assert(static_cast<uint32_t>(ActorFlags::CanShowName) == core::protocol::kActorFlagCanShowNametag);
    static_assert(static_cast<uint32_t>(ActorFlags::AlwaysShowName) == core::protocol::kActorFlagAlwaysShowNametag);
    compat::setActorStatusFlag(player, ActorFlags::CanShowName, true);
    compat::setActorStatusFlag(player, ActorFlags::AlwaysShowName, true);
}

using SkinCache = core::protocol::ReplaySkinCache<std::shared_ptr<SerializedSkinRef>>;

// Only the game thread accesses entries. Detach on reset so a dispatch in progress cannot
// publish its batch into the next world, and never hold a lock across native callbacks.
std::mutex                 skinCacheMutex;
WorldGuard                 skinCacheGuard;
// Release native references at session boundaries, never during process teardown.
auto& skinCache = *new std::shared_ptr<SkinCache>();

std::shared_ptr<SkinCache> replaySkins(WorldGuard guard) {
    std::lock_guard lock(skinCacheMutex);
    if (!skinCache || skinCacheGuard != guard) {
        skinCache      = std::make_shared<SkinCache>();
        skinCacheGuard = guard;
    }
    return skinCache;
}

LocalPlayer* replayLocalAfterDispatch(WorldGuard guard, std::shared_ptr<SkinCache> const& cache) {
    auto* player = local();
    std::lock_guard lock(skinCacheMutex);
    return skinCacheGuard == guard && skinCache == cache ? player : nullptr;
}

core::protocol::PlayerUuid skinKey(mce::UUID const& uuid) {
    return std::bit_cast<core::protocol::PlayerUuid>(uuid);
}

void stageReplaySkin(SkinCache& cache, SkinCache::Batch& batch, mce::UUID const& uuid, SerializedSkinRef const& skin) {
    // The native reference supports copy assignment but has no exported copy constructor.
    auto saved = std::make_shared<SerializedSkinRef>();
    *saved     = skin;
    cache.stageAdd(batch, skinKey(uuid), std::move(saved));
}

bool hasUsableReplaySkin(SerializedSkinRef const& skin) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    return core::protocol::isValidSkinRgbaDimensions(image.mWidth, image.mHeight, image.mImageBytes.size());
}

void trustReplaySkin(SerializedSkinRef& skin) {
    if (!skin.mSkinImpl) return;
    skin.mSkinImpl->mObject.mIsPrimaryUser = false;
    skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
}

void applyReplaySkin(Player& player, SerializedSkinRef const& skin) {
    if (!hasUsableReplaySkin(skin)) return;
    player.updateSkin(skin, static_cast<int>(player.getClientSubId()));
    player.mFirstPersonAnimationComponent.reset();
}

void applyListedSkin(Level& level, Player& player, mce::UUID const& uuid, SkinCache const& cache) {
    auto const& entries = level.getPlayerList();
    auto const  entry   = entries.find(uuid);
    if (entry != entries.end() && hasUsableReplaySkin(*entry->second.mSkin)) {
        applyReplaySkin(player, *entry->second.mSkin);
    } else if (auto const* cached = cache.find(skinKey(uuid))) {
        applyReplaySkin(player, **cached);
    }
}

template <class List>
std::vector<mce::UUID> sanitizeReplayList(List& list, SkinCache& cache, SkinCache::Batch& batch) {
    std::vector<mce::UUID> added;
    auto prepare = [&](auto& entry) {
        auto& skin = *entry.mSkin;
        if (!hasUsableReplaySkin(skin)) {
            if (auto const* cached = cache.resolveFallback(skinKey(*entry.mUUID), batch)) {
                skin = **cached;
            } else {
                skin = compat::createTrustedDefaultSkin();
                if (!hasUsableReplaySkin(skin)) return;
            }
        }
        trustReplaySkin(skin);
        stageReplaySkin(cache, batch, *entry.mUUID, skin);
        added.push_back(*entry.mUUID);
    };
    if constexpr (requires { list.mAction; }) {
        for (auto& entry : *list.mEntries) {
            if (list.mAction == PlayerListPacketType::Add) prepare(entry);
            else if (list.mAction == PlayerListPacketType::Remove) cache.stageRemove(batch, skinKey(*entry.mUUID));
        }
    } else {
        for (auto& entry : *list.mEntries) {
            std::visit([&](auto& value) {
                if (value.mAction == PlayerListPacketType::Remove) {
                    cache.stageRemove(batch, skinKey(*value.mUUID));
                } else if constexpr (requires { value.mSkin; }) {
                    if (value.mAction == PlayerListPacketType::Add) prepare(value);
                }
            }, entry);
        }
    }
    return added;
}

template <class Saved>
bool needsMapPixels(Saved& saved) {
    if constexpr (requires { saved.getPixels(); }) return saved.getPixels().size() == 0;
    else return saved.mPixels->empty();
}

template <class Map>
void restoreReplayMap(Level& level, Map& map, bool afterDispatch) {
    if (map.mMapPixels->empty()) return;
    auto restore = [&](ActorUniqueID const& id) {
        auto* saved = level.getMapSavedData(id);
        if (!saved) {
            saved = &level.createMapSavedData(
                id, map.mMapOrigin, makeDimensionType(static_cast<int>(map.mDimension)), static_cast<int>(map.mScale)
            );
        }
        if (afterDispatch && needsMapPixels(*saved)) map.applyToMap(*saved, false);
    };
    if constexpr (requires { map.mMapIds; }) {
        for (auto const& id : *map.mMapIds) restore(id);
    } else {
        restore(*map.mMapId);
        for (auto const& id : *map.mCreationMapIds) restore(id);
    }
}

std::shared_ptr<::Packet> decode(MinecraftPacketIds id, std::string_view bytes) {
    auto                 p = MinecraftPackets::createPacket(id);
    ReadOnlyBinaryStream in(bytes, false);
    if (!p || p->getId() != id || !p->read(in) || !in.ensureReadCompleted()) return {};
    return p;
}
struct Synthetic {
    void const* old;
    explicit Synthetic(void const* p) : old(std::exchange(Context::syntheticPacket, p)) {}
    ~Synthetic() { Context::syntheticPacket = old; }
};
Status dispatch(Context& c, std::shared_ptr<::Packet> packet) {
    if (!packet) return invalid(__func__);
    auto* handler = c.networkHandler;
    if (!handler || !packet->mHandler) return unavailable(__func__);
    Synthetic scope(packet.get());
    packet->mHandler->handle(handler->mServerGuid.get(), *handler, packet);
    return okStatus();
}
ActorKey keyOf(Actor& a) { return {a.getOrCreateUniqueID().rawID, static_cast<uint64_t>(a.getRuntimeID().rawID)}; }
Actor*   resolve(ActorKey k) {
    auto* p = local();
    auto* a = keyOf(*p) == k ? p : p->getLevel().fetchEntity(ActorUniqueID{k.uniqueId}, false);
    return a && a->getDimensionId() == p->getDimensionId() && keyOf(*a) == k ? a : nullptr;
}
} // namespace
#define WORLD_GUARD()                                                                                                  \
    if (auto problem = check(c, g, __func__); problem.code != ErrorCode::None) return problem
Result<SerializedColumn> serializeColumn(Context& c, WorldGuard g, ColumnKey k, bool persistent) try {
    WORLD_GUARD();
    auto ref = column(k);
    if (!stateOf(ref).ready()) return busy(__func__);
    auto&       chunk       = *ref;
    auto const& subChunks   = *chunk.mSubChunks;
    auto        air         = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    auto        saveContext = SaveContextFactory::createNetworkSaveContext();
    if (!air || !saveContext || subChunks.empty()) return unavailable(__func__);
    ChunkPos pos{k.first, k.second};
    auto     dimension          = local()->getDimensionId();
    int      dimensionMinHeight = local()->getDimension().mHeightRange->mMin;
    auto     levelBase          = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
    if (!levelBase) return failed(__func__);
    auto level             = std::static_pointer_cast<LevelChunkPacket>(std::move(levelBase));
    level->mPos            = pos;
    level->mDimensionId    = dimension;
    level->mCacheEnabled   = false;
    level->mSubChunksCount = 0;
    [](auto& pkt) {
        if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
            pkt.mClientNeedsToRequestSubchunks = true;
        }
    }(*level);
    level->mClientRequestSubChunkLimit = -1;
    level->mCacheMetadata->clear();

    BinaryStream     levelPayload;
    VarIntDataOutput levelOutput(levelPayload);
    chunk.serializeBiomes(levelOutput);
    if (!chunk.serializeBorderBlocks(levelOutput)) levelOutput.writeByte(0);
    level->mSerializedChunk = std::move(levelPayload.mBuffer);

    auto subChunkBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!subChunkBase) return failed(__func__);
    auto      subChunkPacket   = std::static_pointer_cast<SubChunkPacket>(std::move(subChunkBase));
    int const minimumSubChunkY = dimensionMinHeight / 16;

    subChunkPacket->mCacheEnabled  = false;
    subChunkPacket->mDimensionType = dimension;
    subChunkPacket->mCenterPos     = SubChunkPos{pos.x, minimumSubChunkY, pos.z};
    subChunkPacket->mSubChunkData->clear();
    subChunkPacket->mSubChunkData->reserve(subChunks.size());

    for (size_t index = 0; index < subChunks.size(); ++index) {
        auto const& subChunk        = subChunks[index];
        int const   actualAbsoluteY = static_cast<int>(static_cast<schar>(subChunk.mAbsoluteIndex));


        if (subChunk.isPlaceHolderSubChunk()) continue;
        if (subChunk.mSubChunkState != SubChunk::SubChunkState::Normal
            && subChunk.mSubChunkState != SubChunk::SubChunkState::RequestFinished
            && subChunk.mSubChunkState != SubChunk::SubChunkState::ProcessedSubChunk) {
            return busy(__func__);
        }

        int const relativeY = actualAbsoluteY - minimumSubChunkY;
        if (!std::in_range<schar>(relativeY)) return invalid(__func__);
        BinaryStream   serializedSubChunk;
        constexpr bool optionalBlobId =
            !std::is_integral_v<std::remove_cvref_t<decltype(SubChunkPacket::SubChunkPacketData::mBlobId)>>;
        bool const allAir = !optionalBlobId && subChunk.isUniform(*air);

        if (!allAir) {

            VarIntDataOutput subChunkOutput(serializedSubChunk);
            subChunk.serialize(subChunkOutput, false);
        }

        {
            VarIntDataOutput blockActorOutput(serializedSubChunk);
            chunk.serializeBlockEntitiesForSubChunk(
                blockActorOutput,
                SubChunkPos{pos.x, actualAbsoluteY, pos.z},
                *saveContext
            );
        }

        SubChunkPacket::SubChunkPosOffset offset{};
        offset.mX             = 0;
        offset.mY             = static_cast<schar>(relativeY);
        offset.mZ             = 0;
        auto const resultFlag = allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                       : SubChunkPacket::SubChunkRequestResult::Success;
        subChunkPacket->mSubChunkData->emplace_back(offset, resultFlag);
        auto& data               = subChunkPacket->mSubChunkData->back();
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
    SerializedColumn out;
    out.level = encode(*level);
    if (!subChunkPacket->mSubChunkData->empty()) out.subs.push_back(encode(*subChunkPacket));
    if (persistent)
        out.persistentChunk =
            encodePersistentColumnFromPackets(pos, g.dimensionId, minimumSubChunkY, *level, *subChunkPacket);
    if (!stateOf(ref).ready() || column(k) != ref) return busy(__func__);
    if ((persistent && out.persistentChunk.empty()) || !out.validFor(g.dimensionId, k.first, k.second))
        return failed(__func__);
    return out;
} catch (...) {
    return failed(__func__);
}
Result<bool> isWorldReady(Context& c, WorldGuard g) {
    WORLD_GUARD();
    return client::sessionState(c).worldReady;
}
Result<ColumnState> readColumnState(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    if (!local()->getDimension().mChunkSource) return unavailable(__func__);
    return stateOf(column(k));
}
Result<std::vector<ColumnKey>> enumerateLoadedColumns(Context& c, WorldGuard g, ColumnKey center, int32_t radius) {
    WORLD_GUARD();
    if (radius < 0) return invalid(__func__);
    auto& source = local()->getDimension().mChunkSource;
    if (!source) return unavailable(__func__);
    std::vector<ColumnKey> out;
    for (auto const& [pos, weak] : source->getStorage())
        if (std::abs(int64_t(pos.x) - center.first) <= radius && std::abs(int64_t(pos.z) - center.second) <= radius
            && stateOf(weak.lock()).ready())
            out.emplace_back(pos.x, pos.z);
    return out;
}
Result<ColumnLease> retainColumn(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    auto chunk = column(k);
    if (!stateOf(chunk).ready()) return busy(__func__);
    ColumnLease lease{c.ticket(), g, k};
    c.leases.emplace(lease.id.sequence, std::make_pair(lease, std::move(chunk)));
    return lease;
}
Status releaseColumn(Context& c, ColumnLease const& lease) {
    if (!c.onOwner()) return wrongThread(__func__);
    if (lease.id.generation != c.generation || lease.guard.generation != c.generation || !lease.id.sequence
        || lease.id.sequence > c.sequence)
        return invalid(__func__);
    auto it = c.leases.find(lease.id.sequence);
    if (it != c.leases.end()) {
        auto& old = it->second.first;
        if (old.guard != lease.guard || old.key != lease.key) return invalid(__func__);
        c.leases.erase(it);
    }
    return okStatus();
}
Result<std::string> serializeItemRegistry(Context& c, WorldGuard g) try {
    WORLD_GUARD();
    auto p = MinecraftPackets::createPacket(MinecraftPacketIds::ItemRegistryPacket);
    if (!p || p->getId() != MinecraftPacketIds::ItemRegistryPacket) return unavailable(__func__);
    auto& items = *static_cast<ItemRegistryPacket&>(*p).mItems;
    items       = ItemData::fromItemRegistry(local()->getLevel().getItemRegistry());
    if (items.empty()) return failed(__func__);
    auto body = encode(*p).payload;
    if (!decode(p->getId(), body)) return failed(__func__);
    return body;
} catch (...) {
    return failed(__func__);
}
namespace {
struct ActorKeyHash {
    size_t operator()(ActorKey key) const noexcept {
        return static_cast<uint64_t>(key.uniqueId) ^ std::rotl(key.runtimeId, 32);
    }
};

void visitWorldActors(LocalPlayer& p, auto&& visit) {
    auto add = [&](Actor* a) {
        if (a && a->getDimensionId() == p.getDimensionId()) visit(*a, keyOf(*a));
    };
    add(&p);
    for (auto* a : p.getLevel().getRuntimeActorList()) add(a);
    p.getLevel().forEachPlayer([&](Player& player) {
        add(&player);
        return true;
    });
}

ActorState buildActorState(Actor& a, ActorKey k, WorldGuard g, ActorDetail detail) {
    auto       t = readLiveActorTransform(a);
    ActorState s{
        k.uniqueId,
        k.runtimeId,
        g.dimensionId,
        a.getTypeName(),
        a.getNameTag(),
        {t.position.x, t.position.y, t.position.z},
        t.rotation.y,
        t.rotation.x,
        t.headYaw,
        a.isPlayer(),
        a.isOnGround(),
        t.bodyYaw,
        a.isAlive(),
        {}
    };
    if (detail == ActorDetail::WithSpawn) {
        auto spawn = a.tryCreateAddActorPacket();
        if (a.isPlayer()) {
            auto& player = static_cast<Player&>(a);
            if (!spawn || spawn->getId() != MinecraftPacketIds::AddPlayer)
                spawn = std::make_unique<AddPlayerPacket>(player);
            auto& addPlayer = static_cast<AddPlayerPacket&>(*spawn);
            auto& level = player.getLevel();
            addPlayer.mPlayerGameType = static_cast<GameType>(core::protocol::resolvePlayerGameType(
                static_cast<int32_t>(player.getPlayerGameType()), static_cast<int32_t>(level.getDefaultGameType())
            ));
        }
        if (spawn) {
            syncAddActorPacketTransform(*spawn, a);
            s.spawnPacket = encode(*spawn);
        }
    }
    return s;
}
} // namespace
Result<std::vector<ActorKey>> enumerateActors(Context& c, WorldGuard g) {
    WORLD_GUARD();
    std::vector<ActorKey>       out;
    std::unordered_set<int64_t> seen;
    visitWorldActors(*local(), [&](Actor&, ActorKey k) {
        if (seen.insert(k.uniqueId).second) out.push_back(k);
    });
    return out;
}
Result<ActorCaptureBatch> captureActorStates(Context& c, WorldGuard g, ActorCaptureOptions const& options) try {
    WORLD_GUARD();
    ActorCaptureBatch out;
    auto*             p       = local();
    auto const        exclude = options.excludeActor;
    std::unordered_set<ActorKey, ActorKeyHash> known(options.knownActors.begin(), options.knownActors.end());
    std::unordered_set<int64_t>  seenUniqueIds;
    std::unordered_set<uint64_t> seenRuntimeIds;
    seenUniqueIds.reserve(known.size());
    seenRuntimeIds.reserve(known.size());
    out.actors.reserve(known.size());
    visitWorldActors(*p, [&](Actor& a, ActorKey k) {
        if (!k.uniqueId || !k.runtimeId || seenUniqueIds.contains(k.uniqueId) || seenRuntimeIds.contains(k.runtimeId))
            return;
        if (dimensionIdValue(a.getDimensionId()) != g.dimensionId || resolve(k) != &a) return;
        seenUniqueIds.insert(k.uniqueId);
        seenRuntimeIds.insert(k.runtimeId);
        bool const captureLocal = options.includeLocalActor && &a == p;
        if ((exclude.uniqueId || exclude.runtimeId)
            && (k.uniqueId == exclude.uniqueId || k.runtimeId == exclude.runtimeId)) {
            if (captureLocal) out.localActor = buildActorState(a, k, g, options.localDetail);
            return;
        }
        auto const detail     = known.contains(k) ? ActorDetail::Pose : options.unknownDetail;
        bool const localSpawn = captureLocal && options.localDetail == ActorDetail::WithSpawn;
        auto       state      = buildActorState(a, k, g, localSpawn ? ActorDetail::WithSpawn : detail);
        if (captureLocal) {
            out.localActor = state;
            if (options.localDetail == ActorDetail::Pose) out.localActor->spawnPacket.reset();
            if (detail == ActorDetail::Pose) state.spawnPacket.reset();
        }
        out.actors.push_back(std::move(state));
    });
    return out;
} catch (...) {
    return failed(__func__);
}
Result<std::optional<ActorState>> readActorState(Context& c, WorldGuard g, ActorKey k, ActorDetail detail) try {
    WORLD_GUARD();
    auto* a = resolve(k);
    if (!a) return std::optional<ActorState>{};
    return std::optional{buildActorState(*a, k, g, detail)};
} catch (...) {
    return failed(__func__);
}
Result<std::optional<ActorState>> readLocalActor(Context& c, WorldGuard g, ActorDetail d) {
    WORLD_GUARD();
    return readActorState(c, g, keyOf(*local()), d);
}
Result<std::vector<Packet>> readInventoryAndHud(Context& c, WorldGuard g, ActorKey k) try {
    WORLD_GUARD();
    auto* a = resolve(k);
    if (!a || !a->isPlayer()) return invalid(__func__);
    auto&               p = static_cast<Player&>(*a);
    std::vector<Packet> out;
    for (int i = 0; i < 36; ++i)
        out.push_back(encode(*makeHudSlotPacket(ContainerID::Inventory, i, p.getInventory().getItem(i))));
    for (int i = 0; i < 4; ++i)
        out.push_back(encode(
            *makeHudSlotPacket(ContainerID::Armor, i, p.getArmor(static_cast<SharedTypes::Legacy::ArmorSlot>(i)))
        ));
    out.push_back(encode(*makeHudSlotPacket(ContainerID::Offhand, 0, p.getOffhandSlot())));
    PlayerHotbarPacket bar;
    bar.mSelectedSlot     = p.getSelectedItemSlot();
    bar.mShouldSelectSlot = true;
    bar.mContainerId      = ContainerID::Inventory;
    out.push_back(encode(bar));
    out.push_back(encode(*makeHudAttributePacket(p, p.getRuntimeID())));
    appendEquipment(out, p);
    if (&p == local()) {
        // The snapshot appends this batch after all spawns and remaps local references together.
        auto actors = enumerateActors(c, g);
        if (auto error = errorOf(actors)) return *error;
        for (auto const& key : std::get<0>(actors)) {
            if (key.uniqueId == k.uniqueId) continue;
            auto* actor = resolve(key);
            if (!actor || !actor->isAlive()) continue;
            if (!actor->isPlayer() && (!actor->hasCategory(ActorCategory::Mob) || !actor->tryCreateAddActorPacket()))
                continue;
            appendEquipment(out, *actor);
        }
    }
    return out;
} catch (...) {
    return failed(__func__);
}
Result<PersistentUpdates> readPersistentUpdates(Context& c, WorldGuard g, uint16_t id, std::string_view payload) try {
    WORLD_GUARD();
    auto type = static_cast<MinecraftPacketIds>(id);
    switch (type) {
    case MinecraftPacketIds::UpdateBlock:
    case MinecraftPacketIds::UpdateBlockSynced:
    case MinecraftPacketIds::UpdateSubChunkBlocks:
    case MinecraftPacketIds::PlayerEquipment:
    case MinecraftPacketIds::MobArmorEquipment:
        break;
    default:
        return PersistentUpdates{};
    }
    auto p = decode(type, payload);
    if (!p) return invalid(__func__);
    PersistentUpdates out;
    auto&             l = local()->getLevel();
    appendPersistentBlockUpdates(*p, l, out.blocks);
    appendPersistentItemUpdates(*p, l, out.items);
    return out;
} catch (...) {
    return failed(__func__);
}
Status applyPersistentBlockUpdates(
    Context&                                                  c,
    WorldGuard                                                g,
    std::span<core::format::PersistentBlockUpdateEntry const> entries
) try {
    WORLD_GUARD();
    auto& source = local()->getDimensionBlockSource();
    auto  change = []<typename T = BlockChangeContext>() {
        if constexpr (requires { T::structureChange(); }) return T::structureChange();
        else {
            T ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();
    for (auto& e : entries) {
        auto tag = CompoundTag::fromBinaryNbt(e.blockNbt, true);
        if (!tag || e.layer > 1) return invalid(__func__);
        auto [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
        if (state != BlockSerializationUtils::NBTState::Success || !block) return failed(__func__);
        BlockPos pos{e.x, e.y, e.z};
        if (!(e.layer ? source.setExtraBlock(pos, *block, 3) : source.setBlock(pos, *block, 3, nullptr, change)))
            return failed(__func__);
    }
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status applyPersistentItemUpdate(Context& c, WorldGuard g, core::format::PersistentItemUpdateEntry const& e) try {
    WORLD_GUARD();
    auto& l = local()->getLevel();
    auto* a = e.actorUniqueId ? l.fetchEntity(ActorUniqueID{e.actorUniqueId}, false)
                              : l.getRuntimeEntity(ActorRuntimeID{e.actorRuntimeId}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()
        || (e.actorRuntimeId && keyOf(*a).runtimeId != e.actorRuntimeId))
        return stale(__func__);
    if (!putItem(l, a, e)) return failed(__func__);
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status applyEntityMoveSample(Context& c, WorldGuard g, core::format::EntityMoveSample const& s) {
    WORLD_GUARD();
    auto* a = local()->getLevel().fetchEntity(ActorUniqueID{s.actorUniqueId}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()) return stale(__func__);
    if (!finite({s.x, s.y, s.z}) || !finite({s.pitch, s.yaw, s.headYaw}) || !std::isfinite(s.bodyYaw))
        return invalid(__func__);
    auto prev = a->getPosition();
    pinMotion(*a, {s.x, s.y, s.z}, prev, {s.pitch, s.yaw}, s.headYaw, s.bodyYaw, compat::isActorRiding(*a));
    return okStatus();
}
Status resetEntityInterpolation(Context& c, WorldGuard g, uint64_t id) {
    WORLD_GUARD();
    auto& l = local()->getLevel();
    auto* a = l.getRuntimeEntity(ActorRuntimeID{id}, false);
    if (!a || a->getDimensionId() != local()->getDimensionId()) return stale(__func__);
    auto strict = l.fetchStrictEntity(a->getOrCreateUniqueID(), false);
    auto entity = *strict.mEntity;
    if (!entity.isNull()) visuals::removeReplayEntityPose({strict.mRegistryId, entity.mRawId});
    auto& parts                              = a->mBuiltInComponents;
    parts->mStateVectorComponent->mPosPrev   = a->getPosition();
    parts->mActorRotationComponent->mRotPrev = a->getRotation();
    if (auto i = a->getEntityContext().tryGetComponent<MovementInterpolatorComponent>()) {
        *i->mPos          = a->getPosition();
        *i->mRot          = a->getRotation();
        i->mPositionSteps = 0;
        i->mRotationSteps = 0;
        i->mHeadYawSteps  = 0;
    }
    a->getEntityContext().removeComponent<MovementWasCorrectedComponent>();
    return okStatus();
}
Status holdItemUseBetweenTicks(Context& c, WorldGuard g) {
    WORLD_GUARD();
    decltype(c.itemUse) next;
    local()->getLevel().forEachPlayer([&](Player& a) {
        if (&a != local() && a.getDimensionId() == local()->getDimensionId())
            if (auto use = a.getEntityContext().tryGetComponent<ItemInUseComponent>()) {
                auto id       = keyOf(a).uniqueId;
                auto item     = use->mItem.get().get();
                int& duration = use->mDuration;
                if (auto it = c.itemUse.find(id); it != c.itemUse.end() && it->second.first == item)
                    duration = std::max(duration, it->second.second);
                next[id] = {item, duration};
            }
        return true;
    });
    c.itemUse.swap(next);
    return okStatus();
}
Result<DimensionProfile> readDimensionProfile(Context& c, WorldGuard g) {
    WORLD_GUARD();
    auto& dim = local()->getDimension();
    auto  lo = int32_t(dim.mHeightRange->mMin), hi = int32_t(dim.mHeightRange->mMax);
    if (!core::protocol::DimensionHeightBounds::validRange(lo, hi)) return unavailable(__func__);
    DimensionProfile result{
        g.dimensionId,
        *dim.mName,
        {lo, hi, g.dimensionId >= kFirstCustomDimensionId, false}
    };
    auto& defs = local()->getLevel().getDimensionManager().mDimensionDefinitionGroup->mDimensionDefinitions.get();
    if (auto it = defs.find(result.name); it != defs.end())
        result.generatorType = static_cast<int>(static_cast<GeneratorType>(it->second.mGeneratorType));
    return result;
}
Result<std::optional<std::string>> readDimensionDefinitions(Context& c, WorldGuard g) try {
    WORLD_GUARD();
    auto p = MinecraftPackets::createPacket(MinecraftPacketIds::DimensionDataPacket);
    if (!p) return unavailable(__func__);
    auto& defs = static_cast<DimensionDataPacket&>(*p).mDimensionDefinitionGroup->mDimensionDefinitions.get();
    for (auto& [key, d] :
         local()->getLevel().getDimensionManager().mDimensionDefinitionGroup->mDimensionDefinitions.get()) {
        if ([](auto const& def) {
                if constexpr (requires { def.mDimensionType; })
                    return dimensionIdValue(*def.mDimensionType) >= kFirstCustomDimensionId;
                else return true;
            }(d))
            defs.emplace(key, d);
    }
    if (defs.empty()) return std::optional<std::string>{};
    auto body = encode(*p).payload;
    if (body.empty()) return failed(__func__);
    return std::optional{std::move(body)};
} catch (...) {
    return failed(__func__);
}
namespace {
template <class Manager>
Status writeDimension(Manager& mgr, DimensionProfile const& p, bool registration) {
    if constexpr (requires {
                      mgr.mDimensionNameIdStore;
                      mgr._registerCustomDimensionWithFactory(p.name, makeDimensionType(p.dimensionId));
                  }) {
        if (p.dimensionId < kFirstCustomDimensionId || p.dimensionId >= UINT16_MAX || p.name.empty()
            || !core::protocol::DimensionHeightBounds::validRange(p.bounds.minY, p.bounds.maxY)
            || !core::replay::isValidRecordedHeightRange(p.bounds.minY, p.bounds.maxY))
            return invalid(__func__);
        auto* store = resolveDimensionNameIdStore(mgr.mDimensionNameIdStore.get().get());
        if (!store) return unavailable(__func__);
        auto& names = store->mNameIdMap;
        auto  id    = DimensionIdType{static_cast<uint16_t>(p.dimensionId)};
        auto  n     = names.mRight.find(p.name);
        auto  i     = names.mLeft.find(id);
        if ((n != names.mRight.end() && dimensionIdValue(n->second) != p.dimensionId)
            || (i != names.mLeft.end() && i->second != p.name))
            return invalid(__func__);
        auto& defs = mgr.mDimensionDefinitionGroup->mDimensionDefinitions.get();
        auto  it   = defs.find(p.name);
        for (auto const& [name, d] : defs) {
            if constexpr (requires { d.mDimensionType; })
                if ((name == p.name) != (dimensionIdValue(*d.mDimensionType) == p.dimensionId))
                    return invalid(__func__);
        }
        if (it != defs.end()) {
            auto range = extractDimensionDefinitionHeightRange(it->second);
            if (!range || range->minimum != p.bounds.minY || range->maximum != p.bounds.maxY) return invalid(__func__);
        } else {
            if (registration) return invalid(__func__);
            typename std::remove_reference_t<decltype(defs)>::mapped_type def{};
            applyDimensionDefinitionFields(def, p);
            defs.emplace(p.name, std::move(def));
        }
        if (!registration || (n != names.mRight.end() && i != names.mLeft.end())) return okStatus();
        bool addedName = false;
        bool addedId   = false;
        try {
            addedName = names.mRight.emplace(p.name, id).second;
            addedId   = names.mLeft.emplace(id, p.name).second;
            mgr._registerCustomDimensionWithFactory(p.name, makeDimensionType(p.dimensionId));
        } catch (...) {
            if (addedName) names.mRight.erase(p.name);
            if (addedId) names.mLeft.erase(id);
            return failed(__func__);
        }
        if (dimensionIdValue(store->mNextCustomId) <= p.dimensionId && p.dimensionId < dimensionIdValue(store->mMaxId))
            store->mNextCustomId = DimensionIdType{static_cast<uint16_t>(p.dimensionId + 1)};
        return okStatus();
    } else return unavailable(__func__);
}
} // namespace
Status installDimensionDefinition(Context& c, WorldGuard g, DimensionProfile const& p) {
    WORLD_GUARD();
    return writeDimension(local()->getLevel().getDimensionManager(), p, false);
}
Status registerDimension(Context& c, WorldGuard g, DimensionProfile const& p) {
    WORLD_GUARD();
    return writeDimension(local()->getLevel().getDimensionManager(), p, true);
}
Status launchReplayWorld(Context& c, LaunchWorldRequest const& r) try {
    if (!c.onOwner()) return wrongThread(__func__);
    auto ci    = clientInstance();
    auto model = c.screenModel.lock();
    if (!ci || !model) return unavailable(__func__);
    if (ci->isWorldActive() || ci->hasLevel() || !ci->isLeaveGameDone()
        || ci->getMinecraftGame_DEPRECATED().getServerInstance())
        return busy(__func__);
    auto id = r.levelId.empty() ? core::replay::createReplayWorldId() : r.levelId;
    if (!core::replay::isReplayWorldId(id)) return invalid(__func__);
    LevelSettings settings;
    settings.mGameType                  = GameType::Spectator;
    settings.mForceGameType             = true;
    settings.mGenerator                 = r.voidGenerator ? GeneratorType::Void : GeneratorType::Flat;
    settings.mImmutableWorld            = true;
    settings.mMultiplayerGameIntent     = false;
    settings.mLANBroadcastIntent        = false;
    settings.mDisablePlayerInteractions = true;
    settings.mDefaultSpawn              = BlockPos(r.spawnX, r.spawnY, r.spawnZ);
    settings.mTime                      = r.worldTime;
    settings.mSeed->mValue              = static_cast<uint64_t>(r.seed);
    settings.mDaylightCycle             = DaylightCycle::LockTime;
    compat::lockReplayWorldGameRules(*settings.mGameRules);
    c.launch = {NativeProgress::Pending, id, {}};
    model->startLocalServerAsync(id, r.worldName.empty() ? "Playback Replay" : r.worldName, settings);
    return okStatus();
} catch (...) {
    c.launch.progress = NativeProgress::Failed;
    c.launch.error    = "Native launch failed";
    return failed(__func__);
}
Result<LaunchStatus> launchStatus(Context& c) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto s = client::sessionState(c);
    if (s.worldReady && s.levelId == c.launch.levelId && !s.levelId.empty()) c.launch.progress = NativeProgress::Ready;
    return c.launch;
}
Status leaveReplayWorld(Context& c, WorldGuard g) {
    WORLD_GUARD();
    auto id = local()->getLevel().getLevelId();
    if (id != c.launch.levelId || !core::replay::isReplayWorldId(id)) return invalid(__func__);
    restorePresentation(c);
    clientInstance()->requestLeaveGameAsync();
    return okStatus();
}
Status deleteReplayWorld(Context& c, std::string_view id) try {
    if (!c.onOwner()) return wrongThread(__func__);
    if (!core::replay::isReplayWorldId(id)) return invalid(__func__);
    auto s = client::sessionState(c);
    if (s.levelId == id || !s.leaveDone || s.inWorld
        || (c.launch.progress == NativeProgress::Pending && c.launch.levelId == id))
        return busy(__func__);
    if (c.worldsRoot.empty()) return unavailable(__func__);
    auto root = std::filesystem::canonical(c.worldsRoot);
    auto path = root / std::string(id);
    if (std::filesystem::weakly_canonical(path).parent_path() != root || std::filesystem::is_symlink(path))
        return invalid(__func__);
    std::filesystem::remove_all(path);
    if (c.launch.levelId == id) c.launch = {};
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status changeDimension(Context& c, WorldGuard g, DimensionChangeRequest const& r) {
    WORLD_GUARD();
    if (!finite(r.spawnPos)) return invalid(__func__);
    auto t = teleportServer(c, g, r.targetDimensionId, r.spawnPos, 0, 0, [&c](Status status) {
        if (auto* e = errorOf(status)) {
            c.transition.progress = NativeProgress::Failed;
            c.transition.error    = e->reason;
        } else c.transition.progress = NativeProgress::Ready;
    });
    if (auto* e = errorOf(t)) return *e;
    c.transition              = {NativeProgress::Pending, g.sessionId, r.targetDimensionId, false, {}};
    c.transitionTargetSession = g.dimensionId == r.targetDimensionId ? g.sessionId : 0;
    return okStatus();
}
Result<DimensionStatus> dimensionStatus(Context& c) {
    if (!c.onOwner()) return wrongThread(__func__);
    auto status          = c.transition;
    status.waitingForAck = client::sessionState(c).waitingForDimensionAck;
    return status;
}
Status retryDimensionChangeAck(Context& c, WorldGuard g) {
    WORLD_GUARD();
    if (c.transition.progress == NativeProgress::Idle || c.transition.progress == NativeProgress::Failed
        || c.transitionTargetSession != g.sessionId || c.transition.targetDimensionId != g.dimensionId
        || !client::sessionState(c).waitingForDimensionAck)
        return stale(__func__);
    PlayerActionPacket ack{};
    ack.mAction    = PlayerActionType::ChangeDimensionAck;
    ack.mRuntimeId = local()->getRuntimeID();
    clientInstance()->getPacketSender().sendToServer(ack);
    return okStatus();
}
Result<WorldSample> sampleWorld(Context& c, WorldGuard g) {
    WORLD_GUARD();
    auto*       p = local();
    auto&       l = p->getLevel();
    auto&       d = p->getDimension();
    WorldSample s;
    s.timeOfDay    = l.getTime();
    auto feet      = p->getFeetPos();
    s.observerFeet = Vec3{feet.x, feet.y, feet.z};
    if (d.mHasWeather && d.mWeather) {
        s.rainLevel      = d.mWeather->mRainLevel;
        s.lightningLevel = d.mWeather->mLightningLevel;
    }
    auto rule = [&](GameRules::GameRulesIndex index) {
        return l.getGameRules().getBool(GameRuleId{{static_cast<int>(index)}}, true);
    };
    s.daylightCycle = rule(GameRules::GameRulesIndex::DoDaylightCycle);
    s.weatherCycle  = rule(GameRules::GameRulesIndex::DoWeatherCycle);
    return s;
}
Result<BlockPickResult> pickBlock(Context& c, WorldGuard g, Vec3 start, Vec3 end) {
    WORLD_GUARD();
    if (!finite(start) || !finite(end)) return invalid(__func__);
    auto dist = std::abs(start.x - end.x) + std::abs(start.y - end.y) + std::abs(start.z - end.z);
    if (!(dist > 0 && dist < 1000000)) return invalid(__func__);
    auto hit = local()->getDimensionBlockSource().clip(
        {start.x, start.y, start.z},
        {end.x, end.y, end.z},
        false,
        ShapeType::Outline,
        int(dist) + 3,
        false,
        false,
        nullptr,
        [](BlockSource const&, Block const&, bool) { return true; },
        false
    );
    if (hit.mType != HitResultType::Tile) return BlockPickResult{};
    return BlockPickResult{
        true,
        hit.mBlock.x,
        hit.mBlock.y,
        hit.mBlock.z,
        hit.mFacing,
        {hit.mPos.x, hit.mPos.y, hit.mPos.z}
    };
}
void setEntityPoseSampler(Context& c, core::replay::EntityPoseSampler sampler) noexcept {
    std::lock_guard lock(c.mutex);
    c.entityPoseSampler = sampler;
}

void setReplayDefaultGameType(Context&, int32_t gameType) noexcept {
    // WorldDriver calls this on archive open, StartGame, lifecycle reset and session release.
    std::lock_guard lock(skinCacheMutex);
    skinCache.reset();
    replayDefaultGameType.store(gameType);
}

Status applyPacket(Context& c, WorldGuard g, uint16_t id, std::string_view payload) try {
    WORLD_GUARD();
    auto type = static_cast<MinecraftPacketIds>(id);
    if (type == MinecraftPacketIds::FullChunkData || type == MinecraftPacketIds::SubChunkPacket)
        return invalid(__func__);
    auto packet = decode(type, payload);
    if (!packet) return invalid(__func__);
    switch (type) {
    case MinecraftPacketIds::AddPlayer: {
        auto& addPlayer = static_cast<AddPlayerPacket&>(*packet);
        sanitizeReplayPlayer(addPlayer);
        auto const runtimeId = *addPlayer.mRuntimeId;
        auto const uuid      = *addPlayer.mUuid;
        auto const name      = *addPlayer.mName;
        auto const cache     = replaySkins(g);
        auto const status    = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        auto& level = self->getLevel();
        if (auto* actor = level.getRuntimeEntity(runtimeId, false); actor && actor->isPlayer()) {
            auto& player = static_cast<Player&>(*actor);
            if (player.getUuid() == uuid) {
                if (&player != self) repairReplayNametag(player, name);
                applyListedSkin(level, player, uuid, *cache);
            }
        }
        return status;
    }
    case MinecraftPacketIds::PlayerList: {
        SkinCache::Batch batch;
        auto const cache  = replaySkins(g);
        auto const added  = sanitizeReplayList(static_cast<PlayerListPacket&>(*packet), *cache, batch);
        auto const status = dispatch(c, std::move(packet));
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        cache->commitBatch(std::move(batch));
        auto& level = self->getLevel();
        for (auto const& uuid : added) {
            if (auto* player = level.getPlayer(uuid)) applyListedSkin(level, *player, uuid, *cache);
        }
        return status;
    }
    case MinecraftPacketIds::PlayerSkin: {
        auto& update = static_cast<PlayerSkinPacket&>(*packet);
        auto& skin   = *update.mSkin;
        if (!hasUsableReplaySkin(skin)) return okStatus();
        trustReplaySkin(skin);
        SkinCache::Batch batch;
        auto const cache = replaySkins(g);
        stageReplaySkin(*cache, batch, *update.mUUID, skin);
        auto const status = dispatch(c, packet);
        if (!isOk(status)) return status;
        WORLD_GUARD();
        auto* self = replayLocalAfterDispatch(g, cache);
        if (!self) return stale(__func__);
        cache->commitBatch(std::move(batch));
        if (auto* player = self->getLevel().getPlayer(*update.mUUID)) applyReplaySkin(*player, skin);
        return status;
    }
    case MinecraftPacketIds::MapData: {
        auto& map = static_cast<ClientboundMapItemDataPacket&>(*packet);
        auto& level = local()->getLevel();
        restoreReplayMap(level, map, false);
        auto status = dispatch(c, packet);
        if (isOk(status)) restoreReplayMap(level, map, true);
        return status;
    }
    default: break;
    }
    return dispatch(c, std::move(packet));
} catch (...) {
    return failed(__func__);
}
Status applyLevelChunk(Context& c, WorldGuard g, std::string_view payload) try {
    WORLD_GUARD();
    auto packet = decode(MinecraftPacketIds::FullChunkData, payload);
    if (!packet) return invalid(__func__);
    auto& level = static_cast<LevelChunkPacket&>(*packet);
    if (level.mCacheEnabled || static_cast<DimensionType const&>(level.mDimensionId) != local()->getDimensionId()
        || level.mSerializedChunk->empty())
        return invalid(__func__);
    return dispatch(c, std::move(packet));
} catch (...) {
    return failed(__func__);
}
Status applySubChunk(Context& c, WorldGuard g, std::string_view payload) try {
    WORLD_GUARD();
    auto packet = decode(MinecraftPacketIds::SubChunkPacket, payload);
    if (!packet) return invalid(__func__);
    auto& sub     = static_cast<SubChunkPacket&>(*packet);
    auto* handler = c.networkHandler;
    if (!handler) return unavailable(__func__);
    if (sub.mCacheEnabled || static_cast<DimensionType const&>(sub.mDimensionType) != local()->getDimensionId()
        || sub.mSubChunkData->empty())
        return invalid(__func__);
    using R = SubChunkPacket::SubChunkRequestResult;
    using S = SubChunk::SubChunkState;
    struct Target {
        std::shared_ptr<LevelChunk>               ref;
        short                                     y;
        SubChunkPacket::SubChunkPacketData const* entry;
    };
    std::vector<Target> targets;
    auto&               center = *sub.mCenterPos;
    for (auto const& entry : *sub.mSubChunkData) {
        auto r = static_cast<R>(entry.mResult);
        if (r != R::Success && r != R::SuccessAllAir) continue;
        auto& offset = *entry.mSubChunkPosOffset;
        auto  x = int64_t(center.x) + offset.mX, y = int64_t(center.y) + offset.mY, z = int64_t(center.z) + offset.mZ;
        if (!std::in_range<int>(x) || !std::in_range<int>(z) || y < -128 || y > 127
            || (r == R::Success && compat::isSerializedSubChunkEmpty(entry)))
            return invalid(__func__);
        auto chunk = column({int(x), int(z)});
        if (!stateOf(chunk).ready()) return busy(__func__);
        auto* sc = chunk->getSubChunk(short(y));
        if (!sc) return busy(__func__);
        switch (static_cast<S>(sc->mSubChunkState)) {
        case S::ReceivedResponseFromServer:
        case S::ProcessingSubChunk:
        case S::WaitingForCacheResponse:
        case S::ProcessedSubChunk:
            return busy(__func__);
        default:
            break;
        }
        targets.push_back({chunk, short(y), &entry});
    }
    auto air = Block::tryGetFromRegistry(BedrockBlockNames::Air());
    if (!air) return unavailable(__func__);
    Synthetic scope(packet.get());
    auto&     region = local()->getDimensionBlockSource();
    for (auto& [chunk, y, entry] : targets) {
        if (!stateOf(chunk).ready()) return failed(__func__);
        auto* sc = chunk->getSubChunk(y);
        if (!sc) return failed(__func__);
        compat::clearBlockEntitiesInSubChunk(*chunk, y, region);
        if (static_cast<R>(entry->mResult) == R::SuccessAllAir) {
            compat::resetSubChunkToAir(sc, &*air);
            compat::touchSubChunkDirtyTicks(*sc);
            if (compat::isSerializedSubChunkEmpty(*entry)) {
                sc->mSubChunkState = S::RequestFinished;
                continue;
            }
        }
        sc->mSubChunkState = S::NeedsRequest;
        handler->_handleSubChunkData(handler->mServerGuid.get(), sub, *entry, local(), true);
    }
    return okStatus();
} catch (...) {
    return failed(__func__);
}
Status notifySubChunkLoaded(Context& c, WorldGuard g, ColumnKey k, int8_t y) {
    WORLD_GUARD();
    auto chunk = column(k);
    if (!stateOf(chunk).ready()) return busy(__func__);
    auto& level  = local()->getLevel();
    auto  packet = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
    if (!packet) return unavailable(__func__);
    auto& sub          = static_cast<SubChunkPacket&>(*packet);
    sub.mDimensionType = local()->getDimensionId();
    sub.mCenterPos     = SubChunkPos{k.first, y, k.second};
    sub.mCacheEnabled  = false;
    sub.mSubChunkData->emplace_back(
        SubChunkPacket::SubChunkPosOffset{},
        SubChunkPacket::SubChunkRequestResult::Success
    );
    level.notifySubChunkRequestManager(sub);
    level.onSubChunkLoaded(*local()->getDimension().mChunkSource, *chunk, y, true);
    return okStatus();
}
Status markChunkDirty(Context& c, WorldGuard g, ColumnKey k) {
    WORLD_GUARD();
    if (!std::in_range<int>(int64_t(k.first) * 16) || !std::in_range<int>(int64_t(k.second) * 16))
        return invalid(__func__);
    auto chunk = column(k);
    if (!stateOf(chunk).ready()) return busy(__func__);
    auto& dim      = local()->getDimension();
    auto* renderer = clientInstance()->getLevelRenderer();
    if (!renderer) return unavailable(__func__);
    auto coordinator = renderer->getRenderChunkCoordinator(dim.getDimensionId());
    if (!coordinator) return busy(__func__);
    BlockPos low{k.first * 16, dim.mHeightRange->mMin, k.second * 16},
        high{low.x + 15, dim.mHeightRange->mMax - 1, low.z + 15};
    chunk->recomputeHeightMap(false);
    compat::fireBlockSourceAreaChanged(local()->getDimensionBlockSource(), low, high);
    coordinator->_setDirty(low, high, true, true, false);
    return okStatus();
}
#undef WORLD_GUARD
} // namespace playback::game::world
namespace playback::game::native {
Status prepareServerDimension(Level& level, DimensionProfile const& profile) {
    auto& manager = level.getDimensionManager();
    auto  result  = world::writeDimension(manager, profile, false);
    if (!isOk(result)) return result;
    return world::writeDimension(manager, profile, true);
}
bool dimensionBindings() {
    return requires(DimensionManager& mgr) {
        mgr.mDimensionNameIdStore;
        mgr.mDimensionDefinitionGroup;
        mgr._registerCustomDimensionWithFactory(std::string{}, compat::makeDimensionType(1000));
    };
}
} // namespace playback::game::native
