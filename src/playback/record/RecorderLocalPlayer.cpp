#include "RecorderInternal.h"

#include "playback/CompatApi.h"
#include "playback/game/Services.h"
#include "playback/utils/MapItemId.h"
#include "playback/visuals/ClientCameraCapture.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/VanillaOffsetComponent.h"
#include "mc/entity/systems/VanillaOffsetSystem.h"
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
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
#include "mc/network/packet/UpdateAttributesPacketPayload.h"
#endif
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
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
#include "mc/world/level/Level.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace playback::record {

namespace detail {

std::shared_ptr<Packet> makeHudSlotPacket(ContainerID container, int slot, ItemStack const& item) {
#if __has_include("mc/network/packet/InventorySlotPacketPayload.h")
    return std::make_shared<InventorySlotPacket>(InventorySlotPacketPayload(container, slot, item));
#else
    return std::make_shared<InventorySlotPacket>(container, static_cast<uint>(slot), item);
#endif
}

std::shared_ptr<Packet> makeHudSelectedSlotPacket(Player& player) {
    auto packet               = std::make_shared<PlayerHotbarPacket>();
    packet->mSelectedSlot     = static_cast<uint>(player.getSelectedItemSlot());
    packet->mShouldSelectSlot = true;
    packet->mContainerId      = ContainerID::Inventory;
    return packet;
}

// Only what the HUD draws; exhaustion and the like change every tick and would bloat the recording.
std::shared_ptr<Packet> makeHudAttributePacket(Player& player, ActorRuntimeID runtimeId) {
    // AttributeData cannot be copied or moved from here, so the SDK constructor builds the entries from handles.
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
    auto const zeroTick = []() noexcept {
        static_assert(sizeof(PlayerInputTick) == sizeof(uint64_t));
        return std::bit_cast<PlayerInputTick>(uint64_t{0});
    };
#if __has_include("mc/network/packet/UpdateAttributesPacketPayload.h")
    // The payload is a prvalue so it initializes the by-value parameter in place; AttributeModifier has no exported
    // copy constructor, so make_shared's forwarding copy would not link.
    return std::shared_ptr<UpdateAttributesPacket>(new UpdateAttributesPacket(
        UpdateAttributesPacketPayload(runtimeId, *player.getAttributes(), handles, zeroTick())
    ));
#else
    return std::make_shared<UpdateAttributesPacket>(runtimeId, *player.getAttributes(), handles, zeroTick());
#endif
}

std::shared_ptr<Packet> makeHudGameTypePacket(Player& player, ActorUniqueID target) {
    auto packet = std::static_pointer_cast<UpdatePlayerGameTypePacket>(
        MinecraftPackets::createPacket(MinecraftPacketIds::UpdatePlayerGameType)
    );
    if (!packet) throw std::runtime_error("Unable to create an UpdatePlayerGameType packet");
    packet->mPlayerGameType = player.getPlayerGameType();
    packet->mTargetPlayer   = target;
    packet->mTick->mValue   = 0;
    return packet;
}

std::optional<int64_t> heldMapId(ItemStack const& item) { return utils::readMapUuid(item); }

// The replay level only has the map data its recorded map packets carried, so a held map is written out in full.
std::unique_ptr<Packet> makeHeldMapPacket(Player& player, int64_t mapId) {
    auto* data = player.getLevel().getMapSavedData(ActorUniqueID{mapId});
    if (!data) return nullptr;
    return data->getFullDataPacket();
}

LiveActorTransform readLiveActorTransform(Actor const& actor) {
    auto position = actor.getPosition();
    auto rotation = actor.getRotation();

    auto const& entityContext = actor.getEntityContext();
    auto const  interpolator  = entityContext.tryGetComponent<MovementInterpolatorComponent>();
    // A vehicle's MovementInterpolatorComponent leads its passengers by up to 3 ticks; keep it locked to
    // actor.getPosition()/getRotation() while carrying passengers so vehicle and rider stay synchronized.
    bool const useInterpolator = interpolator && !actor.hasPassenger();
    if (useInterpolator) {
        if (interpolator->mPositionSteps > 0) position = *interpolator->mPos;
        if (interpolator->mRotationSteps > 0) rotation = *interpolator->mRot;
    }

    float headYaw = rotation.y;
    if (auto const headRotation = entityContext.tryGetComponent<ActorHeadRotationComponent>()) {
        headYaw = headRotation->mYHeadRot;
    }
    if (useInterpolator && interpolator->mHeadYawSteps > 0) headYaw = interpolator->mHeadYaw;

    float bodyYaw = rotation.y;
    if (auto const bodyRotation = entityContext.tryGetComponent<MobBodyRotationComponent>()) {
        bodyYaw = bodyRotation->mYBodyRot;
    }

    return {position, rotation, headYaw, bodyYaw};
}

// Client actors never refresh SpatialActorNetworkData after spawn, so tryCreateAddActorPacket() returns stale
// transforms in later snapshots unless synced with live actor state.
void syncAddActorPacketTransform(Packet& packet, Actor const& actor) {
    switch (packet.getId()) {
    case MinecraftPacketIds::AddItemActor: {
        auto const transform = readLiveActorTransform(actor);
        auto&      addItem   = static_cast<AddItemActorPacket&>(packet);
        addItem.mPos         = transform.position;
        addItem.mVelocity    = actor.getPosDelta();
        return;
    }
    case MinecraftPacketIds::AddActor: {
        auto const transform    = readLiveActorTransform(actor);
        auto&      addActor     = static_cast<AddActorPacket&>(packet);
        addActor.mPos           = transform.position;
        addActor.mRot           = transform.rotation;
        addActor.mYHeadRotation = transform.headYaw;
        addActor.mYBodyRotation = transform.bodyYaw;
        return;
    }
    default:
        return;
    }
}

// The vanilla camera sits below the entity position while sneaking or swimming; the replayed actor has no such state.
PlaybackCameraSample captureLocalCameraSample(LocalPlayer& player) {
    auto const position = player.getPosition();
    Vec3       offset{0.0f, 0.0f, 0.0f};
    if (player.getEntityContext().hasComponent<VanillaOffsetComponent>()) {
        auto const camera = VanillaOffsetSystem::getCameraPosition(player, 1.0f);
        offset            = {camera.x - position.x, camera.y - position.y, camera.z - position.z};
    }

    auto const client        = playback::game::clientInstance();
    auto*      cameraActor   = client ? client->getCameraActor() : nullptr;
    bool const foreignCamera = cameraActor && cameraActor != &player;

    PlaybackCameraSample sample{offset.x, offset.y, offset.z, latestRenderedFov()};
    // While sleeping the vanilla camera detaches from the entity, so its absolute pose is recorded instead.
    if (player.isSleeping() && !foreignCamera) {
        // The sleep camera system overrides every preset's pose, so a third-person sleep still carries the bed view;
        // only a /camera view is not the player's own.
        if (auto const view = visuals::captureClientCamera()) {
            sample.hasView   = true;
            sample.viewX     = view->x;
            sample.viewY     = view->y;
            sample.viewZ     = view->z;
            sample.viewYaw   = view->yaw;
            sample.viewPitch = view->pitch;
        }
    }
    return sample;
}

} // namespace detail

