#include "ReplaySessionInternal.h"

#include "playback/action/Action.h"
#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/sym/GameSymbols.h"
#include "playback/integration/CompatClock.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayHudHooks.h"

#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#if __has_include("mc/entity/components/MobWalkAnimationComponent.h")
#include "mc/entity/components/MobWalkAnimationComponent.h"
#endif
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPaintingPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/ContainerClosePacket.h"
#include "mc/network/packet/ContainerOpenPacket.h"
#include "mc/network/packet/ContainerSetDataPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdateEquipPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/network/packet/UpdateTradePacket.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/ActorCategory.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/ActorType.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/actor/Mob.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/AttributeModificationContext.h"
#include "mc/world/attribute/AttributeModifier.h"
#include "mc/world/attribute/SharedAttributes.h"
#include "mc/world/containers/managers/models/ContainerManagerModel.h"
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "mc/world/level/storage/GameRule.h"

#include "zip.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace playback::replay {
using namespace playback::action;
using namespace playback::packet;
using namespace playback::record;
using namespace detail;

namespace {

SerializedSkinRef createTrustedDefaultSkin() {
#if PLAYBACK_SDK_HAS_MC_SKIN_CREATE_TRUSTED_DEFAULT
    return SerializedSkinRef::createTrustedDefaultSerializedSkin();
#else
    SerializedSkinRef skin{};
    if (skin.mSkinImpl) skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
    return skin;
#endif
}

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
#if PLAYBACK_SDK_HAS_MC_ITEM_STACK_FROM_DESCRIPTOR
    return ItemStack::fromDescriptor(descriptor, palette, true);
#else
    static auto const getItemStack =
        game::sym::resolveMember<ItemStack (NetworkItemStackDescriptor::*)(BlockPalette const&) const>(
            game::sym::keys::NetworkItemStackDescriptorGetItemStack
        );
    if (!getItemStack) return {};
    return (descriptor.*getItemStack)(palette);
#endif
}

template <class MapPktT = ClientboundMapItemDataPacket>
std::vector<ActorUniqueID> collectMapPacketIds(MapPktT const& packet) {
    if constexpr (requires { packet.mMapIds; }) {
        return *packet.mMapIds;
    } else {
        std::vector<ActorUniqueID> ids{*packet.mMapId};
        ids.insert(ids.end(), packet.mCreationMapIds->begin(), packet.mCreationMapIds->end());
        return ids;
    }
}

bool equalsIgnoreCase(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) return false;
    for (size_t index = 0; index < left.size(); ++index) {
        if (std::tolower(static_cast<unsigned char>(left[index]))
            != std::tolower(static_cast<unsigned char>(right[index]))) {
            return false;
        }
    }
    return true;
}

// Replay disables interpolation steps, so packet head/body yaw must be applied directly.
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw) {
    actor.setYHeadRotations(headYaw, headYaw);
    if (auto bodyRotation = actor.getEntityContext().tryGetComponent<MobBodyRotationComponent>()) {
        bodyRotation->mYBodyRot  = bodyYaw;
        bodyRotation->mYBodyRotO = bodyYaw;
    }
}

// The HUD draws health, hunger, armor and experience from the observer's own attributes, so the recorded player's
// are copied onto it. Only those: movement speed would carry the recorder's sprint into the free camera's FOV.
// Health never drops below 1: a dead local player would open the death screen.
void mirrorRecordedAttributes(Player& observer, UpdateAttributesPacket& packet) {
    auto* attributes = mutableAttributesOf(observer);
    if (!attributes) return;
    AttributeModificationContext context{};
    context.mAttributeMap = attributes;
    auto applyAttribute   = [&](auto& map, AttributeData const& data) {
        if constexpr (requires { map.updateOrCreateAttribute(data); }) {
            map.updateOrCreateAttribute(data);
        } else {
            auto instance = mutableAttributeInstance(map, Attribute::getByName(*data.mName));
            if (!isValidAttributeInstance(instance.mPtr)) return;
            updateAttributeValue(data, instance, context);
        }
    };
    for (auto& data : *packet.mAttributeData) {
        if (!isHudAttribute(*data.mName)) continue;
        if (*data.mName == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;
        applyAttribute(*attributes, data);
    }
}

// While another player's HUD is shown, the recorder's attribute updates are kept for the restore instead of applied.
void keepRecordedAttributes(FollowedHudMirror& mirror, UpdateAttributesPacket const& packet) {
    for (auto const& data : *packet.mAttributeData) {
        if (!isHudAttribute(*data.mName)) continue;
        auto const found = std::find_if(mirror.savedAttributes.begin(), mirror.savedAttributes.end(), [&](auto& kept) {
            return kept.name == *data.mName;
        });
        FollowedHudMirror::SavedAttribute value{
            *data.mName,
            data.mCurrentValue,
            data.mMinValue,
            data.mMaxValue,
            data.mDefaultValue,
            data.mDefaultMinValue,
            data.mDefaultMaxValue,
        };
        if (found != mirror.savedAttributes.end()) *found = std::move(value);
        else mirror.savedAttributes.push_back(std::move(value));
    }
}

// Bedrock's WalkDistComponent advances by exactly the horizontal distance moved (measured live, ratio 1.000).
constexpr float WalkDistancePerBlock = 1.0f;

bool hasUsableReplaySkin(SerializedSkinRef const& skin) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > 4096 || image.mHeight > 4096) {
        return false;
    }
    auto const expectedBytes = static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
    return image.mImageBytes.size() == expectedBytes;
}

// PlayerTickBobSystem (1.26.20.04): the held map sways from this component. A remote player never runs that system.
void updateReplayHandBob(Actor& actor, float horizontalSpeed) {
    auto& context = actor.getEntityContext();
    auto  bob     = context.tryGetComponent<PlayerBobComponent>();
    if (!bob) {
        context.getRegistry().emplace<PlayerBobComponent>(context.mEntity);
        bob = context.tryGetComponent<PlayerBobComponent>();
        if (!bob) return;
    }
    float const target = actor.getStatusFlag(ActorFlags::Swimming) ? 0.0f : std::min(0.1f, horizontalSpeed);
    bob->mBobPrev      = bob->mBob;
    bob->mBob         += (target - bob->mBob) * 0.08f;
}

// GlideInputSystem only ticks players with a local/server input request, leaving RemotePlayer::FallFlyTicksComponent
// stuck at 0 so getDamageOrGlidingXYRotation keeps the gliding body nearly upright.
constexpr int FullGlideFallFlyTicks = 10;

void updateReplayGlidingTicks(Player& player, bool snapToFull) {
    auto& context = player.getEntityContext();
    auto  fallFly = context.tryGetComponent<FallFlyTicksComponent>();
    if (!fallFly) {
        context.getRegistry().emplace<FallFlyTicksComponent>(context.mEntity);
        fallFly = context.tryGetComponent<FallFlyTicksComponent>();
        if (!fallFly) return;
    }
    int& ticks = fallFly->mValue;
    if (player.getStatusFlag(ActorFlags::Gliding)) {
        ticks = snapToFull ? std::max(ticks, FullGlideFallFlyTicks) : (ticks + 1);
    } else {
        ticks = 0;
    }
}

void applyReplayEntityMovement(
    Actor&                           actor,
    Vec3 const&                      position,
    visuals::EntityRenderPose const& previousPose,
    Vec2 const&                      rotation,
    float                            headYaw,
    int                              tick
) {
    Vec3 const previousPosition{
        previousPose.position.x,
        previousPose.position.y,
        previousPose.position.z,
    };
    auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
    state.mPos      = position;
    state.mPosPrev  = previousPosition;
    state.mPosDelta = Vec3{
        position.x - previousPosition.x,
        position.y - previousPosition.y,
        position.z - previousPosition.z,
    };
    if (isActorRiding(actor)) {
        if (actor.isPlayer()) {
            if (auto distance = actor.getEntityContext().tryGetComponent<WalkDistComponent>()) {
                distance->mPrevious = distance->mCurrent;
            }
            updateReplayHandBob(actor, 0.0f);
            gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
        }
    } else {
        auto updateWalkMovement = [&](auto* walk) {
            if (!walk) return;
            float const dx          = state.mPos->x - state.mPosPrev->x;
            float const dz          = state.mPos->z - state.mPosPrev->z;
            walk->mMovementThisTick = std::sqrt(dx * dx + dz * dz);
        };
        [&](auto& entity) {
            if constexpr (requires { entity.mBuiltInComponents->mWalkAnimationComponent; }) {
                updateWalkMovement(entity.mBuiltInComponents->mWalkAnimationComponent.get());
            } else {
                if (entity.isType(ActorType::Mob)) {
                    [&](auto& mob) {
                        if constexpr (requires { mob.mBuiltInMobComponents->mWalkAnimationComponent; }) {
                            updateWalkMovement(mob.mBuiltInMobComponents->mWalkAnimationComponent.get());
                        }
                    }(static_cast<Mob&>(entity));
                }
            }
        }(actor);
        // The native system needs a move request the replayed player never has; query.walk_distance drives the hand
        // bob.
        if (actor.isPlayer()) {
            float const horizontal = std::hypot(state.mPosDelta->x, state.mPosDelta->z);
            if (auto distance = actor.getEntityContext().tryGetComponent<WalkDistComponent>()) {
                distance->mPrevious  = distance->mCurrent;
                distance->mCurrent  += horizontal * WalkDistancePerBlock;
            }
            updateReplayHandBob(actor, horizontal);
            gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
        }
    }
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});

    auto const interpolator = actor.getEntityContext().tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;
    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

void applyReplayRidingMovement(
    Actor&      actor,
    Vec3 const& position,
    Vec2 const& rotation,
    float       headYaw,
    float       bodyYaw,
    bool        onGround,
    bool        snapMovement,
    int         tick
) {
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    pinReplayEntityHeadRotation(actor, headYaw, bodyYaw);

    auto& entityContext = actor.getEntityContext();
    if (auto renderRotation = entityContext.tryGetComponent<RenderRotationComponent>()) {
        renderRotation->mRot = rotation;
    }

    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    if (auto interpolator = entityContext.tryGetComponent<MovementInterpolatorComponent>()) {
        *interpolator->mRot          = rotation;
        interpolator->mHeadYaw       = headYaw;
        interpolator->mRotationSteps = 0;
        interpolator->mHeadYawSteps  = 0;
    }

    if (actor.isPlayer()) {
        updateReplayHandBob(actor, 0.0f);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
        if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
            distance->mPrevious = distance->mCurrent;
        }
    }

    if (snapMovement) {
        Actor* vehicle        = actor.getVehicle();
        bool   farFromVehicle = false;
        if (vehicle) {
            Vec3 const delta = actor.getPosition() - vehicle->getPosition();
            farFromVehicle   = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z > 16.0f;
        }
        if (!vehicle || farFromVehicle) {
            auto& state     = *actor.mBuiltInComponents->mStateVectorComponent;
            state.mPos      = position;
            state.mPosPrev  = position;
            state.mPosDelta = Vec3{};
            if (auto renderPosition = entityContext.tryGetComponent<RenderPositionComponent>()) {
                renderPosition->mValue = position;
            }
            visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});
        }
    }
}

