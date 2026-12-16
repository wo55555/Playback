#include "WindowsNativeEntitySampler.h"

#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/game/compat/ClientLevelCompat.h"
#include "playback/platform/windows/game/compat/SdkCompat.h"
#include "playback/platform/windows/utils/MapItemId.h"
#include "playback/ports/PortLogger.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/network/MinecraftPacketIds.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/Packet.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AnimatePacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
#include "mc/network/packet/InventorySlotPacketPayload.h"
#endif
#include "mc/network/packet/MobArmorEquipmentPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
#include "mc/network/packet/UpdateAttributesPacketPayload.h"
#endif
#include "mc/network/packet/UpdateBlockPacket.h"
#include "mc/network/packet/UpdateBlockSyncedPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateSubChunkBlocksPacket.h"
#include "mc/network/packet/UpdateSubChunkNetworkBlockInfo.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/Actor.h"
#include "mc/world/actor/player/Inventory.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/actor/state/PropertyComponent.h"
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
#include "mc/world/item/SaveContextFactory.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/Block.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"

#include <bit>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace playback::platform::windows::recording {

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

void syncAddActorPacketTransform(Packet& packet, Actor const& actor) {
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

namespace {

template <typename T>
void appendMoved(std::vector<T>& destination, std::vector<T>& source) {
    if (source.empty()) return;
    if (destination.empty()) {
        destination = std::move(source);
    } else {
        destination
            .insert(destination.end(), std::make_move_iterator(source.begin()), std::make_move_iterator(source.end()));
    }
}

void appendPersistentBlockUpdates(
    Packet const&                                          packet,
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
        // Packet normalization may already have replaced a sequential ID with its portable hash.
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
    Packet const&                                         packet,
    Level&                                                level,
    Player const*                                         localPlayer,
    ports::LocalPlayerRemapSpec const&                    remapSpec,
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
    bool const isLocal = (localPlayer && (actor == localPlayer || runtimeId.rawID == localPlayer->getRuntimeID().rawID))
                      || runtimeId.rawID == core::protocol::kRecordedPlayerRuntimeId
                      || remapSpec.sourceRuntimeId == runtimeId.rawID;
    auto const uniqueId =
        isLocal ? core::protocol::kRecordedPlayerUniqueId : (actor ? actor->getOrCreateUniqueID().rawID : 0);
    auto emit = [&](Slot slot, ItemStack const& item) {
        core::format::PersistentItemUpdateEntry entry{};
        entry.actorUniqueId  = uniqueId;
        entry.actorRuntimeId = isLocal ? core::protocol::kRecordedPlayerRuntimeId : runtimeId.rawID;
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
        if (isLocal && localPlayer) {
            emit(slot, slot == Slot::MainHand ? localPlayer->getCarriedItem() : localPlayer->getOffhandSlot());
        } else {
            emit(slot, game::compat::itemFromDescriptor(*equipment.mItem, level.getBlockPalette()));
        }
        return;
    }

    auto const& armor     = static_cast<MobArmorEquipmentPacket const&>(packet);
    auto        emitArmor = [&](Slot slot, Equipment actorSlot, NetworkItemStackDescriptor const& descriptor) {
        if (isLocal && localPlayer) emit(slot, localPlayer->getEquippedSlot(actorSlot));
        else emit(slot, game::compat::itemFromDescriptor(descriptor, level.getBlockPalette()));
    };
    emitArmor(Slot::ArmorHead, Equipment::Head, *armor.mHead);
    emitArmor(Slot::ArmorChest, Equipment::Torso, *armor.mTorso);
    emitArmor(Slot::ArmorLegs, Equipment::Legs, *armor.mLegs);
    emitArmor(Slot::ArmorFeet, Equipment::Feet, *armor.mFeet);
    emitArmor(Slot::ArmorBody, Equipment::Body, *armor.mBody);
}

void appendLocalPersistentItemUpdates(
    Packet const&                                         packet,
    ports::LocalPlayerRemapSpec const&                    remapSpec,
    std::vector<core::format::PersistentItemUpdateEntry>& entries
) {
    try {
        auto  client = game::clientInstance();
        auto* player = client ? client->getLocalPlayer() : nullptr;
        auto  level  = game::clientLevel();
        auto* world  = level ? &*level : (player ? &player->getLevel() : nullptr);
        if (world) appendPersistentItemUpdates(packet, *world, player, remapSpec, entries);
    } catch (...) {
        ports::PortLogger{}.warn("Unable to capture persistent update for {}", packet.getName());
    }
}

constexpr int    InventorySlots  = 36;
constexpr int    ArmorSlots      = 4;
constexpr size_t HudArmorKey     = InventorySlots;
constexpr size_t HudOffhandKey   = HudArmorKey + ArmorSlots;
constexpr size_t HudAttributeKey = HudOffhandKey + 1;
constexpr size_t HudSelectedKey  = HudAttributeKey + 1;

bool sameHudItem(ItemStack const& item, ItemStack const& previous) {
    return item.mCount == previous.mCount && item.mBlock == previous.mBlock && item.getId() == previous.getId()
        && item.getAuxValue() == previous.getAuxValue() && item.hasSameUserData(previous);
}

std::shared_ptr<Packet> makeHudSlotPacket(ContainerID container, int slot, ItemStack const& item) {
#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
    return std::make_shared<InventorySlotPacket>(InventorySlotPacketPayload(container, slot, item));
#else
    return std::make_shared<InventorySlotPacket>(container, static_cast<uint>(slot), item);
#endif
}

std::shared_ptr<Packet> makeHudAttributePacket(Player& player, ActorRuntimeID runtimeId) {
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

} // namespace

struct WindowsNativeEntitySampler::HudItemCache {
    std::array<ItemStack, HudOffhandKey + 1> items{};
};

WindowsNativeEntitySampler::WindowsNativeEntitySampler()  = default;
WindowsNativeEntitySampler::~WindowsNativeEntitySampler() = default;

void WindowsNativeEntitySampler::onRecordingStarted(ports::RecordingSessionIdentity const&) {
    onRecordingStopped();
    mRecordedLocalPlayerId        = ActorUniqueID{core::protocol::kRecordedPlayerUniqueId};
    mRecordedLocalPlayerRuntimeId = ActorRuntimeID{core::protocol::kRecordedPlayerRuntimeId};
}

void WindowsNativeEntitySampler::onRecordingStopped() {
    clearTickStateCaches();
    mRecordedLocalPlayerId.reset();
    mRecordedLocalPlayerRuntimeId.reset();
    std::scoped_lock lock(mUpdatesMutex);
    mPending = {};
    mStaged  = {};
    mStagedDimensionId.reset();
}

void WindowsNativeEntitySampler::clearTickStateCaches() {
    mEntityMovementTracker.clear();
    mLastLocalPlayerDataPacket.reset();
    mLocalPlayerDataScratch.clear();
    mLastLocalPlayerEquipmentPacket.reset();
    mLastLocalPlayerSwingTime.reset();
    mLocalFormOpen = false;
    mLastLocalHudPackets.fill(std::nullopt);
    mLastLocalHudItems.reset();
    mLastLocalSelectedSlot = -1;
    mLastLocalAttributeValues.fill(0.0f);
    mLastLocalAttributeValuesValid = false;
    mLastLocalGameTypeValue        = -1;
    mLastLocalGameTypePacket.reset();
    mLastLocalHeldMapIds.fill(std::nullopt);
}

void WindowsNativeEntitySampler::observePacketForPersistentUpdates(
    uint16_t                           packetId,
    std::string_view                   payload,
    int32_t                            dimensionId,
    ports::LocalPlayerRemapSpec const& remapSpec,
    std::optional<int32_t>             stagedDimensionId
) {
    auto const id    = static_cast<MinecraftPacketIds>(packetId);
    bool const block = id == MinecraftPacketIds::UpdateBlock || id == MinecraftPacketIds::UpdateBlockSynced
                    || id == MinecraftPacketIds::UpdateSubChunkBlocks;
    if (!block && id != MinecraftPacketIds::PlayerEquipment && id != MinecraftPacketIds::MobArmorEquipment) return;

    PersistentUpdates updates;
    try {
        auto packet = MinecraftPackets::createPacket(id);
        if (!packet) return;
        ReadOnlyBinaryStream input(payload, false);
        if (!packet->read(input)) return;
        auto  client = game::clientInstance();
        auto* player = client ? client->getLocalPlayer() : nullptr;
        auto  level  = game::clientLevel();
        auto* world  = level ? &*level : (player ? &player->getLevel() : nullptr);
        if (!world) return;
        if (block) appendPersistentBlockUpdates(*packet, *world, updates.blocks);
        else appendPersistentItemUpdates(*packet, *world, player, remapSpec, updates.items);
    } catch (...) {
        ports::PortLogger{}.warn("Unable to capture persistent update for packet {}", packetId);
        return;
    }
    if (updates.blocks.empty() && updates.items.empty()) return;
    std::scoped_lock lock(mUpdatesMutex);
    if (stagedDimensionId && mStagedDimensionId != stagedDimensionId) {
        mStaged            = {};
        mStagedDimensionId = stagedDimensionId;
    }
    auto& target = stagedDimensionId ? mStaged : mPending;
    if (!updates.blocks.empty()) {
        auto const dimension = stagedDimensionId.value_or(dimensionId);
        if (target.blockDimension != dimension) target.blocks.clear();
        target.blockDimension = dimension;
        appendMoved(target.blocks, updates.blocks);
    }
    appendMoved(target.items, updates.items);
}

void WindowsNativeEntitySampler::promoteStagedPersistentUpdates(int32_t confirmedDimensionId) {
    std::scoped_lock lock(mUpdatesMutex);
    if (mStagedDimensionId == confirmedDimensionId) {
        // Staged packets arrived before any pending updates for the confirmed dimension.
        if (!mStaged.blocks.empty() && mStaged.blockDimension) {
            if (mPending.blockDimension == mStaged.blockDimension) appendMoved(mStaged.blocks, mPending.blocks);
            mPending.blocks         = std::move(mStaged.blocks);
            mPending.blockDimension = mStaged.blockDimension;
        }
        if (!mStaged.items.empty()) {
            appendMoved(mStaged.items, mPending.items);
            mPending.items = std::move(mStaged.items);
        }
    }
    mStaged = {};
    mStagedDimensionId.reset();
}

void WindowsNativeEntitySampler::discardStagedPersistentUpdates(std::optional<int32_t> onlyDimensionId) {
    std::scoped_lock lock(mUpdatesMutex);
    if (onlyDimensionId && onlyDimensionId != mStagedDimensionId) return;
    mStaged = {};
    mStagedDimensionId.reset();
}

void WindowsNativeEntitySampler::drainPersistentUpdates(ports::RecordingTickDelta& out) {
    PersistentUpdates updates;
    {
        std::scoped_lock lock(mUpdatesMutex);
        updates = std::exchange(mPending, PersistentUpdates{});
    }
    if (!updates.blocks.empty() && updates.blockDimension) {
        if (out.persistentBlockDimension && out.persistentBlockDimension != updates.blockDimension) {
            out.persistentBlockUpdates.clear();
        }
        out.persistentBlockDimension = updates.blockDimension;
        appendMoved(out.persistentBlockUpdates, updates.blocks);
    }
    appendMoved(out.persistentItemUpdates, updates.items);
}

void WindowsNativeEntitySampler::collectLiveEntityDelta(
    ports::RecordingTickDelta& out,
    ports::LivePose const*,
    ports::LocalPlayerRemapSpec const& remapSpec
) {
    auto  clientInstance = game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer || !mRecordedLocalPlayerRuntimeId || !mRecordedLocalPlayerId) {
        out.failure = "The local player is not ready while writing replayable player state";
        return;
    }

    {
        auto&                                       level     = localPlayer->getLevel();
        auto const                                  dimension = localPlayer->getDimensionId();
        auto                                        actors    = level.getRuntimeActorList();
        std::vector<core::format::EntityMoveSample> samples;
        samples.reserve(actors.size() + 1);
        std::unordered_set<int64_t> seenIds;
        seenIds.reserve(actors.size() + 1);
        auto const recordActor = [&](Actor const* actor) {
            if (!actor) return;
            if (actor != localPlayer && (!actor->isAlive() || actor->getDimensionId() != dimension)) return;
            auto const id = actor == localPlayer ? *mRecordedLocalPlayerId : actor->getOrCreateUniqueID();
            if (!seenIds.insert(id.rawID).second) return;
            auto const transform = readLiveActorTransform(*actor);
            samples.push_back(
                core::format::EntityMoveSample{
                    .actorUniqueId = id.rawID,
                    .x             = transform.position.x,
                    .y             = transform.position.y,
                    .z             = transform.position.z,
                    .pitch         = transform.rotation.x,
                    .yaw           = transform.rotation.y,
                    .headYaw       = transform.headYaw,
                    .bodyYaw       = transform.bodyYaw,
                    .onGround      = actor->isOnGround(),
                }
            );
        };
        // Keep the local player through death and respawn. Runtime ID collisions can also hide other players.
        recordActor(localPlayer);
        for (auto const* actor : actors) recordActor(actor);
        level.forEachPlayer([&](Player& player) {
            recordActor(&player);
            return true;
        });
        out.entityMoves = mEntityMovementTracker.filterChanged(samples);
    }

    auto appendPacket = [&out](Packet const& packet) {
        BinaryStream serialized;
        packet.write(serialized);
        out.packets.push_back(
            core::format::SerializedPacket{
                static_cast<uint16_t>(packet.getId()),
                std::move(serialized.mBuffer),
            }
        );
    };
    auto recordChanged = [this, &out](Packet const& packet, std::optional<std::string>& previous) {
        mLocalPlayerDataScratch.clear();
        BinaryStream serialized(mLocalPlayerDataScratch);
        packet.write(serialized);
        if (previous && *previous == mLocalPlayerDataScratch) return;
        previous = mLocalPlayerDataScratch;
        out.packets.push_back(
            core::format::SerializedPacket{
                static_cast<uint16_t>(packet.getId()),
                mLocalPlayerDataScratch,
            }
        );
    };

    auto&              entityContext = localPlayer->getEntityContext();
    auto*              properties    = entityContext.tryGetComponent<PropertyComponent>().as_ptr();
    SetActorDataPacket actorData(*mRecordedLocalPlayerRuntimeId, *localPlayer->mEntityData, properties, 0, true);
    recordChanged(actorData, mLastLocalPlayerDataPacket);

    int const                          selectedSlot = localPlayer->getSelectedItemSlot();
    packet::PlaybackSetEquipmentPacket equipment(*localPlayer, *mRecordedLocalPlayerRuntimeId, selectedSlot);
    auto const* previousEquipment   = mLastLocalPlayerEquipmentPacket ? &*mLastLocalPlayerEquipmentPacket : nullptr;
    auto        equipmentPackets    = equipment.createPackets(previousEquipment);
    mLastLocalPlayerEquipmentPacket = std::move(equipment);
    for (auto const& packet : equipmentPackets) {
        if (!packet) continue;
        appendPacket(*packet);
        appendLocalPersistentItemUpdates(*packet, remapSpec, out.persistentItemUpdates);
    }

    if (!mLastLocalHudItems) mLastLocalHudItems = std::make_unique<HudItemCache>();
    auto recordSlot = [&](size_t index, ContainerID container, int slot, ItemStack const& item) {
        auto& previous = mLastLocalHudItems->items[index];
        if (sameHudItem(item, previous)) return;
        recordChanged(*makeHudSlotPacket(container, slot, item), mLastLocalHudPackets[index]);
        previous = item;
    };
    for (int slot = 0; slot < InventorySlots; ++slot) {
        recordSlot(static_cast<size_t>(slot), ContainerID::Inventory, slot, localPlayer->getInventory().getItem(slot));
    }
    for (int slot = 0; slot < ArmorSlots; ++slot) {
        recordSlot(
            HudArmorKey + static_cast<size_t>(slot),
            ContainerID::Armor,
            slot,
            localPlayer->getArmor(static_cast<SharedTypes::Legacy::ArmorSlot>(slot))
        );
    }
    recordSlot(HudOffhandKey, ContainerID::Offhand, 0, localPlayer->getOffhandSlot());
    if (selectedSlot != mLastLocalSelectedSlot) {
        auto packet               = std::make_shared<PlayerHotbarPacket>();
        packet->mSelectedSlot     = static_cast<uint>(selectedSlot);
        packet->mShouldSelectSlot = true;
        packet->mContainerId      = ContainerID::Inventory;
        recordChanged(*packet, mLastLocalHudPackets[HudSelectedKey]);
        mLastLocalSelectedSlot = selectedSlot;
    }

    std::array<float, 18> attributeValues{};
    auto const            attributes = {
        &SharedAttributes::HEALTH(),
        &SharedAttributes::ABSORPTION(),
        &Player::HUNGER(),
        &Player::SATURATION(),
        &Player::LEVEL(),
        &Player::EXPERIENCE(),
    };
    size_t valueIndex = 0;
    for (auto const* attribute : attributes) {
        auto const instance = localPlayer->getAttribute(*attribute);
        if (instance.mPtr) {
            attributeValues[valueIndex]     = instance.mPtr->mCurrentMinValue;
            attributeValues[valueIndex + 1] = instance.mPtr->mCurrentMaxValue;
            attributeValues[valueIndex + 2] = instance.mPtr->mCurrentValue;
        }
        valueIndex += 3;
    }
    if (!mLastLocalAttributeValuesValid
        || std::memcmp(attributeValues.data(), mLastLocalAttributeValues.data(), sizeof(attributeValues)) != 0) {
        recordChanged(
            *makeHudAttributePacket(*localPlayer, *mRecordedLocalPlayerRuntimeId),
            mLastLocalHudPackets[HudAttributeKey]
        );
        mLastLocalAttributeValues      = attributeValues;
        mLastLocalAttributeValuesValid = true;
    }

    int const gameType = static_cast<int>(localPlayer->getPlayerGameType());
    if (gameType != mLastLocalGameTypeValue) {
        auto packet = std::static_pointer_cast<UpdatePlayerGameTypePacket>(
            MinecraftPackets::createPacket(MinecraftPacketIds::UpdatePlayerGameType)
        );
        if (!packet) throw std::runtime_error("Unable to create an UpdatePlayerGameType packet");
        packet->mPlayerGameType = localPlayer->getPlayerGameType();
        packet->mTargetPlayer   = *mRecordedLocalPlayerId;
        packet->mTick->mValue   = 0;
        recordChanged(*packet, mLastLocalGameTypePacket);
        mLastLocalGameTypeValue = gameType;
    }

    for (size_t hand = 0; hand < mLastLocalHeldMapIds.size(); ++hand) {
        auto const& item  = hand == 0 ? localPlayer->getCarriedItem() : localPlayer->getOffhandSlot();
        auto const  mapId = utils::readMapUuid(item);
        if (mapId == mLastLocalHeldMapIds[hand]) continue;
        mLastLocalHeldMapIds[hand] = mapId;
        if (!mapId) continue;
        if (auto* data = localPlayer->getLevel().getMapSavedData(ActorUniqueID{*mapId})) {
            if (auto mapPacket = data->getFullDataPacket()) appendPacket(*mapPacket);
        }
    }

    bool const swinging = [](auto const& player) {
        if constexpr (requires { player.mSwingingHand; }) {
            return player.mSwingingHand->has_value();
        } else {
            return static_cast<bool>(player.mSwinging);
        }
    }(*localPlayer);
    int const swingTime = localPlayer->mSwingTime;
    if (!swinging) {
        mLastLocalPlayerSwingTime.reset();
    } else {
        if (!mLastLocalPlayerSwingTime || swingTime < *mLastLocalPlayerSwingTime) {
            auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::Animate);
            if (!packet) {
                out.failure = "Unable to create the local-player swing packet";
                return;
            }
            auto& animate        = static_cast<AnimatePacket&>(*packet);
            animate.mRuntimeId   = *mRecordedLocalPlayerRuntimeId;
            animate.mAction      = AnimatePacketPayload::Action::Swing;
            animate.mData        = 0.0f;
            animate.mSwingSource = ActorSwingSource::None;
            appendPacket(animate);
        }
        mLastLocalPlayerSwingTime = swingTime;
    }

    bool const formOpen = clientInstance->getTopScreenName() == "third_party_server_screen";
    if (mLocalFormOpen && !formOpen) {
        if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
            appendPacket(*packet);
        }
    }
    mLocalFormOpen = formOpen;
}

} // namespace playback::platform::windows::recording