namespace {

// The replay observer's HUD and inventory screen read its own slots. The whole player inventory is recorded, not
// just the hotbar, so the backpack rows match the recording. HudCacheSize must fit Recorder.h mLastLocalHudPackets.
constexpr size_t HudArmorKey     = detail::HudHotbarSlots;
constexpr size_t HudOffhandKey   = HudArmorKey + detail::HudArmorSlots;
constexpr size_t HudAttributeKey = HudOffhandKey + 1;
constexpr size_t HudSelectedKey  = HudAttributeKey + 1;
constexpr size_t HudCacheSize    = HudSelectedKey + 1;
static_assert(HudCacheSize <= 48);
static_assert(HudOffhandKey < 41);

// What a slot packet serializes. Same content means the packet bytes cannot have changed.
bool sameHudItem(ItemStack const& item, ItemStack const& previous) {
    return item.mCount == previous.mCount && item.mBlock == previous.mBlock && item.getId() == previous.getId()
        && item.getAuxValue() == previous.getAuxValue() && item.hasSameUserData(previous);
}

} // namespace

ports::RecordingViewRotation Recorder::readLocalViewRotation() const {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) return {};

    auto const rotation = localPlayer->getRotation();
    if (!std::isfinite(rotation.x) || !std::isfinite(rotation.y)) return {};
    return ports::RecordingViewRotation{rotation.x, rotation.y, true};
}