float decodeRotationByte(uchar value) { return static_cast<float>(static_cast<schar>(value)) * (360.0f / 256.0f); }

bool isContainerScreenOpener(MinecraftPacketIds packetId) {
    return packetId == MinecraftPacketIds::ContainerOpen || packetId == MinecraftPacketIds::UpdateTrade
        || packetId == MinecraftPacketIds::UpdateEquip;
}

bool isReplayPoppableScreen(std::string_view name) {
    constexpr std::array<std::string_view, 28> kScreens{
        "inventory_screen",     "crafting_screen",       "trade_screen",       "trade2.trade_screen",
        "trade.trade_screen",   "horse_screen",          "small_chest_screen", "large_chest_screen",
        "ender_chest_screen",   "shulker_box_screen",    "barrel_screen",      "furnace_screen",
        "blast_furnace_screen", "smoker_screen",         "dispenser_screen",   "dropper_screen",
        "hopper_screen",        "brewing_stand_screen",  "beacon_screen",      "anvil_screen",
        "enchanting_screen",    "loom_screen",           "cartography_screen", "grindstone_screen",
        "stonecutter_screen",   "smithing_table_screen", "crafter_screen",     "third_party_server_screen",
    };
    return std::find(kScreens.begin(), kScreens.end(), name) != kScreens.end();
}

// The replay observer cannot use every container the recorder opened, so some are not previewed.
char const* containerPreviewSkip(Player& observer, ContainerOpenPacket& open, int& blockEntity) {
    using Type     = SharedTypes::Legacy::ContainerType;
    auto const raw = open.mEntityUniqueID.get().rawID;
    // The player inventory screen does not follow the recorded player yet, so it is not previewed.
    if (open.mType == Type::Inventory) return "skip:inventory";
    if (raw != -1 && raw != 0) {
        return observer.getLevel().fetchEntity(open.mEntityUniqueID.get(), false) ? nullptr : "skip:entityMissing";
    }
    auto const kind             = open.mType;
    bool const needsBlockEntity = kind == Type::Container || kind == Type::Furnace || kind == Type::BrewingStand
                               || kind == Type::Dispenser || kind == Type::Dropper || kind == Type::Hopper
                               || kind == Type::BlastFurnace || kind == Type::Smoker;
    if (!needsBlockEntity) return nullptr;
    blockEntity = observer.getDimensionBlockSource().getBlockEntity(open.mPos.get()) ? 1 : 0;
    return blockEntity ? nullptr : "skip:noBlockEntity";
}

// While another player's HUD is shown, the recorded local player's inventory packets describe the observer. Keeping
// them in the mirror's saved slots lets the restore put the recorder's items back, instead of writing them now.
bool divertRecordedHudPacket(Packet& packet, FollowedHudMirror& mirror) {
    auto const level  = ll::service::getMultiPlayerLevel();
    auto const toItem = [&](NetworkItemStackDescriptor const& descriptor) {
        return itemFromDescriptor(descriptor, level->getBlockPalette());
    };

    switch (packet.getId()) {
    case MinecraftPacketIds::InventorySlot: {
        if (!level) return true;
        auto&     slotPacket = static_cast<InventorySlotPacket&>(packet);
        int const slot       = static_cast<int>(slotPacket.mSlot);
        if (slotPacket.mInventoryId == ContainerID::Inventory && slot >= 0 && slot < 9) {
            mirror.savedHotbar[static_cast<size_t>(slot)] = toItem(*slotPacket.mItem);
        } else if (slotPacket.mInventoryId == ContainerID::Armor && slot >= 0 && slot < 4) {
            mirror.savedArmor[static_cast<size_t>(slot)] = toItem(*slotPacket.mItem);
        } else if (slotPacket.mInventoryId == ContainerID::Offhand && slot == 0) {
            mirror.savedOffhand = toItem(*slotPacket.mItem);
        }
        ++mirror.diverted;
        return true;
    }
    case MinecraftPacketIds::InventoryContent: {
        if (!level) return true;
        auto& content = static_cast<InventoryContentPacket&>(packet);
        auto& slots   = *content.mSlots;
        if (content.mInventoryId == ContainerID::Inventory) {
            int const count = std::min(static_cast<int>(slots.size()), 9);
            for (int slot = 0; slot < count; ++slot) {
                mirror.savedHotbar[static_cast<size_t>(slot)] = toItem(slots[static_cast<size_t>(slot)]);
            }
        } else if (content.mInventoryId == ContainerID::Armor) {
            int const count = std::min(static_cast<int>(slots.size()), 4);
            for (int slot = 0; slot < count; ++slot) {
                mirror.savedArmor[static_cast<size_t>(slot)] = toItem(slots[static_cast<size_t>(slot)]);
            }
        } else if (content.mInventoryId == ContainerID::Offhand && !slots.empty()) {
            mirror.savedOffhand = toItem(slots.front());
        }
        ++mirror.diverted;
        return true;
    }
    case MinecraftPacketIds::PlayerHotbar: {
        auto const& hotbar = static_cast<PlayerHotbarPacket const&>(packet);
        if (hotbar.mContainerId == ContainerID::Inventory && hotbar.mShouldSelectSlot) {
            mirror.savedSelected = std::clamp(static_cast<int>(hotbar.mSelectedSlot), 0, 8);
        }
        ++mirror.diverted;
        return true;
    }
    default:
        return false;
    }
}

} // namespace

namespace detail {

void syncReplayRenderTransform(Actor& actor, Vec3 const& position, Vec2 const& rotation) {
    auto& context = actor.getEntityContext();
    if (auto renderPos = context.tryGetComponent<RenderPositionComponent>()) renderPos->mValue = position;
    if (auto renderRot = context.tryGetComponent<RenderRotationComponent>()) renderRot->mRot = rotation;
}

void cancelNativeMovementInterpolation(Actor& actor, Vec3 const& position, Vec2 const& rotation, float headYaw) {
    // Pin the pose directly so the vanilla movement system cannot re-apply the previous one.
    actor.mBuiltInComponents->mStateVectorComponent->mPos       = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosPrev   = position;
    actor.mBuiltInComponents->mStateVectorComponent->mPosDelta  = Vec3{};
    actor.mBuiltInComponents->mActorRotationComponent->mRot     = rotation;
    actor.mBuiltInComponents->mActorRotationComponent->mRotPrev = rotation;
    syncReplayRenderTransform(actor, position, rotation);
    visuals::syncReplayEntityBoundingBox(actor, {position.x, position.y, position.z});

    auto& context = actor.getEntityContext();
    context.removeComponent<MovementWasCorrectedComponent>();
    if (auto dynamicOffset = context.tryGetComponent<DynamicRenderOffsetComponent>()) {
        dynamicOffset->mCurrentOffset      = Vec3{};
        dynamicOffset->mNormalizedOffset   = Vec3{};
        dynamicOffset->mPreviousOffset     = Vec3{};
        dynamicOffset->mInterpolationSpeed = 0.0f;
        dynamicOffset->mCurrentPosDelta    = Vec3{};
    }

    auto const interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;

    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
}

// ContainerClose does not always dismiss a replay screen (player inventory, or a screen whose backing entity/block
// was cleared). Pop only known container, trade, and form screens so user menus are left alone.
void popReplayScreen() {
    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto const name = client->getTopScreenName();
    if (!isReplayPoppableScreen(name)) return;
    auto         sceneStackHolder = client->getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    if (!sceneStack || sceneStack->getScheduledPopCount() > 0) return;
    sceneStack->schedulePopScreenWithExpectedNames(std::vector<std::string>{name});
    getLogger().info("screenPreview pop screen={}", name);
}

} // namespace detail

void ReplaySession::handleNextTick() {
    if (mIsProcessingSnapshot) {
        throw std::runtime_error("Can't go to next tick while processing snapshot");
    }
    // A tick a player did not move still has to settle that player's map bob; the last step would otherwise stick.
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto& [rawId, bobTick] : gReplayHandBobTick) {
            if (bobTick == mCurrentTick) continue;
            ActorUniqueID const id{rawId};
            if (!mRecordedEntityIds.contains(id)) continue;
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            updateReplayHandBob(*actor, 0.0f);
            bobTick = mCurrentTick;
        }
        level.forEachPlayer([&](Player& player) {
            if (&player == mReplayPlayer) return true;
            if (!mRecordedEntityIds.contains(player.getOrCreateUniqueID())) return true;
            updateReplayGlidingTicks(player, false);
            return true;
        });
    }
    visuals::commitReplayEntityPoses(static_cast<int64_t>(mCurrentTick) + 1);
    if (mReplayPlayer) {
        visuals::refreshReplayRidingAttachments(
            collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys)
        );
    }
    mCurrentTick += 1;
    integration::setCompatReplayClock(mCurrentTick, false);
    if (mReplayTime && mRecordedDoDaylightCycle) {
        ++*mReplayTime;
    }
    enforceReplayWorldTime();
    updateReplaySubjectPosture(false);
}

void ReplaySession::handleSnapshotContext(PlaybackSnapshotContext const& context) {
    if (!mIsProcessingSnapshot) {
        throw std::runtime_error("Snapshot context appeared outside a replay snapshot");
    }
    if (mReaderIndex >= mSnapshotContexts.size() || context != mSnapshotContexts[mReaderIndex]) {
        throw std::runtime_error("Replay snapshot context changed after preflight");
    }
}

void ReplaySession::handleCreateLocalPlayer(PlaybackBuffer& data) {
    auto const  remaining = data.getWritePointer() - data.mReadPointer;
    std::string payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (mIsProcessingSnapshot) {
        if (mPendingSnapshotLocalPlayer) {
            if (isCrossVersionMode()) {
                getLogger().warn("Replay snapshot {} contains duplicate CreateLocalPlayer action", mReaderIndex);
                recordDroppedFrames();
                return;
            }
            getLogger().error("Replay snapshot {} contains more than one CreateLocalPlayer action", mReaderIndex);
            mReplayFailed = true;
            return;
        }
        mPendingSnapshotLocalPlayer = std::move(payload);
        return;
    }

    if (!applyGamePacket(MinecraftPacketIds::AddPlayer, payload, true)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

void ReplaySession::handleConfigurationPacket(PlaybackBuffer& data) {
    if (!mIsProcessingSnapshot) {
        throw std::runtime_error("Configuration packet appeared outside a replay snapshot");
    }

    auto const  packetIdValue = data.getVarInt().value();
    auto const  packetId      = static_cast<MinecraftPacketIds>(packetIdValue);
    auto const  remaining     = data.getWritePointer() - data.mReadPointer;
    std::string payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    // A newer recorder may classify as configuration a packet this build still treats as timeline; skip it.
    auto const semantics = describePacketLifecycle(packetId);
    if (!semantics.isConfiguration()) {
        if (mUnknownConfigurationPackets.insert(packetIdValue).second) {
            getLogger().warn(
                "Skipping configuration packet {} recorded with an unknown lifecycle ({} in this build)",
                packetIdValue,
                packetLifecycleName(semantics.lifecycle)
            );
        }
        return;
    }

    auto const applied = mAppliedConfigurationPackets.find(packetIdValue);
    if (!semantics.shouldReplayEverySnapshot() && applied != mAppliedConfigurationPackets.end()
        && applied->second == payload) {
        return;
    }

    if (semantics.lifecycle == PacketLifecycle::PreWorldHandshake) {
        mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::move(payload));
        return;
    }

    if (!applyGamePacket(packetId, payload)) {
        if (isCrossVersionMode()) {
            getLogger().warn("Dropping incompatible replay configuration packet {}", packetIdValue);
            recordDroppedPacket();
            return;
        }
        getLogger().error("Unable to apply replay configuration packet {}", packetIdValue);
        mReplayFailed = true;
        return;
    }
    mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::move(payload));
}

