#include "ReplaySessionInternal.h"

#include "playback/game/sym/GameSymbols.h"
#include "playback/integration/CompatClock.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/visuals/ReplayHudHooks.h"

#include "ll/api/service/Bedrock.h"
#include "ll/api/service/TargetedBedrock.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/shared_types/legacy/LevelEvent.h"
#include "mc/deps/vanilla_components/PlayerBobComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/DynamicRenderOffsetComponent.h"
#include "mc/entity/components/FallFlyTicksComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/MovementWasCorrectedComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPaintingPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/LevelEventPacket.h"
#include "mc/network/packet/MobEquipmentPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerListPacket.h"
#if __has_include("mc/network/packet/PlayerListPacketPayload.h")
#include "mc/network/packet/PlayerListPacketPayload.h"
#endif
#include "mc/network/packet/PlayerListPacketType.h"
#include "mc/network/packet/PlayerSkinPacket.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/SetActorLinkPacket.h"
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/BuiltInActorComponents.h"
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
#include "mc/world/level/BlockPalette.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/LevelChunk.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/saveddata/maps/MapItemSavedData.h"
#include "mc/world/level/storage/GameRule.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace playback::replay {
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

bool hasUsableReplaySkin(SerializedSkinRef const& skin) {
    if (!skin.mSkinImpl) return false;
    auto const& image = *skin.mSkinImpl->mObject.mSkinImage;
    if (image.mWidth == 0 || image.mHeight == 0 || image.mWidth > 4096 || image.mHeight > 4096) {
        return false;
    }
    auto const expectedBytes = static_cast<size_t>(image.mWidth) * static_cast<size_t>(image.mHeight) * 4u;
    return image.mImageBytes.size() == expectedBytes;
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

    resetReplayWalkAnimation(actor);

    auto const interpolator = context.tryGetComponent<MovementInterpolatorComponent>();
    if (!interpolator) return;

    *interpolator->mPos          = position;
    *interpolator->mRot          = rotation;
    interpolator->mHeadYaw       = headYaw;
    interpolator->mPositionSteps = 0;
    interpolator->mRotationSteps = 0;
    interpolator->mHeadYawSteps  = 0;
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

} // namespace detail