void Recorder::clearTickStateCaches() {
    mLastEntityMovements.clear();
    mCurrentEntityMovements.clear();
    mLastLocalPlayerDataPacket.reset();
    mLocalPlayerDataScratch.clear();
    mLastLocalPlayerEquipmentPacket.reset();
    mLastLocalPlayerSwingTime.reset();
    mLocalFormOpen = false;
    mLastLocalHudPackets.fill(std::nullopt);
    if (mLastLocalHudItems) {
        mLastLocalHudItems->items.fill(ItemStack());
    }
    mLastLocalSelectedSlot = -1;
    mLastLocalAttributeValues.fill(0.0f);
    mLastLocalAttributeValuesValid = false;
    mLastLocalGameTypeValue        = -1;
    mLastLocalGameTypePacket.reset();
    mLastLocalHeldMapIds.fill(std::nullopt);
}

void Recorder::collectTickStateDelta(ports::RecordingTickDelta& out) {
    drainPendingPersistentUpdates(out);

    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer || !mRecordedLocalPlayerRuntimeId) {
        out.failure = "The local player is not ready while writing replayable player state";
        return;
    }

    // Entity movement samples (recorded local player + live actors).
    {
        // Reuse last tick's buckets instead of rebuilding the map every tick.
        auto& current = mCurrentEntityMovements;
        current.clear();
        auto&      level     = localPlayer->getLevel();
        auto const dimension = localPlayer->getDimensionId();
        auto       actors    = level.getRuntimeActorList();
        current.reserve(actors.size() + 1);

        auto const recordActor = [&](Actor const* actor) {
            if (actor == localPlayer && !mRecordedLocalPlayerId) return;

            auto const          transform = detail::readLiveActorTransform(*actor);
            EntityMovementState state;
            state.values = {
                transform.position.x,
                transform.position.y,
                transform.position.z,
                transform.rotation.x,
                transform.rotation.y,
                transform.headYaw,
                transform.bodyYaw,
            };
            state.onGround = actor->isOnGround();

            auto const id       = actor == localPlayer ? *mRecordedLocalPlayerId : actor->getOrCreateUniqueID();
            auto       it       = current.emplace(id, state).first;
            auto       previous = mLastEntityMovements.find(id);
            if (previous == mLastEntityMovements.end() || !previous->second.sameAs(it->second)) {
                core::format::EntityMoveSample sample;
                sample.actorUniqueId = id.rawID;
                sample.x             = it->second.values[0];
                sample.y             = it->second.values[1];
                sample.z             = it->second.values[2];
                sample.pitch         = it->second.values[3];
                sample.yaw           = it->second.values[4];
                sample.headYaw       = it->second.values[5];
                sample.bodyYaw       = it->second.values[6];
                sample.onGround      = it->second.onGround;
                out.entityMoves.push_back(sample);
            }
        };

        // Keep the recording player's position through death and respawn, independently of the runtime actor list.
        recordActor(localPlayer);
        for (auto const* actor : actors) {
            if (!actor || actor == localPlayer || !actor->isAlive() || actor->getDimensionId() != dimension) {
                continue;
            }
            recordActor(actor);
        }

        // The runtime actor list only walks mRuntimeIdMap, which can lose player entries when a client-side entity
        // allocates a colliding runtime ID and erases that key on despawn.
        level.forEachPlayer([&](Player& player) {
            if (&player == localPlayer || !player.isAlive() || player.getDimensionId() != dimension) return true;
            if (current.contains(player.getOrCreateUniqueID())) return true;
            recordActor(&player);
            return true;
        });
        mLastEntityMovements.swap(current);
    }

    // Local camera sample.
    {
        auto const sample = detail::captureLocalCameraSample(*localPlayer);
        out.cameraSample  = ports::RecordingCameraSample{
             .offsetX   = sample.x,
             .offsetY   = sample.y,
             .offsetZ   = sample.z,
             .fov       = sample.fov,
             .hasView   = sample.hasView,
             .viewX     = sample.viewX,
             .viewY     = sample.viewY,
             .viewZ     = sample.viewZ,
             .viewYaw   = sample.viewYaw,
             .viewPitch = sample.viewPitch,
        };
    }

    if (!mLastLocalHudItems) mLastLocalHudItems = std::make_unique<HudItemCache>();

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
        // Reused every tick so the unchanged case does not allocate.
        mLocalPlayerDataScratch.clear();
        BinaryStream serialized(mLocalPlayerDataScratch);
        packet.write(serialized);
        if (previous && *previous == mLocalPlayerDataScratch) return false;
        previous = mLocalPlayerDataScratch;
        out.packets.push_back(
            core::format::SerializedPacket{
                static_cast<uint16_t>(packet.getId()),
                mLocalPlayerDataScratch,
            }
        );
        return true;
    };

    auto&              entityContext = localPlayer->getEntityContext();
    auto*              properties    = entityContext.tryGetComponent<PropertyComponent>().as_ptr();
    SetActorDataPacket actorData(*mRecordedLocalPlayerRuntimeId, *localPlayer->mEntityData, properties, 0, true);
    recordChanged(actorData, mLastLocalPlayerDataPacket);

    PlaybackSetEquipmentPacket equipment(
        *localPlayer,
        *mRecordedLocalPlayerRuntimeId,
        localPlayer->getSelectedItemSlot()
    );
    auto const* previousEquipment   = mLastLocalPlayerEquipmentPacket ? &*mLastLocalPlayerEquipmentPacket : nullptr;
    auto        equipmentPackets    = equipment.createPackets(previousEquipment);
    mLastLocalPlayerEquipmentPacket = std::move(equipment);
    for (auto const& packet : equipmentPackets) {
        if (!packet) continue;
        appendPacket(*packet);
        appendLocalPersistentItemUpdates(*packet, out.persistentItemUpdates);
    }

    // The replay observer's HUD reads its own hotbar, armor, attributes and game mode, so they are recorded as well.
    // Unchanged slots used to be serialized twice per tick just to find out they had not changed.
    auto recordSlot = [&](size_t index, ContainerID container, int slot, ItemStack const& item) {
        if (sameHudItem(item, mLastLocalHudItems->items[index])) return;
        recordChanged(*detail::makeHudSlotPacket(container, slot, item), mLastLocalHudPackets[index]);
        mLastLocalHudItems->items[index] = item;
    };
    for (int slot = 0; slot < detail::HudHotbarSlots; ++slot) {
        recordSlot(static_cast<size_t>(slot), ContainerID::Inventory, slot, localPlayer->getInventory().getItem(slot));
    }
    for (int slot = 0; slot < detail::HudArmorSlots; ++slot) {
        recordSlot(
            HudArmorKey + static_cast<size_t>(slot),
            ContainerID::Armor,
            slot,
            localPlayer->getArmor(static_cast<SharedTypes::Legacy::ArmorSlot>(slot))
        );
    }
    recordSlot(HudOffhandKey, ContainerID::Offhand, 0, localPlayer->getOffhandSlot());

    int const selectedSlot = localPlayer->getSelectedItemSlot();
    if (selectedSlot != mLastLocalSelectedSlot) {
        recordChanged(*detail::makeHudSelectedSlotPacket(*localPlayer), mLastLocalHudPackets[HudSelectedKey]);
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
            *detail::makeHudAttributePacket(*localPlayer, *mRecordedLocalPlayerRuntimeId),
            mLastLocalHudPackets[HudAttributeKey]
        );
        mLastLocalAttributeValues      = attributeValues;
        mLastLocalAttributeValuesValid = true;
    }

    if (mRecordedLocalPlayerId) {
        int const gameType = static_cast<int>(localPlayer->getPlayerGameType());
        if (gameType != mLastLocalGameTypeValue) {
            recordChanged(
                *detail::makeHudGameTypePacket(*localPlayer, *mRecordedLocalPlayerId),
                mLastLocalGameTypePacket
            );
            mLastLocalGameTypeValue = gameType;
        }
    }

    for (size_t hand = 0; hand < mLastLocalHeldMapIds.size(); ++hand) {
        auto const& item  = hand == 0 ? localPlayer->getCarriedItem() : localPlayer->getOffhandSlot();
        auto const  mapId = detail::heldMapId(item);
        if (mapId == mLastLocalHeldMapIds[hand]) continue;
        mLastLocalHeldMapIds[hand] = mapId;
        if (!mapId) continue;
        if (auto mapPacket = detail::makeHeldMapPacket(*localPlayer, *mapId)) appendPacket(*mapPacket);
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
            } else {
                auto& animate        = static_cast<AnimatePacket&>(*packet);
                animate.mRuntimeId   = *mRecordedLocalPlayerRuntimeId;
                animate.mAction      = AnimatePacketPayload::Action::Swing;
                animate.mData        = 0.0f;
                animate.mSwingSource = ActorSwingSource::None;
                appendPacket(animate);
            }
        }
        mLastLocalPlayerSwingTime = swingTime;
    }

    // Answering or closing a form is never echoed by the server, so the close is recorded as the packet a server sends
    // to close forms.
    bool const formOpen = clientInstance->getTopScreenName() == "third_party_server_screen";
    if (mLocalFormOpen && !formOpen) {
        if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
            appendPacket(*packet);
        }
    }
    mLocalFormOpen = formOpen;
}

} // namespace playback::record