void ReplaySession::handleGamePacket(PlaybackBuffer& data) {

    auto        packetId  = static_cast<MinecraftPacketIds>(data.getVarInt().value());
    auto const  remaining = data.getWritePointer() - data.mReadPointer;
    std::string payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (packetId == MinecraftPacketIds::FullChunkData || packetId == MinecraftPacketIds::SubChunkPacket) {
        if (isCrossVersionMode() && mUsingPersistentChunks) return;
        int const index = cacheInlineChunkPacket(packetId, std::move(payload));
        if (packetId == MinecraftPacketIds::FullChunkData) handleLevelChunkCached(index);
        else handleSubChunkCached(index);
        return;
    }

    if (mIsProcessingSnapshot) {
        if (packetId == MinecraftPacketIds::DimensionDataPacket || packetId == MinecraftPacketIds::SetTime) {
            if (!applyGamePacket(packetId, payload)) {
                if (isCrossVersionMode()) recordDroppedPacket();
                else mReplayFailed = true;
            }
            return;
        }
        mPendingSnapshotGamePackets.emplace_back(packetId, std::move(payload));
        return;
    }
    if (!applyGamePacket(packetId, payload)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

void ReplaySession::handleLocalCameraOffset(PlaybackBuffer& data) {
    float const x   = data.getFloat().value();
    float const y   = data.getFloat().value();
    float const z   = data.getFloat().value();
    float const fov = data.getFloat().value();
    bool const  hasView   = data.getBool().value();
    float const viewX     = data.getFloat().value();
    float const viewY     = data.getFloat().value();
    float const viewZ     = data.getFloat().value();
    float const viewYaw   = data.getFloat().value();
    float const viewPitch = data.getFloat().value();
    std::optional<visuals::EntityRenderPose> view;
    if (hasView)
        view = visuals::EntityRenderPose{
            {viewX, viewY, viewZ},
            viewPitch,
            viewYaw,
            viewYaw,
            viewYaw
        };
    visuals::queueReplaySubjectCameraOffset({x, y, z}, fov, view);
}

void ReplaySession::handleLocalViewSamples(PlaybackBuffer& data) {
    // The recorder writes at most 32; anything far larger is a corrupt stream.
    constexpr int MaxSamples = 1024;
    auto const    count      = data.getVarInt().value();
    if (count < 0 || count > MaxSamples) throw std::runtime_error("Local view sample count is out of range");
    std::vector<visuals::LocalViewSample> samples;
    samples.reserve(static_cast<size_t>(count));
    for (int index = 0; index < count; ++index) {
        float const fraction = data.getFloat().value();
        float const pitch    = data.getFloat().value();
        float const yaw      = data.getFloat().value();
        samples.push_back({fraction, pitch, yaw});
    }

    if (!mRecordedLocalPlayerId || !mReplayPlayer) return;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false);
    // The observer is the free camera; its view is not the recording's.
    if (!actor || (!mIsPaused && actor == mReplayPlayer)) return;
    auto const renderKey = replayEntityRenderKey(actor->getLevel(), *mRecordedLocalPlayerId);
    if (!renderKey) return;
    visuals::queueReplayLocalViewSamples(*renderKey, std::move(samples));
}

void ReplaySession::handleMemorySound(PlaybackBuffer& data) {
    constexpr uint64_t MaxMemorySoundNameLength = 65536;

    uint64_t const    contentHash          = data.getUnsignedInt64().value();
    std::string const soundName            = data.getString(MaxMemorySoundNameLength).value();
    bool const        is3D                 = data.getBool().value();
    float const       minDistance          = data.getFloat().value();
    float const       maxDistance          = data.getFloat().value();
    float const       volume               = data.getFloat().value();
    float const       pitch                = data.getFloat().value();
    bool const        useLegacyMaxDistance = data.getBool().value();
    bool const        isTTS                = data.getBool().value();
    (void)soundName;

    bool const pausedNonExport = isPaused() && mExportTimelinePhase != ReplayExportTimelinePhase::Continuous;
    if (isSeekPending() || mIsProcessingSnapshot || pausedNonExport || audio::preview::shouldDropNewSounds()) {
        return;
    }

    float      effectiveVolume             = volume;
    bool const isFirstPersonRecorderFollow = isFirstPersonFollowView() && visuals::isReplaySubjectRecorder();
    if (!isFirstPersonRecorderFollow && !is3D) {
        std::optional<Vec3> recorderPos;
        if (auto const sampleTime = getCameraRenderSampleTime()) {
            if (auto const anchor = sampleEntityAnchor(*sampleTime, "")) {
                recorderPos = Vec3{anchor->x, anchor->y, anchor->z};
            }
        }
        if (!recorderPos && mReplayPlayer && mRecordedLocalPlayerId) {
            if (auto* recordedActor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
                recorderPos = recordedActor->getPosition();
            }
        }
        std::optional<Vec3> cameraPos;
        if (auto const cam = editor::graphics::currentRendererCameraState()) {
            cameraPos = Vec3{cam->x, cam->y, cam->z};
        } else if (mReplayPlayer) {
            cameraPos = mReplayPlayer->getPosition();
        }
        float distanceToRecorder = -1.0f;
        if (recorderPos && cameraPos) {
            float const dx     = cameraPos->x - recorderPos->x;
            float const dy     = cameraPos->y - recorderPos->y;
            float const dz     = cameraPos->z - recorderPos->z;
            distanceToRecorder = std::sqrt(dx * dx + dy * dy + dz * dz);
        }
        effectiveVolume = audio::computeMemorySoundVolume(
            volume,
            isFirstPersonRecorderFollow,
            is3D,
            minDistance,
            maxDistance,
            distanceToRecorder
        );
        if (effectiveVolume < 0.005f) return;
    }

    constexpr size_t MaxMemorySoundCacheBytes  = 64u * 1024u * 1024u;
    constexpr size_t MaxSingleMemorySoundBytes = 16u * 1024u * 1024u;

    auto it = mMemorySoundCache.find(contentHash);
    if (it == mMemorySoundCache.end()) {
        std::shared_ptr<std::string> loaded;
        if (!mReplayFilePath.empty()) {
            auto const archivePath = core::util::pathToUtf8(mReplayFilePath);
            int        errorCode   = 0;
            if (auto* rawArchive = zip_open(archivePath.c_str(), ZIP_RDONLY, &errorCode)) {
                std::unique_ptr<zip_t, decltype(&zip_close)> archive(rawArchive, &zip_close);
                auto const entryName = std::format("sounds/{:016x}.bin", contentHash);
                if (auto dataBytes = detail::readArchiveEntry(archive.get(), entryName, MaxSingleMemorySoundBytes);
                    dataBytes && !dataBytes->empty()) {
                    loaded = std::make_shared<std::string>(std::move(*dataBytes));
                }
            }
        }
        if (loaded) {
            if (loaded->size() > MaxMemorySoundCacheBytes) {
                loaded.reset();
            } else {
                size_t totalCachedBytes = 0;
                for (auto const& [cachedHash, cachedClip] : mMemorySoundCache) {
                    (void)cachedHash;
                    if (cachedClip) totalCachedBytes += cachedClip->size();
                }
                if (totalCachedBytes > MaxMemorySoundCacheBytes - loaded->size()) {
                    mMemorySoundCache.clear();
                }
            }
        }
        it = mMemorySoundCache.emplace(contentHash, std::move(loaded)).first;
    }

    auto const& clip = it->second;
    if (!clip || clip->empty()) return;

    auto client = ll::service::getClientInstance();
    if (!client) return;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return;

    uint8_t const slot  = mMemorySoundSlot;
    mMemorySoundSlot    = static_cast<uint8_t>((mMemorySoundSlot + 1) & 7);
    auto const    alias = std::format("playback_mem/{:016x}#{}", contentHash, slot);

    audio::MemorySoundReplayScope const replayScope;
    (void)audio::playMemorySound(
        *soundEngine,
        Core::Path(alias),
        clip->data(),
        static_cast<uint64_t>(clip->size()),
        is3D,
        minDistance,
        maxDistance,
        effectiveVolume,
        pitch,
        useLegacyMaxDistance,
        isTTS
    );
}

void ReplaySession::handlePersistentBlockUpdate(PlaybackBuffer& data) {
    if (!isCrossVersionMode()) {
        data.mReadPointer = data.getWritePointer();
        return;
    }

    auto const updates   = core::format::readPersistentBlockUpdates(data);
    bool const fullyRead = (data.mReadPointer == data.getWritePointer());
    data.mReadPointer    = data.getWritePointer();
    if (!updates || !fullyRead) {
        recordDroppedFrames();
        return;
    }

    if (updates->entries.empty()) return;

    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) {
        recordDroppedBlocks(static_cast<uint32_t>(updates->entries.size()));
        return;
    }
    if (game::compat::dimensionIdValue(replayDimension->getDimensionId()) != updates->dimensionId) {
        return;
    }

    auto& blockSource = replayDimension->getBlockSourceFromMainChunkSource();
    auto const changeContext = []<typename Ctx = BlockChangeContext>() -> Ctx {
        if constexpr (requires { Ctx::structureChange(); }) {
            return Ctx::structureChange();
        } else {
            Ctx ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();

    for (auto const& entry : updates->entries) {
        try {
            auto tag = CompoundTag::fromBinaryNbt(entry.blockNbt, true);
            if (!tag) {
                recordDroppedBlocks();
                continue;
            }
            auto const [state, block] = BlockSerializationUtils::tryGetBlockFromNBT(*tag, nullptr);
            if (state != BlockSerializationUtils::NBTState::Success || !block) {
                recordDroppedBlocks();
                continue;
            }
            BlockPos const pos{entry.x, entry.y, entry.z};
            bool const     applied = entry.layer == 0
                                       ? blockSource.setBlock(pos, *block, 3, nullptr, changeContext)
                                       : blockSource.setExtraBlock(pos, *block, 3);
            if (!applied) {
                recordDroppedBlocks();
                continue;
            }
            mDirtySnapshotColumns.emplace(ChunkPos{pos});
        } catch (std::exception const& exception) {
            getLogger().warn("Dropping persistent block update after error: {}", exception.what());
            recordDroppedBlocks();
        } catch (...) {
            getLogger().warn("Dropping persistent block update after unknown error");
            recordDroppedBlocks();
        }
    }
}

void ReplaySession::handlePersistentItemUpdate(PlaybackBuffer& data) {
    if (!isCrossVersionMode()) {
        data.mReadPointer = data.getWritePointer();
        return;
    }

    auto const updates   = core::format::readPersistentItemUpdates(data);
    bool const fullyRead = (data.mReadPointer == data.getWritePointer());
    data.mReadPointer    = data.getWritePointer();
    if (!updates || !fullyRead) {
        recordDroppedFrames();
        return;
    }

    if (updates->entries.empty()) return;

    if (!mReplayPlayer) {
        recordDroppedItems(static_cast<uint32_t>(updates->entries.size()));
        return;
    }

    auto& level        = mReplayPlayer->getLevel();
    auto  resolveActor = [&](core::format::PersistentItemUpdateEntry const& entry) -> Actor* {
        bool const isRecordedLocal =
            entry.actorUniqueId == record::RecordedPlayerUniqueIdValue
            || entry.actorRuntimeId == record::RecordedPlayerRuntimeIdValue
            || (mRecordedLocalPlayerId && entry.actorUniqueId == mRecordedLocalPlayerId->rawID);
        if (isRecordedLocal) {
            if (mRecordedLocalPlayerId) {
                if (auto* actor = level.fetchEntity(*mRecordedLocalPlayerId, false)) return actor;
            }
            return mReplayPlayer;
        }
        if (entry.actorUniqueId != 0) {
            if (auto* actor = level.fetchEntity(ActorUniqueID{entry.actorUniqueId}, false)) return actor;
        }
        if (entry.actorRuntimeId != 0) {
            if (auto* actor = level.getRuntimeEntity(ActorRuntimeID{entry.actorRuntimeId}, false)) return actor;
        }
        return nullptr;
    };

    auto applySlot = [&](Actor& actor, core::format::PersistentItemSlotKind slot, ItemStack const& item) {
        if (mFollowedHudMirror && mFollowedHudMirror->active && &actor == mReplayPlayer) {
            switch (slot) {
            case core::format::PersistentItemSlotKind::Offhand:
                mFollowedHudMirror->savedOffhand = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorHead:
                mFollowedHudMirror->savedArmor[0] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorChest:
                mFollowedHudMirror->savedArmor[1] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorLegs:
                mFollowedHudMirror->savedArmor[2] = item;
                break;
            case core::format::PersistentItemSlotKind::ArmorFeet:
                mFollowedHudMirror->savedArmor[3] = item;
                break;
            case core::format::PersistentItemSlotKind::MainHand:
            case core::format::PersistentItemSlotKind::ArmorBody:
                break;
            }
            return;
        }
        switch (slot) {
        case core::format::PersistentItemSlotKind::MainHand:
            actor.setCarriedItem(item);
            break;
        case core::format::PersistentItemSlotKind::Offhand:
            actor.setOffhandSlot(item);
            break;
        case core::format::PersistentItemSlotKind::ArmorHead:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Head, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorChest:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Torso, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorLegs:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Legs, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorFeet:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Feet, item);
            break;
        case core::format::PersistentItemSlotKind::ArmorBody:
            actor.setArmor(SharedTypes::Legacy::ArmorSlot::Body, item);
            break;
        }
    };

    for (auto const& entry : updates->entries) {
        try {
            Actor* actor = resolveActor(entry);
            if (!actor) {
                recordDroppedItems();
                continue;
            }
            if (!entry.wasNonEmpty) {
                applySlot(*actor, entry.slot, ItemStack::EMPTY_ITEM());
                continue;
            }
            auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
            if (!tag) {
                recordDroppedItems();
                continue;
            }
            ItemStack item = ItemStack::fromTag(*tag, level);
            if (item.isNull()) {
                recordDroppedItems();
                continue;
            }
            applySlot(*actor, entry.slot, item);
        } catch (std::exception const& exception) {
            getLogger().warn("Dropping persistent item update after error: {}", exception.what());
            recordDroppedItems();
        } catch (...) {
            getLogger().warn("Dropping persistent item update after unknown error");
            recordDroppedItems();
        }
    }
}

void ReplaySession::handleMoveEntities(PlaybackBuffer& data) {

    auto dispatchMovementPacket = [this](std::shared_ptr<Packet>& packet) {
        if (!mNetworkHandler) {
            mReplayFailed = true;
            return false;
        }
        if (!packet || !packet->mHandler) {
            if (isCrossVersionMode()) {
                recordDroppedEntities();
                return true;
            }
            mReplayFailed = true;
            return false;
        }
        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        if (isCrossVersionMode()) {
            try {
                packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
            } catch (...) {
                recordDroppedEntities();
            }
        } else {
            packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
        }
        return true;
    };

    bool const observerIsFree = !mIsPaused;

    auto const markerOrCount = data.getVarInt().value();
    if (markerOrCount == 0) {
        auto const count = data.getVarInt().value();
        if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

        bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
        for (int index = 0; index < count; ++index) {
            ActorUniqueID const id{data.getVarInt64().value()};
            Vec3 const          position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
            Vec2 const          rotation{data.getFloat().value(), data.getFloat().value()};
            float const         headYaw  = data.getFloat().value();
            float const         bodyYaw  = data.getFloat().value();
            bool const          onGround = data.getBool().value();

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            auto* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor) continue;
            // The observer is the free camera; skip its recorded movement.
            if (observerIsFree && actor == mReplayPlayer) {
                continue;
            }

            auto const previousPose = replayRenderPose(*actor);
            auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            auto const currentPose  = visuals::EntityRenderPose{
                replayRenderPosition(position),
                rotation.x,
                rotation.y,
                headYaw,
                bodyYaw,
            };

            if (renderKey) {
                mEntityRenderKeys.insert_or_assign(id, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
            }

            if (isActorRiding(*actor)) {
                applyReplayRidingMovement(
                    *actor,
                    position,
                    rotation,
                    headYaw,
                    bodyYaw,
                    onGround,
                    snapMovement,
                    mCurrentTick
                );
                continue;
            }

            std::shared_ptr<Packet> packet;
            if (actor->isPlayer()) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
                if (packet) {
                    auto& move          = static_cast<MovePlayerPacket&>(*packet);
                    move.mPlayerID      = actor->getRuntimeID();
                    move.mPos           = position;
                    move.mRot           = rotation;
                    move.mYHeadRot      = headYaw;
                    move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                    setMovePlayerTeleportData(move);
                    move.mOnGround = onGround;
                }
            } else {
                auto quantizeRotation = [](float degrees) {
                    return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f));
                };

                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                if (packet) {
                    auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                    move.mRuntimeId    = actor->getRuntimeID();
                    move.mHeader->mRaw = static_cast<uchar>((onGround ? 1 : 0) | 2);
                    move.mPos          = position;
                    move.mRotX         = quantizeRotation(rotation.x);
                    move.mRotY         = quantizeRotation(rotation.y);
                    move.mRotYHead     = quantizeRotation(headYaw);
                    move.mRotYBody     = quantizeRotation(bodyYaw);
                }
            }

            if (!dispatchMovementPacket(packet)) return;

            pinReplayEntityHeadRotation(*actor, headYaw, bodyYaw);
            if (snapMovement) cancelNativeMovementInterpolation(*actor, position, rotation, headYaw);
            else applyReplayEntityMovement(*actor, position, previousPose, rotation, headYaw, mCurrentTick);
        }
        return;
    }

    auto const count = markerOrCount;
    if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

    bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    for (int index = 0; index < count; ++index) {
        ActorUniqueID const id{data.getVarInt64().value()};
        bool const          isPlayer = data.getBool().value();
        auto const          x        = data.getFloat().value();
        auto const          y        = data.getFloat().value();
        auto const          z        = data.getFloat().value();

        Vec3 const                              targetPosition{x, y, z};
        visuals::EntityRenderPose               previousPose{};
        visuals::EntityRenderPose               currentPose{};
        std::optional<visuals::EntityRenderKey> renderKey;
        std::shared_ptr<Packet>                 packet;
        Actor*                                  actor{};
        bool                                    onGround = false;
        if (isPlayer) {
            auto const pitch   = data.getFloat().value();
            auto const yaw     = data.getFloat().value();
            auto const headYaw = data.getFloat().value();
            onGround           = data.getBool().value();

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor || !actor->isPlayer()) continue;
            // The observer is the free camera; skip its recorded movement.
            if (observerIsFree && actor == mReplayPlayer) {
                continue;
            }

            previousPose = replayRenderPose(*actor);
            renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            Vec2 const rotation{pitch, yaw};
            currentPose = {
                replayRenderPosition(targetPosition),
                pitch,
                yaw,
                headYaw,
                yaw,
            };

            if (!isActorRiding(*actor)) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
                if (!packet) {
                    mReplayFailed = true;
                    return;
                }
                auto& move          = static_cast<MovePlayerPacket&>(*packet);
                move.mPlayerID      = actor->getRuntimeID();
                move.mPos           = targetPosition;
                move.mRot           = rotation;
                move.mYHeadRot      = headYaw;
                move.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
                setMovePlayerTeleportData(move);
                move.mOnGround = onGround;
            }
        } else {
            auto const header   = data.getByte().value();
            auto const rotX     = data.getByte().value();
            auto const rotY     = data.getByte().value();
            auto const headRotY = data.getByte().value();
            auto const bodyRotY = data.getByte().value();
            onGround            = (header & 1) != 0;

            if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
            actor = mReplayPlayer->getLevel().fetchEntity(id, false);
            if (!actor || actor->isPlayer()) continue;

            previousPose = replayRenderPose(*actor);
            renderKey    = replayEntityRenderKey(actor->getLevel(), id);
            Vec2 const rotation{decodeRotationByte(rotX), decodeRotationByte(rotY)};
            currentPose = {
                replayRenderPosition(targetPosition),
                rotation.x,
                rotation.y,
                decodeRotationByte(headRotY),
                decodeRotationByte(bodyRotY),
            };

            if (!isActorRiding(*actor)) {
                packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
                if (!packet) {
                    mReplayFailed = true;
                    return;
                }
                auto& move         = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
                move.mRuntimeId    = actor->getRuntimeID();
                move.mHeader->mRaw = static_cast<uchar>(header | 2);
                move.mPos          = targetPosition;
                move.mRotX         = static_cast<schar>(rotX);
                move.mRotY         = static_cast<schar>(rotY);
                move.mRotYHead     = static_cast<schar>(headRotY);
                move.mRotYBody     = static_cast<schar>(bodyRotY);
            }
        }

        if (actor && isActorRiding(*actor)) {
            if (renderKey) {
                mEntityRenderKeys.insert_or_assign(id, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
            }
            applyReplayRidingMovement(
                *actor,
                targetPosition,
                Vec2{currentPose.pitch, currentPose.yaw},
                currentPose.headYaw,
                currentPose.bodyYaw,
                onGround,
                snapMovement,
                mCurrentTick
            );
            continue;
        }

        if (!dispatchMovementPacket(packet)) return;
        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }
        if (actor) {
            Vec2 const rotation{currentPose.pitch, currentPose.yaw};
            pinReplayEntityHeadRotation(*actor, currentPose.headYaw, currentPose.bodyYaw);
            if (snapMovement) cancelNativeMovementInterpolation(*actor, targetPosition, rotation, currentPose.headYaw);
            else
                applyReplayEntityMovement(
                    *actor,
                    targetPosition,
                    previousPose,
                    rotation,
                    currentPose.headYaw,
                    mCurrentTick
                );
        }
    }
}