void ReplaySession::handleNextTick() {
    if (mIsProcessingSnapshot) {
        throw std::runtime_error("Can't go to next tick while processing snapshot");
    }
    if (isInSeekBulkCatchUp()) {
        mCurrentTick += 1;
        integration::setCompatReplayClock(mCurrentTick, false);
        if (mReplayTime && mRecordedDoDaylightCycle) {
            ++*mReplayTime;
        }
        mSeekBulkCatchUpDirty = true;
        return;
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
        decayIdleReplayWalkAnimation(level, mReplayPlayer, mRecordedEntityIds, mEntityRenderKeys, mCurrentTick);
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
    auto const       remaining = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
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
        mPendingSnapshotLocalPlayer = std::string(payload);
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

    auto const       packetIdValue = data.getVarInt().value();
    auto const       packetId      = static_cast<MinecraftPacketIds>(packetIdValue);
    auto const       remaining     = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (mSkipCurrentSnapshotConfigPackets) {
        return;
    }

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
        mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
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
    mAppliedConfigurationPackets.insert_or_assign(packetIdValue, std::string(payload));
}

void ReplaySession::handleGamePacket(PlaybackBuffer& data) {

    auto const       packetId  = static_cast<MinecraftPacketIds>(data.getVarInt().value());
    auto const       remaining = data.getWritePointer() - data.mReadPointer;
    std::string_view payload(data.mView.data() + data.mReadPointer, remaining);
    data.mReadPointer += remaining;

    if (packetId == MinecraftPacketIds::FullChunkData || packetId == MinecraftPacketIds::SubChunkPacket) {
        if (isCrossVersionMode() && mUsingPersistentChunks) return;
        int const index = cacheInlineChunkPacket(packetId, std::string(payload));
        if (packetId == MinecraftPacketIds::FullChunkData) handleLevelChunkCached(index);
        else handleSubChunkCached(index);
        return;
    }

    if (mIsProcessingSnapshot) {
        bool applyImmediately = packetId == MinecraftPacketIds::DimensionDataPacket
                             || packetId == MinecraftPacketIds::SetTime
                             || packetId == MinecraftPacketIds::GameRulesChanged;
        if (!applyImmediately && packetId == MinecraftPacketIds::LevelEvent) {
            ReadOnlyBinaryStream peek(payload, false);
            if (auto const eventId = peek.getVarInt()) {
                auto const event = static_cast<SharedTypes::Legacy::LevelEvent>(*eventId);
                applyImmediately = event == SharedTypes::Legacy::LevelEvent::StartRaining
                                || event == SharedTypes::Legacy::LevelEvent::StopRaining
                                || event == SharedTypes::Legacy::LevelEvent::StartThunderstorm
                                || event == SharedTypes::Legacy::LevelEvent::StopThunderstorm;
            }
        }
        if (applyImmediately) {
            if (!applyGamePacket(packetId, payload)) {
                if (isCrossVersionMode()) recordDroppedPacket();
                else mReplayFailed = true;
            }
            return;
        }
        mPendingSnapshotGamePackets.emplace_back(packetId, std::string(payload));
        return;
    }
    if (!applyGamePacket(packetId, payload)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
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

static bool isTransientLevelEventId(int eventId) noexcept {
    // Only skip known transient sound/particle/FX ranges; preserve weather (3001-3004),
    // pause/sim-time (3005-3007), block cracking (3600-3602), music (1900-1903), sleeping (9800-9801), etc.
    return (eventId >= 1000 && eventId <= 1067) || (eventId >= 2000 && eventId <= 2040)
        || (eventId >= 3500 && eventId <= 3515) || (eventId >= 3603 && eventId <= 3616)
        || (eventId >= 9810 && eventId <= 9816) || eventId >= 16384;
}

bool ReplaySession::applyGamePacket(MinecraftPacketIds packetId, std::string_view payload, bool recordedLocalPlayer) {
    if (isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ContainerClose
        || packetId == MinecraftPacketIds::ShowModalForm || packetId == MinecraftPacketIds::ClientboundCloseScreen) {
        return trackScreenPacket(packetId, payload);
    }
    // An older recording may still carry packets the recorder now ignores.
    auto const semantics = describePacketLifecycle(packetId);
    if (semantics.lifecycle == PacketLifecycle::Ignore) return true;
    if (!mIsProcessingSnapshot && !mFlushingSnapshotGamePackets && semantics.isConfiguration()) {
        mSnapshotConfigDirty = true;
        mAppliedConfigurationPackets.erase(static_cast<int32_t>(packetId));
    }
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
    if (isInSeekBulkCatchUp()) {
        switch (packetId) {
        case MinecraftPacketIds::LevelSoundEvent:
        case MinecraftPacketIds::LevelSoundEventV2Deprecated:
        case MinecraftPacketIds::LevelSoundEventV1Deprecated:
        case MinecraftPacketIds::PlaySound:
        case MinecraftPacketIds::SpawnParticleEffect:
        case MinecraftPacketIds::HurtArmor:
        case MinecraftPacketIds::PlayerArmorDamage:
        case MinecraftPacketIds::CameraShake:
        case MinecraftPacketIds::OnScreenTextureAnimation:
        case MinecraftPacketIds::ToastRequest:
        case MinecraftPacketIds::MotionPredictionHints:
        case MinecraftPacketIds::SetActorMotion:
            return true;
        case MinecraftPacketIds::LevelEvent:
        case MinecraftPacketIds::LevelEventGeneric: {
            ReadOnlyBinaryStream peek(payload, false);
            if (auto const eventId = peek.getVarInt(); eventId && isTransientLevelEventId(*eventId)) {
                return true;
            }
            break;
        }
        default:
            break;
        }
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
                    if (auto const* value = std::get_if<bool>(&(*rule.mValue))) {
                        bool const nextValue = *value;
                        // Earlier recordings emitted raw dodaylightcycle=true in snapshots for Always Day worlds.
                        if (!(nextValue && mStartGameDaylightLocked
                              && (mIsProcessingSnapshot || (mChunkInjectionPending && !mTimelineChunksStreaming)))) {
                            mRecordedDoDaylightCycle = nextValue;
                        }
                    }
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
        auto const& levelEvent = static_cast<LevelEventPacket const&>(*packet);
        auto const  eventId    = static_cast<SharedTypes::Legacy::LevelEvent>(static_cast<int>(levelEvent.mEventId));
        switch (eventId) {
        case SharedTypes::Legacy::LevelEvent::StartRaining:
            mRecordedRainLevel  = std::clamp(static_cast<float>(levelEvent.mData) / 65535.0f, 0.0f, 1.0f);
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StopRaining:
            mRecordedRainLevel  = 0.0f;
            weatherEventChanged = true;
            break;
        case SharedTypes::Legacy::LevelEvent::StartThunderstorm:
            mRecordedLightningLevel = std::clamp(static_cast<float>(levelEvent.mData) / 65535.0f, 0.0f, 1.0f);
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
    if (mTimelineChunksStreaming && !mIsProcessingSnapshot) {
        if (holdSeekBlockPacket(*packet, payload)) return true;
        if (addsEntity) {
            ChunkPos const column{
                static_cast<int>(std::floor(entityPosition.x)) >> 4,
                static_cast<int>(std::floor(entityPosition.z)) >> 4
            };
            if (!injectStreamingLevelChunk(column)) return false;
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

    if (!mDeferredSeekEntityMoves.empty()) {
        if (packetId == MinecraftPacketIds::SetActorLink) {
            auto const& link = *static_cast<SetActorLinkPacket const&>(*packet).mLink;
            if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                return false;
            }
        } else if (packetId == MinecraftPacketIds::AddActor) {
            for (auto const& link : *static_cast<AddActorPacket const&>(*packet).mLinks) {
                if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                    return false;
                }
            }
        } else if (packetId == MinecraftPacketIds::AddPlayer) {
            for (auto const& link : *static_cast<AddPlayerPacket const&>(*packet).mLinks) {
                if (!flushDeferredSeekEntityMove(*link.A) || !flushDeferredSeekEntityMove(*link.B)) {
                    return false;
                }
            }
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

    if (mReplayPlayer && (packetId == MinecraftPacketIds::PlayerSkin || packetId == MinecraftPacketIds::PlayerList)) {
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

    if (addsEntity) {
        mRecordedEntityIds.emplace(entityId);
        mDeferredSeekEntityMoves.erase(entityId);
        if (packetId == MinecraftPacketIds::AddPlayer) mRecordedPlayerIds.emplace(entityId);
    }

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
        mRecordedPlayerIds.erase(id);
        mDeferredSeekEntityMoves.erase(id);
        std::optional<visuals::EntityRenderKey> removedKey;
        if (auto const renderKey = mEntityRenderKeys.find(id); renderKey != mEntityRenderKeys.end()) {
            removedKey = renderKey->second;
            visuals::removeReplayEntityPose(renderKey->second);
            mEntityRenderKeys.erase(renderKey);
        }
        gReplayHandBobTick.erase(id.rawID);
        gReplayWalkAnimState.erase(id.rawID);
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
    struct SnapshotFlushGuard {
        bool& active;
        bool  previous;
        explicit SnapshotFlushGuard(bool& flag) : active(flag), previous(flag) { active = true; }
        ~SnapshotFlushGuard() { active = previous; }
    } flushGuard{mFlushingSnapshotGamePackets};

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