bool ReplaySession::applyPendingSnapshotLocalPlayer() {
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} has no pending local player to create", mReaderIndex);
        return false;
    }

    auto payload = std::move(*mPendingSnapshotLocalPlayer);
    mPendingSnapshotLocalPlayer.reset();
    if (!applyGamePacket(MinecraftPacketIds::AddPlayer, payload, true)) {
        getLogger().error("Unable to apply the CreateLocalPlayer action for replay snapshot {}", mReaderIndex);
        return false;
    }
    return true;
}

bool ReplaySession::dispatchUiPacket(std::shared_ptr<Packet> packet) {
    if (!packet || !mNetworkHandler || !packet->mHandler) return false;
    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};
    packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    return true;
}

bool ReplaySession::hasPoppableReplayScreenOpen() const {
    auto client = ll::service::getClientInstance();
    return client && isReplayPoppableScreen(client->getTopScreenName());
}

bool ReplaySession::ensureReplayScreenClosedForMutation(char const* reason) {
    if (mScreenPreview) closeScreenPreview(reason);
    if (hasPoppableReplayScreenOpen()) {
        popReplayScreen();
        if (mScreenCloseWaitTicks < 20) {
            ++mScreenCloseWaitTicks;
            mWaitingForScreenClose.store(true, std::memory_order_release);
            return false;
        }
        getLogger().warn(
            "Timed out waiting for replay screen to close before {}; proceeding after {} ticks",
            reason,
            mScreenCloseWaitTicks
        );
    }
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    return true;
}

// Container screens and server forms are only previewed for a followed, settled replay; every other case skips.
bool ReplaySession::trackScreenPacket(MinecraftPacketIds packetId, std::string_view payload) {
    bool const isOpener = isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ShowModalForm;
    if (!isOpener) {
        int closeId = static_cast<int>(ContainerID::None);
        if (packetId == MinecraftPacketIds::ContainerClose) {
            if (auto packet = MinecraftPackets::createPacket(packetId)) {
                ReadOnlyBinaryStream stream(payload, false);
                if (packet->read(stream) && stream.ensureReadCompleted()) {
                    closeId = static_cast<int>(static_cast<ContainerClosePacket const&>(*packet).mContainerId);
                }
            }
        }
        // ContainerClose leaves a form alone and matches its container ID (unless None); ClientboundCloseScreen closes
        // whichever screen is open.
        auto const closes = [&](MinecraftPacketIds opener, int openId) {
            if (packetId != MinecraftPacketIds::ContainerClose) return true;
            if (!isContainerScreenOpener(opener)) return false;
            return closeId == static_cast<int>(ContainerID::None) || openId == closeId;
        };
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->openTick > mCurrentTick || !closes(it->packetId, it->id)) continue;
            if (it->closeTick < 0) it->closeTick = mCurrentTick;
            break;
        }
        // A seek records every packet it crosses and decides the screen once, at the landing tick.
        if (mSeekTargetTick < 0 && mScreenPreview && closes(mScreenPreview->packetId, mScreenPreview->id)) {
            closeScreenPreview(packetId == MinecraftPacketIds::ContainerClose ? "recordedClose" : "closeScreen");
            popReplayScreen();
        }
        return true;
    }

    int                     id = 0;
    std::shared_ptr<Packet> decodedPacket;
    if (isContainerScreenOpener(packetId)) {
        decodedPacket = MinecraftPackets::createPacket(packetId);
        if (!decodedPacket) return true;
        ReadOnlyBinaryStream stream(payload, false);
        if (!decodedPacket->read(stream) || !stream.ensureReadCompleted()) return true;
        if (packetId == MinecraftPacketIds::ContainerOpen) {
            auto const& open = static_cast<ContainerOpenPacket const&>(*decodedPacket);
            // The player inventory screen is not previewed and must not enter mRecordedScreens or close active ones.
            if (open.mType == SharedTypes::Legacy::ContainerType::Inventory) return true;
            id = static_cast<int>(open.mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateTrade) {
            id = static_cast<int>(static_cast<UpdateTradePacket const&>(*decodedPacket).mContainerId);
        } else if (packetId == MinecraftPacketIds::UpdateEquip) {
            id = static_cast<int>(static_cast<UpdateEquipPacket const&>(*decodedPacket).mContainerId);
        }
    }

    if (packetId == MinecraftPacketIds::UpdateTrade) {
        // Trade offer refreshes arrive as additional UpdateTrade packets on the same container ID; update in place
        // instead of creating duplicate intervals or reopening the screen.
        for (auto it = mRecordedScreens.rbegin(); it != mRecordedScreens.rend(); ++it) {
            if (it->packetId == MinecraftPacketIds::UpdateTrade && it->id == id && it->openTick <= mCurrentTick
                && (it->closeTick < 0 || it->closeTick > mCurrentTick)) {
                it->payload = std::string(payload);
                if (mSeekTargetTick < 0) {
                    if (mScreenPreview && mScreenPreview->packetId == MinecraftPacketIds::UpdateTrade
                        && mScreenPreview->id == id) {
                        (void)dispatchUiPacket(std::move(decodedPacket));
                    } else {
                        if (mScreenPreview) {
                            closeScreenPreview("replaced");
                            popReplayScreen();
                        }
                        openScreenPreview(*it);
                    }
                }
                return true;
            }
        }
    }

    // Reads repeat after a backward seek, so an interval is only recorded once.
    RecordedScreen const* screen = nullptr;
    for (auto& record : mRecordedScreens) {
        if (record.closeTick < 0 && record.openTick < mCurrentTick) record.closeTick = mCurrentTick;
        if (record.packetId == packetId && record.id == id && record.openTick == mCurrentTick) screen = &record;
    }
    if (!screen) screen = &mRecordedScreens.emplace_back(packetId, id, mCurrentTick, -1, std::string(payload));

    if (mSeekTargetTick >= 0) return true;
    if (mScreenPreview && !mScreenPreview->shows(*screen)) {
        closeScreenPreview("replaced");
        popReplayScreen();
    }
    openScreenPreview(*screen);
    return true;
}

void ReplaySession::openScreenPreview(RecordedScreen const& screen) {
    auto packet = MinecraftPackets::createPacket(screen.packetId);
    if (!packet) return;
    ReadOnlyBinaryStream stream(screen.payload, false);
    if (!packet->read(stream) || !stream.ensureReadCompleted()) return;

    auto* const open =
        screen.packetId == MinecraftPacketIds::ContainerOpen ? &static_cast<ContainerOpenPacket&>(*packet) : nullptr;
    auto* const trade =
        screen.packetId == MinecraftPacketIds::UpdateTrade ? &static_cast<UpdateTradePacket&>(*packet) : nullptr;
    auto* const equip =
        screen.packetId == MinecraftPacketIds::UpdateEquip ? &static_cast<UpdateEquipPacket&>(*packet) : nullptr;
    bool const container = isContainerScreenOpener(screen.packetId);
    int const  type      = open  ? static_cast<int>(open->mType)
                         : trade ? static_cast<int>(trade->mType)
                         : equip ? static_cast<int>(equip->mType)
                                 : -1;
    auto const entityId  = open  ? open->mEntityUniqueID.get()
                         : trade ? trade->mEntityUniqueID.get()
                         : equip ? equip->mEntityUniqueID.get()
                                 : ActorUniqueID{-1};
    auto const entityRaw = entityId.rawID;
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();

    char const* action      = "inject";
    int         blockEntity = -1;
    if (!mReplayPlayer || !mReplayWorldJoined || !mNetworkHandler) action = "skip:noWorld";
    else if (!following) action = "skip:notFollowing";
    else if (mSeekTargetTick >= 0 || mIsProcessingSnapshot || mPendingSnapshotApply || mPendingReplayDimension)
        action = "skip:seeking";
    // The export waits for a menu-free scene while it initializes; finishExportTimelineInitialization reopens it.
    else if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) action = "skip:exportInit";
    else if (mScreenPreview) action = "skip:alreadyOpen";
    else if (open) {
        if (auto const skip = containerPreviewSkip(*mReplayPlayer, *open, blockEntity)) action = skip;
    } else if (trade || equip) {
        if (entityRaw != -1 && entityRaw != 0 && !mReplayPlayer->getLevel().fetchEntity(entityId, false)) {
            action = "skip:entityMissing";
        }
    }

    char const* const screenKind = open ? "container" : trade ? "trade" : equip ? "equip" : "form";
    bool const        injecting  = std::string_view(action) == "inject";
    if (injecting || screen.openTick != mLastScreenSkipTick || action != mLastScreenSkipAction) {
        getLogger().info(
            "screenPreview open action={} screen={} id={} type={} entity={} blockEntity={} following={} tick={} "
            "openTick={}",
            action,
            screenKind,
            screen.id,
            type,
            entityRaw,
            blockEntity,
            following,
            mCurrentTick,
            screen.openTick
        );
    }
    if (!injecting) {
        if (std::string_view(action) == "skip:inventory") mTriedScreenOpenTick = screen.openTick;
        mLastScreenSkipTick   = screen.openTick;
        mLastScreenSkipAction = action;
        return;
    }

    mTriedScreenOpenTick = screen.openTick;
    mLastScreenSkipTick  = -1;
    mLastScreenSkipAction.clear();
    mScreenPreview      = ScreenPreview{screen.packetId, screen.id, type, screen.openTick, entityRaw};
    mScreenPreviewTicks = 0;
    if (container) visuals::setReplayContainerKeepOpen(true);
    (void)dispatchUiPacket(std::move(packet));
}

void ReplaySession::closeScreenPreview(char const* reason) {
    if (!mScreenPreview) return;
    auto const preview   = *mScreenPreview;
    bool const container = isContainerScreenOpener(preview.packetId);
    if (container) visuals::setReplayContainerKeepOpen(false);
    char const* const screenKind = preview.packetId == MinecraftPacketIds::ContainerOpen ? "container"
                                 : preview.packetId == MinecraftPacketIds::UpdateTrade   ? "trade"
                                 : preview.packetId == MinecraftPacketIds::UpdateEquip   ? "equip"
                                                                                         : "form";
    getLogger().info(
        "screenPreview close reason={} screen={} id={} type={} openTick={} tick={} keepOpenOverrides={}",
        reason,
        screenKind,
        preview.id,
        preview.type,
        preview.openTick,
        mCurrentTick,
        visuals::replayContainerKeepOpenOverrides()
    );
    if (mReplayPlayer && mReplayWorldJoined && mNetworkHandler) {
        if (!container) {
            if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
                (void)dispatchUiPacket(std::move(packet));
            }
        } else if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ContainerClose)) {
            auto& close                 = static_cast<ContainerClosePacket&>(*packet);
            close.mContainerId          = static_cast<ContainerID>(preview.id);
            close.mContainerType        = static_cast<SharedTypes::Legacy::ContainerType>(preview.type);
            close.mServerInitiatedClose = true;
            (void)dispatchUiPacket(std::move(packet));
        }
    }
    mScreenPreview.reset();
    mScreenPreviewTicks = 0;
}

void ReplaySession::updateScreenPreview() {
    bool const following = visuals::isReplaySubjectViewDriven() && visuals::isReplaySubjectRecorder();
    if (!mScreenPreview) {
        // Following the recorder again shows the screen it still has open, tried once per interval.
        if (!following) mTriedScreenOpenTick = -1;
        else if (auto const* wanted = recordedScreenOpenAt(mCurrentTick);
                 wanted && wanted->openTick != mTriedScreenOpenTick && mSeekTargetTick < 0
                 && mRequestedSeekTick.load(std::memory_order_acquire) < 0 && mScreenCloseWaitTicks == 0) {
            openScreenPreview(*wanted);
        }
        return;
    }
    ++mScreenPreviewTicks;
    // A native screen would keep the dimension loading screen from clearing, so it closes before the transition.
    if (!following) closeScreenPreview("followEnded");
    else if (mPendingReplayDimension) closeScreenPreview("dimension");
    else if (mSeekTargetTick < 0 && mScreenPreviewTicks >= 4) {
        if (auto client = ll::service::getClientInstance(); client && client->getTopScreenName() == "hud_screen") {
            auto const preview = *mScreenPreview;
            visuals::setReplayContainerKeepOpen(false);
            mScreenPreview.reset();
            mScreenPreviewTicks = 0;
            getLogger().info(
                "screenPreview closed natively id={} type={} openTick={} tick={}",
                preview.id,
                preview.type,
                preview.openTick,
                mCurrentTick
            );
            return;
        }
    }
    if (!mScreenPreview) popReplayScreen();
}

// The landing tick has applied every action before it, so a screen opened earlier and not yet closed is the one to
// show.
ReplaySession::RecordedScreen const* ReplaySession::recordedScreenOpenAt(int tick) const {
    RecordedScreen const* wanted = nullptr;
    for (auto const& record : mRecordedScreens) {
        if (record.openTick < tick && (record.closeTick < 0 || record.closeTick >= tick)) wanted = &record;
    }
    return wanted;
}

void ReplaySession::syncScreenPreviewAfterSeek() {
    auto const* wanted = recordedScreenOpenAt(mCurrentTick);
    if (mScreenPreview && wanted && mScreenPreview->shows(*wanted)) return;
    closeScreenPreview("seek");
    if (wanted) openScreenPreview(*wanted);
    else popReplayScreen();
}

void ReplaySession::warnSkippedCustomPacket(std::string_view reason) {
    if (mSkippedCustomPacketWarnings >= MaxSkippedCustomPacketWarnings) return;
    ++mSkippedCustomPacketWarnings;
    if (mSkippedCustomPacketWarnings == MaxSkippedCustomPacketWarnings) {
        getLogger().warn(
            "Skipping replay custom runtime packet ({}); further occurrences in this session will be suppressed",
            reason
        );
    } else {
        getLogger().warn("Skipping replay custom runtime packet ({})", reason);
    }
}

bool ReplaySession::applyGamePacket(MinecraftPacketIds packetId, std::string_view payload, bool recordedLocalPlayer) {
    if (isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ContainerClose
        || packetId == MinecraftPacketIds::ShowModalForm || packetId == MinecraftPacketIds::ClientboundCloseScreen) {
        return trackScreenPacket(packetId, payload);
    }
    // An older recording may still carry packets the recorder now ignores.
    if (describePacketLifecycle(packetId).lifecycle == PacketLifecycle::Ignore) return true;
    // Registration handshakes belong only to the live peer connection and must not mutate PacketPeers during replay.
    if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket
        && (playback::packet::isLeviLaminaRegisterPacket(payload)
            || playback::packet::isIgnoredCustomPacket(payload))) {
        return true;
    }
    // The client registry is built once; the recorded table already went in at login in place of the local one.
    if (packetId == MinecraftPacketIds::ItemRegistryPacket
        && mRecordedItemRegistryApplied.load(std::memory_order_acquire)) {
        return true;
    }
    if (isCrossVersionMode() && mMeta.storageVersion > 0
        && (packetId == MinecraftPacketIds::UpdateBlock || packetId == MinecraftPacketIds::UpdateBlockSynced
            || packetId == MinecraftPacketIds::UpdateSubChunkBlocks)) {
        return true;
    }

    if (!mNetworkHandler) {
        if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
            warnSkippedCustomPacket("unable to create or bind handler");
            return true;
        }
        getLogger().error("Unable to bind replay game packet {}: network handler unavailable", static_cast<int>(packetId));
        return false;
    }
    auto packet = MinecraftPackets::createPacket(packetId);
    if (!packet || !packet->mHandler) {
        if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
            warnSkippedCustomPacket("unable to create or bind handler");
            return true;
        }
        if (isCrossVersionMode()) {
            getLogger().warn(
                "Dropping unsupported replay game packet {} in cross-version mode",
                static_cast<int>(packetId)
            );
            recordDroppedPacket();
            return true;
        }
        getLogger().error("Unable to create or bind replay game packet {}", static_cast<int>(packetId));
        return false;
    }

    // MobArmorEquipmentPacket has no custom ctor initializing mSerializationMode, so the factory's
    // default (network-context dependent) can disagree with the mode the recorder used to write it.
    if (packetId == MinecraftPacketIds::MobArmorEquipment) {
        [](auto& pkt) {
            if constexpr (requires { pkt.setSerializationMode(SerializationMode::SemanticSideBySideLogOnMismatch); }) {
                pkt.setSerializationMode(SerializationMode::SemanticSideBySideLogOnMismatch);
            }
        }(*packet);
    }

    ReadOnlyBinaryStream stream(payload, false);
    if (isCrossVersionMode()) {
        bool readOk = false;
        try {
            readOk = static_cast<bool>(packet->read(stream)) && static_cast<bool>(stream.ensureReadCompleted());
        } catch (std::exception const& exception) {
            if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
                warnSkippedCustomPacket("unable to read or deserialize payload");
                return true;
            }
            getLogger().warn(
                "Dropping replay game packet {} after read error: {}",
                static_cast<int>(packetId),
                exception.what()
            );
            recordDroppedPacket();
            return true;
        } catch (...) {
            if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
                warnSkippedCustomPacket("unable to read or deserialize payload");
                return true;
            }
            getLogger().warn(
                "Dropping replay game packet {} after unknown read error",
                static_cast<int>(packetId)
            );
            recordDroppedPacket();
            return true;
        }
        if (!readOk) {
            if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
                warnSkippedCustomPacket("unable to read or deserialize payload");
                return true;
            }
            getLogger().warn(
                "Dropping unreadable replay game packet {} in cross-version mode",
                static_cast<int>(packetId)
            );
            recordDroppedPacket();
            return true;
        }
    } else {
        bool const readOk    = static_cast<bool>(packet->read(stream));
        bool const completed = readOk && static_cast<bool>(stream.ensureReadCompleted());
        if (!readOk || !completed) {
            if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
                warnSkippedCustomPacket("unable to read or deserialize payload");
                return true;
            }
            getLogger().error("Unable to read or deserialize replay game packet {}", static_cast<int>(packetId));
            return false;
        }
    }

    if (packetId == MinecraftPacketIds::SetTime) {
        mReplayTime = static_cast<SetTimePacket const&>(*packet).mTime;
    }

    if (packetId == MinecraftPacketIds::GameRulesChanged) {
        auto&       rulesPacket          = static_cast<GameRulesChangedPacket&>(*packet);
        auto const& rules                = *rulesPacket.mRuleData->mRules;
        bool        hasTimeOrWeatherRule = false;
        for (auto const& rule : rules) {
            auto const& ruleName = *rule.mName;
            auto const  ruleType = static_cast<GameRule::Type>(rule.mType);
            if (equalsIgnoreCase(ruleName, "dodaylightcycle")) {
                if (ruleType == GameRule::Type::Bool) {
                    if (auto const* value = std::get_if<bool>(&(*rule.mValue))) mRecordedDoDaylightCycle = *value;
                }
                hasTimeOrWeatherRule = true;
            } else if (equalsIgnoreCase(ruleName, "doweathercycle")) {
                if (ruleType == GameRule::Type::Bool) {
                    if (auto const* value = std::get_if<bool>(&(*rule.mValue))) mRecordedDoWeatherCycle = *value;
                }
                hasTimeOrWeatherRule = true;
            }
        }
        if (hasTimeOrWeatherRule) {
            std::vector<GameRule> filtered;
            filtered.reserve(rules.size());
            for (auto const& rule : rules) {
                auto const& ruleName = *rule.mName;
                if (equalsIgnoreCase(ruleName, "dodaylightcycle")
                    || equalsIgnoreCase(ruleName, "doweathercycle")) {
                    continue;
                }
                filtered.push_back(rule);
            }
            enforceReplayWorldTime();
            if (filtered.empty()) return true;
            *rulesPacket.mRuleData->mRules = std::move(filtered);
        }
    }

    bool weatherEventChanged = false;
    if (packetId == MinecraftPacketIds::LevelEvent) {
        auto const eventId = static_cast<SharedTypes::Legacy::LevelEvent>(
            static_cast<int>(static_cast<LevelEventPacket const&>(*packet).mEventId)
        );
        switch (eventId) {
        case SharedTypes::Legacy::LevelEvent::StartRaining:
            mRecordedRainLevel  = 1.0f;
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StopRaining:
            mRecordedRainLevel  = 0.0f;
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StartThunderstorm:
            mRecordedLightningLevel = 1.0f;
            weatherEventChanged     = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StopThunderstorm:
            mRecordedLightningLevel = 0.0f;
            weatherEventChanged     = true;
            break;
        default:
            break;
        }
    }

    if (packetId == MinecraftPacketIds::PlayerList) {
        auto& playerList = static_cast<PlayerListPacket&>(*packet);
        [&](auto& listPkt) {
            auto& entries = *listPkt.mEntries;
            if constexpr (requires { listPkt.mAction; }) {
                if (listPkt.mAction == PlayerListPacketType::Add) {
                    for (auto const& entry : entries) {
                        std::string uuid = entry.mUUID->asString();
                        if (uuid.empty()) continue;
                        bool const recorder =
                            mRecordedLocalPlayerId && entry.mId->rawID == mRecordedLocalPlayerId->rawID;
                        noteReplayIdentity(std::move(uuid), *entry.mName, ActorUniqueID{entry.mId->rawID}, recorder);
                    }
                    for (auto& entry : entries) {
                        if (!hasUsableReplaySkin(*entry.mSkin)) {
                            getLogger().debug(
                                "Replay player-list entry '{}' has no usable skin data; using the default skin",
                                *entry.mName
                            );
                            *entry.mSkin = createTrustedDefaultSkin();
                            if (!entry.mSkin->mSkinImpl) continue;
                        }
                        entry.mSkin->mSkinImpl->mObject.mIsPrimaryUser = false;
                        entry.mSkin->mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
                    }
                } else if (listPkt.mAction == PlayerListPacketType::Remove) {
                    std::string const choice      = userReplaySubjectChoice();
                    bool              subjectLeft = false;
                    for (auto const& entry : entries) {
                        auto const uuid = entry.mUUID->asString();
                        if (uuid.empty()) continue;
                        if (!choice.empty() && uuid == choice) subjectLeft = true;
                        forgetReplayIdentity(uuid);
                    }
                    if (subjectLeft) {
                        getLogger().debug("replay subject left uuid={} tick={} fallback=recorder", choice, mCurrentTick);
                        setReplaySubjectChoice({});
                    } else {
                        rebindReplaySubject();
                    }
                }
            } else {
                // 26.40+ carries the action per entry (variant of RemoveEntry / AddEntry) instead of on the packet.
                std::string const choice      = userReplaySubjectChoice();
                bool              removedAny  = false;
                bool              subjectLeft = false;
                for (auto& entry : entries) {
                    std::visit(
                        [&](auto& item) {
                            if constexpr (requires { item.mSkin; }) {
                                if (std::string uuid = item.mUUID->asString(); !uuid.empty()) {
                                    bool const recorder =
                                        mRecordedLocalPlayerId && item.mId->rawID == mRecordedLocalPlayerId->rawID;
                                    noteReplayIdentity(
                                        std::move(uuid),
                                        *item.mName,
                                        ActorUniqueID{item.mId->rawID},
                                        recorder
                                    );
                                }
                                if (!hasUsableReplaySkin(*item.mSkin)) {
                                    getLogger().debug(
                                        "Replay player-list entry '{}' has no usable skin data; using the default skin",
                                        *item.mName
                                    );
                                    *item.mSkin = createTrustedDefaultSkin();
                                    if (!item.mSkin->mSkinImpl) return;
                                }
                                item.mSkin->mSkinImpl->mObject.mIsPrimaryUser = false;
                                item.mSkin->mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
                            } else {
                                auto const uuid = item.mUUID->asString();
                                if (uuid.empty()) return;
                                removedAny = true;
                                if (!choice.empty() && uuid == choice) subjectLeft = true;
                                forgetReplayIdentity(uuid);
                            }
                        },
                        entry
                    );
                }
                if (subjectLeft) {
                    getLogger().debug("replay subject left uuid={} tick={} fallback=recorder", choice, mCurrentTick);
                    setReplaySubjectChoice({});
                } else if (removedAny) {
                    rebindReplaySubject();
                }
            }
        }(playerList);
    }

    if (packetId == MinecraftPacketIds::PlayerSkin) {
        // Same rule as the player list: a recorded skin must never be treated as the viewer's own.
        auto& skin = *static_cast<PlayerSkinPacket&>(*packet).mSkin;
        if (!hasUsableReplaySkin(skin)) {
            getLogger().debug("Skipping a replay player skin packet without usable skin data");
            return true;
        }
        skin.mSkinImpl->mObject.mIsPrimaryUser = false;
        skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
    }

    if (packetId == MinecraftPacketIds::ChangeDimension) {
        if (!mReplayPlayer) return false;
        auto const&        change   = static_cast<ChangeDimensionPacket const&>(*packet);
        auto const&        position = *change.mPos;
        auto const&        rotation = mReplayPlayer->getRotation();
        PlaybackView const view{position.x, position.y, position.z, rotation.y, rotation.x};
        (void)ensureReplayDimension(*change.mDimensionId, view);
        return !mReplayFailed;
    }

    ActorUniqueID  entityId{};
    ActorRuntimeID runtimeId{};
    Vec3           entityPosition{};
    bool           addsEntity = true;
    switch (packetId) {
    case MinecraftPacketIds::AddActor: {
        auto const& addActor = static_cast<AddActorPacket const&>(*packet);
        entityId             = *addActor.mEntityId;
        runtimeId            = *addActor.mRuntimeId;
        entityPosition       = *addActor.mPos;
        break;
    }
    case MinecraftPacketIds::AddItemActor: {
        auto const& addItem = static_cast<AddItemActorPacket const&>(*packet);
        entityId            = *addItem.mId;
        runtimeId           = *addItem.mRuntimeId;
        entityPosition      = *addItem.mPos;
        break;
    }
    case MinecraftPacketIds::AddPainting: {
        auto const& addPainting = static_cast<AddPaintingPacket const&>(*packet);
        entityId                = *addPainting.mEntityId;
        runtimeId               = *addPainting.mRuntimeId;
        entityPosition          = *addPainting.mPos;
        break;
    }
    case MinecraftPacketIds::AddPlayer: {
        auto& addPlayer = static_cast<AddPlayerPacket&>(*packet);
        entityPosition  = *addPlayer.mPos;
        entityId        = [&](auto& pkt) -> ActorUniqueID {
            if constexpr (requires { pkt.mAbilitiesData; }) {
                std::optional<ActorUniqueID> sourceId;
                if (recordedLocalPlayer) {
                    sourceId = *pkt.mAbilitiesData->mTargetPlayer;
                } else if (auto client = ll::service::getClientInstance(); client && client->getLocalPlayer()) {
                    sourceId = client->getLocalPlayer()->getOrCreateUniqueID();
                }
                if (sourceId) {
                    if (pkt.mAbilitiesData->mTargetPlayer->rawID == sourceId->rawID) {
                        pkt.mAbilitiesData->mTargetPlayer = record::RecordedPlayerUniqueId;
                    }
                    for (auto& link : *pkt.mLinks) {
                        if (link.A->rawID == sourceId->rawID) link.A = record::RecordedPlayerUniqueId;
                        if (link.B->rawID == sourceId->rawID) link.B = record::RecordedPlayerUniqueId;
                    }
                }
                return *pkt.mAbilitiesData->mTargetPlayer;
            } else {
                return *pkt.mEntityId;
            }
        }(addPlayer);
        runtimeId = *addPlayer.mRuntimeId;
        if (mReplayPlayer && *addPlayer.mUuid == mce::UUID{}) {
            // Older snapshots built from AddPlayerPacketPayload left other players' UUIDs all-zero; recover them from
            // the player list so the spawned RemotePlayer resolves its recorded skin.
            auto const& entries = mReplayPlayer->getLevel().getPlayerList();
            mce::UUID   byName{};
            for (auto const& [uuid, listed] : entries) {
                if (uuid == mce::UUID{}) continue;
                if (listed.mId->rawID == entityId.rawID) {
                    addPlayer.mUuid = uuid;
                    byName          = mce::UUID{};
                    break;
                }
                if (byName == mce::UUID{} && !addPlayer.mName->empty() && *listed.mName == *addPlayer.mName) {
                    byName = uuid;
                }
            }
            if (*addPlayer.mUuid == mce::UUID{} && byName != mce::UUID{}) {
                addPlayer.mUuid = byName;
            }
        }
        if (recordedLocalPlayer && mReplayPlayer && *addPlayer.mName == "__playback_" + addPlayer.mUuid->asString()) {
            // Older snapshots kept the original name in the player list under the synthetic UUID.
            auto const& entries = mReplayPlayer->getLevel().getPlayerList();
            auto const  entry   = entries.find(*addPlayer.mUuid);
            if (entry != entries.end() && !entry->second.mName->empty()) {
                *addPlayer.mName = *entry->second.mName;
            }
        }
        if (addPlayer.mPlayerGameType == GameType::Default || addPlayer.mPlayerGameType == GameType::Undefined) {
            auto applyInferredGameType = [&](LayeredAbilities const& abilities) {
                if (abilities.getBool(AbilitiesIndex::NoClip)) {
                    addPlayer.mPlayerGameType = GameType::Spectator;
                } else if (abilities.getBool(AbilitiesIndex::Instabuild)) {
                    addPlayer.mPlayerGameType = GameType::Creative;
                } else if (abilities.getBool(AbilitiesIndex::Build) || abilities.getBool(AbilitiesIndex::Mine)) {
                    addPlayer.mPlayerGameType = GameType::Survival;
                } else {
                    addPlayer.mPlayerGameType = GameType::Adventure;
                }
            };
            [&](auto const& pkt) {
                if constexpr (requires { pkt.mAbilitiesData; }) {
                    LayeredAbilities abilities;
                    pkt.mAbilitiesData->fillIn(abilities);
                    applyInferredGameType(abilities);
                } else {
                    applyInferredGameType(*pkt.mAbilities);
                }
            }(addPlayer);
        }
        break;
    }
    default:
        addsEntity = false;
        break;
    }

    if (addsEntity && mReplayPlayer) {
        auto& level            = mReplayPlayer->getLevel();
        auto* uniqueCollision  = level.fetchEntity(entityId, false);
        auto* runtimeCollision = level.getRuntimeEntity(runtimeId, false);
        if (uniqueCollision || runtimeCollision) {
            getLogger().warn(
                "Skipping conflicting replay entity packet {} (unique={}, runtime={})",
                packet->getName(),
                entityId.rawID,
                runtimeId.rawID
            );
            return true;
        }

        // Recorded IDs never raise the runtime-id allocator: that made native code drop the real local player.
    }

    if (mSeekChunksDeferred && !mIsProcessingSnapshot) {
        if (holdSeekBlockPacket(*packet, payload)) return true;
        if (addsEntity) {
            // An entity added to a column the client has not loaded may never be placed, so its chunk lands first.
            ChunkPos const column{
                static_cast<int>(std::floor(entityPosition.x)) >> 4,
                static_cast<int>(std::floor(entityPosition.z)) >> 4
            };
            auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
            if (replayDimension && mSeekLatestLevelChunks.contains(column)) {
                auto chunk = replayDimension->mChunkSource->getExistingChunk(column);
                if (!chunk || chunk->mIsEmptyClientChunk
                    || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                    flushSeekChunks();
                    if (mReplayFailed) return false;
                    mSeekReleasedPackets.push_back(
                        SeekReleasedPacket{packetId, std::string(payload), recordedLocalPlayer}
                    );
                    mSeekTickInterrupted = mChunkInjectionPending;
                    if (!mChunkInjectionPending) return releaseSeekPackets();
                    return true;
                }
            }
        }
    }

    // Must also run while chunks are streaming: a seek keeps applying block updates between batches.
    if (!mIsProcessingSnapshot) invalidateSnapshotColumns(*packet);

    // Texture updates do not create the map. A recording that started after the map was created never carries the
    // creation packet, so the level has to own the map before the native handler will keep its pixels.
    if (packetId == MinecraftPacketIds::MapData && mReplayPlayer) {
        auto& mapPacket = static_cast<ClientboundMapItemDataPacket&>(*packet);
        if (!mapPacket.mMapPixels->empty()) {
            auto& level = mReplayPlayer->getLevel();
            for (auto const& id : collectMapPacketIds(mapPacket)) {
                if (level.getMapSavedData(id)) continue;
                (void)level.createMapSavedData(
                    id,
                    mapPacket.mMapOrigin,
                    DimensionType{static_cast<int>(mapPacket.mDimension)},
                    static_cast<int>(mapPacket.mScale)
                );
            }
        }
    }

    if (packetId == MinecraftPacketIds::RemoveActor && mScreenPreview && mScreenPreview->entityRaw != -1) {
        auto const id = *static_cast<RemoveActorPacket const&>(*packet).mEntityId;
        if (mScreenPreview->entityRaw == id.rawID) {
            closeScreenPreview("entityRemoved");
            popReplayScreen();
        }
    }

    mInjectingPacket.store(packet.get(), std::memory_order_release);
    InjectionReset reset{mInjectingPacket};

    // The recorded local player's inventory packets land on the observer, which is what the HUD draws. While another
    // player's HUD is shown they would overwrite it, so they update the saved slots the restore puts back instead.
    if (mFollowedHudMirror && mFollowedHudMirror->active && divertRecordedHudPacket(*packet, *mFollowedHudMirror)) {
        return true;
    }

    if (isCrossVersionMode()) {
        try {
            packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
        } catch (std::exception const& exception) {
            getLogger().warn(
                "Dropping replay game packet {} after handler error: {}",
                static_cast<int>(packetId),
                exception.what()
            );
            recordDroppedPacket();
            return true;
        } catch (...) {
            getLogger().warn(
                "Dropping replay game packet {} after unknown handler error",
                static_cast<int>(packetId)
            );
            recordDroppedPacket();
            return true;
        }
    } else {
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }

    if (packetId == MinecraftPacketIds::SetTime || weatherEventChanged) {
        enforceReplayWorldTime();
    }

    if (mReplayPlayer) {
        std::string const subject = [&]() -> std::string {
            std::string const choice = replaySubjectChoice();
            if (!choice.empty()) return choice;
            if (!mRecordedLocalPlayerId) return {};
            std::lock_guard lock(mReplayPlayersMutex);
            for (auto const& [uuid, record] : mReplayPlayers) {
                if (record.id == *mRecordedLocalPlayerId) return uuid;
            }
            return {};
        }();
        if (!subject.empty() && packetId == MinecraftPacketIds::PlayerSkin) {
            auto const& skinPacket = static_cast<PlayerSkinPacket const&>(*packet);
            if (skinPacket.mUUID->asString() == subject && hasUsableReplaySkin(*skinPacket.mSkin)) {
                applyObserverSkin(*skinPacket.mSkin);
                getLogger().debug("replay observer skin refreshed uuid={}", subject);
            }
        } else if (!subject.empty() && packetId == MinecraftPacketIds::PlayerList) {
            auto const& playerList = static_cast<PlayerListPacket const&>(*packet);
            [&](auto const& listPkt) {
                if constexpr (requires { listPkt.mAction; }) {
                    if (listPkt.mAction == PlayerListPacketType::Add) {
                        for (auto const& entry : *listPkt.mEntries) {
                            if (entry.mUUID->asString() != subject || !hasUsableReplaySkin(*entry.mSkin)) continue;
                            applyObserverSkin(*entry.mSkin);
                            getLogger().debug("replay observer skin refreshed uuid={}", subject);
                            break;
                        }
                    }
                } else {
                    bool refreshed = false;
                    for (auto const& entry : *listPkt.mEntries) {
                        std::visit(
                            [&](auto const& item) {
                                if constexpr (requires { item.mSkin; }) {
                                    if (item.mUUID->asString() != subject || !hasUsableReplaySkin(*item.mSkin)) return;
                                    applyObserverSkin(*item.mSkin);
                                    getLogger().debug("replay observer skin refreshed uuid={}", subject);
                                    refreshed = true;
                                }
                            },
                            entry
                        );
                        if (refreshed) break;
                    }
                }
            }(playerList);
        }
    }

    if (packetId == MinecraftPacketIds::MapData && mReplayPlayer) {
        auto& map   = static_cast<ClientboundMapItemDataPacket&>(*packet);
        auto& level = mReplayPlayer->getLevel();
        if (!map.mMapPixels->empty()) {
            for (auto const& id : collectMapPacketIds(map)) {
                auto* saved = level.getMapSavedData(id);
                if (!saved) {
                    saved = &level.createMapSavedData(
                        id,
                        map.mMapOrigin,
                        DimensionType{static_cast<int>(map.mDimension)},
                        static_cast<int>(map.mScale)
                    );
                }
                if (saved->mPixels->empty()) {
                    map.applyToMap(*saved, false);
                }
            }
        }
    }

    if (addsEntity) mRecordedEntityIds.emplace(entityId);

    if ((packetId == MinecraftPacketIds::AddActor || packetId == MinecraftPacketIds::AddItemActor
         || packetId == MinecraftPacketIds::AddPainting)
        && mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        if (auto* actor = level.fetchEntity(entityId, false)) {
            auto const position = actor->getPosition();
            auto const rotation = actor->getRotation();
            if (mSeekTargetTick >= 0 && mSnapMovementDuringSeek) {
                cancelNativeMovementInterpolation(*actor, position, rotation, rotation.y);
            } else {
                syncReplayRenderTransform(*actor, position, rotation);
            }
            if (auto const renderKey = replayEntityRenderKey(level, entityId)) {
                auto const pose = replayRenderPose(*actor);
                mEntityRenderKeys.insert_or_assign(entityId, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, pose, pose);
            }
        }
    }

    if (packetId == MinecraftPacketIds::AddPlayer && mReplayPlayer) {
        auto const& addPlayer = static_cast<AddPlayerPacket const&>(*packet);
        if (recordedLocalPlayer) mRecordedLocalPlayerId = entityId;
        std::string uuid = addPlayer.mUuid->asString();
        std::string name = *addPlayer.mName;
        if (!uuid.empty()) rememberReplayPlayer(std::move(uuid), std::move(name), entityId, recordedLocalPlayer);
        // A player who never moves again has no movement action to seed the pose history a first-person view reads.
        auto& level = mReplayPlayer->getLevel();
        if (auto* actor = level.fetchEntity(entityId, false)) {
            if (actor->isPlayer()) {
                auto&       player  = static_cast<Player&>(*actor);
                auto const& entries = level.getPlayerList();
                auto const  entry   = entries.find(*addPlayer.mUuid);
                if (entry != entries.end() && hasUsableReplaySkin(*entry->second.mSkin)) {
                    player.updateSkin(*entry->second.mSkin, static_cast<int>(player.getClientSubId()));
                    player.mFirstPersonAnimationComponent.reset();
                    getLogger()
                        .debug("replay skin applied name={} uuid={}", *addPlayer.mName, addPlayer.mUuid->asString());
                }
                if (player.getStatusFlag(ActorFlags::Gliding)) {
                    updateReplayGlidingTicks(player, true);
                }
            }
            if (auto const renderKey = replayEntityRenderKey(level, entityId)) {
                auto const pose = replayRenderPose(*actor);
                mEntityRenderKeys.insert_or_assign(entityId, *renderKey);
                visuals::queueReplayEntityPose(*renderKey, pose, pose);
            }
        }
        rebindReplaySubject();
    }

    switch (packetId) {
    case MinecraftPacketIds::RemoveActor: {
        auto const id = *static_cast<RemoveActorPacket const&>(*packet).mEntityId;
        mRecordedEntityIds.erase(id);
        std::optional<visuals::EntityRenderKey> removedKey;
        if (auto const renderKey = mEntityRenderKeys.find(id); renderKey != mEntityRenderKeys.end()) {
            removedKey = renderKey->second;
            visuals::removeReplayEntityPose(renderKey->second);
            mEntityRenderKeys.erase(renderKey);
        }
        gReplayHandBobTick.erase(id.rawID);
        markReplayPlayerAbsent(id);
        if (removedKey && visuals::isReplaySubject(*removedKey)) visuals::setReplaySubject(std::nullopt);
        rebindReplaySubject();
        break;
    }
    case MinecraftPacketIds::SetDisplayObjective: {
        auto const& objectiveName = *static_cast<SetDisplayObjectivePacket const&>(*packet).mObjectiveName;
        if (!objectiveName.empty()) mReplayObjectiveNames.emplace(objectiveName);
        break;
    }
    case MinecraftPacketIds::RemoveObjective:
        mReplayObjectiveNames.erase(*static_cast<RemoveObjectivePacket const&>(*packet).mObjectiveName);
        break;
    case MinecraftPacketIds::PlayerEquipment: {
        auto const& equipment = static_cast<MobEquipmentPacket const&>(*packet);
        if (equipment.mContainerId != ContainerID::Inventory) break;
        if (equipment.mRuntimeId->rawID == record::RecordedPlayerRuntimeIdValue) break;
        auto const level = ll::service::getMultiPlayerLevel();
        if (!level) break;
        int const slot = equipment.mSlot;
        if (slot < 0 || slot >= 9) break;
        auto& hotbar                            = gReplayHotbars[equipment.mRuntimeId->rawID];
        hotbar.items[static_cast<size_t>(slot)] = itemFromDescriptor(*equipment.mItem, level->getBlockPalette());
        hotbar.selected                         = std::clamp(static_cast<int>(equipment.mSelectedSlot), 0, 8);
        break;
    }
    case MinecraftPacketIds::UpdateAttributes: {
        auto& attributes = static_cast<UpdateAttributesPacket&>(*packet);
        if (mReplayPlayer && attributes.mRuntimeId->rawID == record::RecordedPlayerRuntimeIdValue) {
            if (mFollowedHudMirror && mFollowedHudMirror->active) {
                keepRecordedAttributes(*mFollowedHudMirror, attributes);
            } else {
                mirrorRecordedAttributes(*mReplayPlayer, attributes);
            }
        }
        break;
    }
    case MinecraftPacketIds::UpdatePlayerGameType: {
        auto const& gameType = static_cast<UpdatePlayerGameTypePacket const&>(*packet);
        if (gameType.mTargetPlayer->rawID == record::RecordedPlayerUniqueIdValue) {
            visuals::setReplayHudGameType(static_cast<int>(gameType.mPlayerGameType));
        }
        break;
    }
    default:
        break;
    }
    return true;
}

bool ReplaySession::flushPendingSnapshotGamePackets(
    bool                                         playerListOnly,
    size_t                                       maxPackets,
    std::chrono::steady_clock::time_point const& deadline
) {
    auto pending = std::move(mPendingSnapshotGamePackets);
    mPendingSnapshotGamePackets.clear();

    size_t applied = 0;
    for (auto& [packetId, payload] : pending) {
        if (playerListOnly != (packetId == MinecraftPacketIds::PlayerList)) {
            mPendingSnapshotGamePackets.emplace_back(packetId, std::move(payload));
            continue;
        }
        if (applied >= maxPackets || (applied != 0 && std::chrono::steady_clock::now() >= deadline)) {
            mPendingSnapshotGamePackets.emplace_back(packetId, std::move(payload));
            continue;
        }

        if (!applyGamePacket(packetId, payload)) {
            getLogger().error(
                "Unable to apply replay snapshot game packet {} (playerListOnly={})",
                static_cast<int>(packetId),
                playerListOnly
            );
            return false;
        }
        ++applied;
    }
    if (applied != 0) {
        getLogger().debug(
            "Applied {} replay snapshot game packets in {} phase",
            applied,
            playerListOnly ? "player-list" : "entity"
        );
    }
    return true;
}

} // namespace playback::replay
