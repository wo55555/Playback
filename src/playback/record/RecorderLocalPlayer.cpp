#include "RecorderInternal.h"

#include "playback/CompatApi.h"
#include "playback/action/Action.h"
#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/io/ReplayResourcePacks.h"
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
#include "mc/network/packet/LevelChunkPacket.h"
#include "mc/network/packet/PlayerHotbarPacket.h"
#include "mc/network/packet/PlayerInputTick.h"
#include "mc/network/packet/SetActorDataPacket.h"
#include "mc/network/packet/SubChunkPacket.h"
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

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace playback::record {
using namespace playback::action;
using namespace playback::io;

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

// Frames buffered while no tick runs (single-player pause menu, a hitch); beyond it the tick's frames are discarded.
constexpr size_t MaxBufferedLocalViewFrames = 512;
// Degrees a frame must leave the straight line between the two ticks for that tick to store its frames.
constexpr float LocalViewCurveThreshold = 0.01f;

} // namespace

bool Recorder::writeCreateLocalPlayer() {
    if (!mArchiveWriter || !mSnapshotLocalPlayerPayload) {
        failRecording("Recorded local player snapshot data is unavailable");
        return false;
    }

    auto payload = *mSnapshotLocalPlayerPayload;
    if (!mArchiveWriter->submit([payload = std::move(payload)](PlaybackChunkWriter& writer) {
            writer.writeCreateLocalPlayer(payload);
        })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue the recorded local player snapshot"));
        return false;
    }
    return true;
}

bool Recorder::writeSnapshot() {
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing a snapshot");
        return false;
    }
    if (!mSnapshotView || !mSnapshotCamera || !mSnapshotDimension) {
        failRecording("Replay snapshot context is unavailable");
        return false;
    }

    // NaN would never compare equal to its own copy when the replay re-reads the context.
    auto const finiteOrZero = [](float value) { return std::isfinite(value) ? value : 0.0f; };

    PlaybackSnapshotContext context;
    context.dimensionId        = game::compat::dimensionIdValue(mSnapshotDimension->id);
    context.dimensionMinHeight = mSnapshotDimension->minHeight;
    context.dimensionMaxHeight = mSnapshotDimension->maxHeight;
    context.x                  = mSnapshotView->x;
    context.y                  = mSnapshotView->y;
    context.z                  = mSnapshotView->z;
    context.yaw                = mSnapshotView->yaw;
    context.pitch              = mSnapshotView->pitch;
    context.cameraOffsetX      = finiteOrZero(mSnapshotCamera->x);
    context.cameraOffsetY      = finiteOrZero(mSnapshotCamera->y);
    context.cameraOffsetZ      = finiteOrZero(mSnapshotCamera->z);
    context.fov                = finiteOrZero(mSnapshotCamera->fov);
    context.hasView            = mSnapshotCamera->hasView;
    context.viewX              = finiteOrZero(mSnapshotCamera->viewX);
    context.viewY              = finiteOrZero(mSnapshotCamera->viewY);
    context.viewZ              = finiteOrZero(mSnapshotCamera->viewZ);
    context.viewYaw            = finiteOrZero(mSnapshotCamera->viewYaw);
    context.viewPitch          = finiteOrZero(mSnapshotCamera->viewPitch);
    context.dimensionName      = mSnapshotDimension->name;
    if (!mArchiveWriter->submit([context](PlaybackChunkWriter& writer) {
            writer.startSnapshot();
            writer.writeSnapshotContext(context);
        })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue the replay snapshot context"));
        return false;
    }

    // Packs are zipped on their own thread so the replay writer is not stalled by thousands of small files.
    if (mPackWorker) {
        auto packs = packs::collectServerPacks(mSnapshotConfigurationPackets);
        if (!packs.announced.empty()) mPackWorker->submit(std::move(packs));
    }

    if (!mSnapshotConfigurationPackets.empty()) {
        std::vector<core::format::SerializedPacket> configPackets;
        configPackets.reserve(mSnapshotConfigurationPackets.size());
        for (auto& packet : mSnapshotConfigurationPackets) {
            configPackets.push_back({static_cast<uint16_t>(packet.mPacketId), std::move(packet.mPayload)});
        }
        mSnapshotConfigurationPackets.clear();
        if (!mArchiveWriter->writeConfigurationPackets(std::move(configPackets))) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue replay snapshot configuration packets"));
            return false;
        }
    }

    if (!writeCreateLocalPlayer()) return false;

    if (!mSnapshotPersistentChunks.empty()) {
        bool const queued = mArchiveWriter->writePersistentChunks(std::move(mSnapshotPersistentChunks));
        mSnapshotPersistentChunks.clear();
        if (!queued) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue replay snapshot persistent chunks"));
            return false;
        }
    }

    std::vector<core::format::SerializedPacket> gamePackets;
    gamePackets.reserve(mSnapshotLevelChunks.size() + mSnapshotSubChunks.size() + mSnapshotEntityPackets.size());

    auto appendOwnedPacket = [&gamePackets](auto const& packet) {
        if (!packet) return;
        BinaryStream serialized;
        packet->write(serialized);
        gamePackets.push_back({static_cast<uint16_t>(packet->getId()), std::move(serialized.mBuffer)});
    };
    for (auto const& packet : mSnapshotLevelChunks) appendOwnedPacket(packet);
    for (auto const& packet : mSnapshotSubChunks) appendOwnedPacket(packet);
    for (auto& packet : mSnapshotEntityPackets) {
        gamePackets.push_back({static_cast<uint16_t>(packet.mPacketId), std::move(packet.mPayload)});
    }
    mSnapshotEntityPackets.clear();

    if (!mArchiveWriter->writeGamePackets(std::move(gamePackets))) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue generated snapshot packets"));
        return false;
    }

    std::vector<core::format::ModChannelDictEntry> modDictEntries;
    std::vector<core::format::ModDataEntry>        modBaselineEntries;
    {
        std::scoped_lock lock(mModDataMutex);
        mChunkModChannelIds.clear();
        mNextChunkModChannelId = 1;

        modBaselineEntries.reserve(mModStateBaselines.size());
        for (auto const& [key, value] : mModStateBaselines) {
            ModChannelKey channelKey{key.channelName, PLAYBACK_CHANNEL_STATE, value.version};
            uint16_t      channelId = 0;
            if (auto const it = mChunkModChannelIds.find(channelKey); it != mChunkModChannelIds.end()) {
                channelId = it->second;
            } else {
                if (mChunkModChannelIds.size() >= core::format::MaxModChannelDictEntries
                    || mNextChunkModChannelId == 0) {
                    continue;
                }
                channelId = mNextChunkModChannelId++;
                mChunkModChannelIds.emplace(channelKey, channelId);
                modDictEntries.push_back(
                    core::format::ModChannelDictEntry{
                        channelId,
                        static_cast<uint8_t>(PLAYBACK_CHANNEL_STATE),
                        value.version,
                        key.channelName
                    }
                );
            }

            core::format::ModDataEntry entry;
            entry.channelId      = channelId;
            entry.isLocalPlayer  = key.isLocalPlayer;
            entry.actorRuntimeId = key.actorRuntimeId;
            entry.payload        = value.payload;
            modBaselineEntries.push_back(std::move(entry));
        }
    }

    if (!modDictEntries.empty()) {
        auto sharedDict = std::make_shared<std::vector<core::format::ModChannelDictEntry>>(std::move(modDictEntries));
        auto sharedBaseline = std::make_shared<std::vector<core::format::ModDataEntry>>(std::move(modBaselineEntries));
        if (!mArchiveWriter->submit([dict     = std::move(sharedDict),
                                     baseline = std::move(sharedBaseline)](PlaybackChunkWriter& writer) {
                writer.startAction(ActionNames::ModChannelDict);
                core::format::writeModChannelDict(writer.stream(), *dict);
                writer.finishAction(ActionNames::ModChannelDict);
                if (!baseline->empty()) {
                    writer.startAction(ActionNames::ModStateBaseline);
                    core::format::writeModStateBaseline(writer.stream(), *baseline);
                    writer.finishAction(ActionNames::ModStateBaseline);
                }
            })) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue replay snapshot mod data"));
            return false;
        }
    }

    if (!mArchiveWriter->submit([](PlaybackChunkWriter& writer) { writer.endSnapshot(); })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue the replay snapshot footer"));
        return false;
    }
    return true;
}

bool Recorder::writeTickBoundary() {
    if (!mHasOpenChunk) {
        failRecording("Cannot write a replay tick before its snapshot");
        return false;
    }
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing a tick boundary");
        return false;
    }

    if (!mArchiveWriter->submit([](PlaybackChunkWriter& writer) { writer.writeNextTick(); })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue a replay tick boundary"));
        return false;
    }
    mOpenChunkHasData = true;

    ++mTicksInCurrentChunk;
    int const writtenTicks = mWrittenTicks.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (!mThumbnailCaptureRequested && writtenTicks >= THUMBNAIL_CAPTURE_TICKS
        && mState.load(std::memory_order_acquire) == State::Recording) {
        auto clientInstance = playback::game::clientInstance();
        if (clientInstance && clientInstance->isInWorldAndNotShowingAnyMenuScreens()) {
            if (auto* provider = mThumbnailCaptureProvider.load(std::memory_order_acquire)) {
                provider->requestReplayThumbnailCapture();
                mThumbnailCaptureRequested = true;
                mThumbnailRequestTick      = writtenTicks;
            }
        }
    }
    return true;
}

bool Recorder::flushGamePackets() {
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing game packets");
        return false;
    }

    std::vector<PlaybackSerializedGamePacket> pending;
    std::vector<DeferredCompletedChunk>       deferred;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        pending.swap(mPendingGamePackets);
        deferred.swap(mDeferredCompletedChunks);
    }

    if (!deferred.empty()) resolveDeferredCompletedChunks(pending, deferred);

    std::vector<std::string>                              persistentChunks;
    std::vector<core::format::PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::optional<int32_t>                                persistentBlockDimension;
    std::vector<core::format::PersistentItemUpdateEntry>  persistentItemUpdates;
    {
        std::scoped_lock lock(mPendingGamePacketsMutex);
        persistentChunks.swap(mPendingPersistentChunks);
        persistentBlockUpdates.swap(mPendingPersistentBlockUpdates);
        persistentBlockDimension = std::exchange(mPendingPersistentBlockDimension, std::nullopt);
        persistentItemUpdates.swap(mPendingPersistentItemUpdates);
    }

    if (pending.empty() && persistentChunks.empty() && persistentBlockUpdates.empty()
        && persistentItemUpdates.empty()) {
        return true;
    }

    if (!persistentChunks.empty() && !mArchiveWriter->writePersistentChunks(std::move(persistentChunks))) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue persistent chunks"));
        return false;
    }

    if (!pending.empty()) {
        std::vector<core::format::SerializedPacket> gamePackets;
        gamePackets.reserve(pending.size());
        for (auto& packet : pending) {
            gamePackets.push_back({static_cast<uint16_t>(packet.mPacketId), std::move(packet.mPayload)});
        }
        if (!mArchiveWriter->writeGamePackets(std::move(gamePackets))) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue game packets"));
            return false;
        }
    }

    if (!persistentBlockUpdates.empty() && persistentBlockDimension) {
        core::format::PersistentBlockUpdates blockUpdates;
        blockUpdates.dimensionId = *persistentBlockDimension;
        blockUpdates.entries     = std::move(persistentBlockUpdates);
        if (!mArchiveWriter->writePersistentBlockUpdates(std::move(blockUpdates))) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue persistent block updates"));
            return false;
        }
    }

    if (!persistentItemUpdates.empty()) {
        core::format::PersistentItemUpdates itemUpdates;
        itemUpdates.entries = std::move(persistentItemUpdates);
        if (!mArchiveWriter->writePersistentItemUpdates(std::move(itemUpdates))) {
            auto error = mArchiveWriter->error();
            failRecording(error.value_or("Unable to queue persistent item updates"));
            return false;
        }
    }

    if (auto error = mArchiveWriter->error()) {
        failRecording(*error);
        return false;
    }
    return true;
}

bool Recorder::writeEntityMovements() {
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing entity movements");
        return false;
    }

    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        failRecording("The local player is not ready while writing entity movements");
        return false;
    }

    std::vector<core::format::EntityMoveSample> changed;
    // Reuse last tick's buckets instead of rebuilding the map every tick.
    auto& current = mCurrentEntityMovements;
    current.clear();
    auto&      level     = localPlayer->getLevel();
    auto const dimension = localPlayer->getDimensionId();
    auto       actors    = level.getRuntimeActorList();
    changed.reserve(actors.size() + 1);
    current.reserve(actors.size() + 1);

    auto const recordActor = [&](Actor const* actor) {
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

        if (actor == localPlayer && !mRecordedLocalPlayerId) {
            failRecording("The recorded local player identity is unavailable while writing entity movements");
            return false;
        }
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
            changed.push_back(sample);
        }
        return true;
    };

    // Keep the recording player's position through death and respawn, independently of the runtime actor list.
    if (!recordActor(localPlayer)) return false;
    for (auto const* actor : actors) {
        if (!actor || actor == localPlayer || !actor->isAlive() || actor->getDimensionId() != dimension) {
            continue;
        }
        if (!recordActor(actor)) return false;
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

    if (changed.empty()) return true;
    if (!mArchiveWriter->submit([changed = std::move(changed)](PlaybackChunkWriter& writer) {
            writer.writeMoveEntities(changed);
        })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue entity movements"));
        return false;
    }
    return true;
}

bool Recorder::writeLocalCameraOffset() {
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing the local camera offset");
        return false;
    }

    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer) {
        failRecording("The local player is not ready while writing the local camera offset");
        return false;
    }

    auto const sample = detail::captureLocalCameraSample(*localPlayer);

    if (!mArchiveWriter->submit([sample](PlaybackChunkWriter& writer) {
            writer.writeLocalCameraOffset(
                sample.x,
                sample.y,
                sample.z,
                sample.fov,
                sample.hasView,
                sample.viewX,
                sample.viewY,
                sample.viewZ,
                sample.viewYaw,
                sample.viewPitch
            );
        })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue the local camera offset"));
        return false;
    }
    return true;
}

void Recorder::recordLocalViewFrame(float alpha) {
    if (mLocalViewRate <= 20 || mState.load(std::memory_order_acquire) != State::Recording) {
        std::scoped_lock lock(mLocalViewMutex);
        mLocalViewFrames.clear();
        mLocalViewGap = true;
        return;
    }

    auto             clientInstance = playback::game::clientInstance();
    auto*            localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    std::scoped_lock lock(mLocalViewMutex);
    if (!localPlayer || mLocalViewFrames.size() >= MaxBufferedLocalViewFrames) {
        mLocalViewGap = true;
        return;
    }
    auto const rotation = localPlayer->getRotation();
    if (!std::isfinite(alpha) || !std::isfinite(rotation.x) || !std::isfinite(rotation.y)) return;
    mLocalViewFrames.push_back({alpha, rotation.x, rotation.y});
}

void Recorder::discardLocalViewFrames() {
    std::scoped_lock lock(mLocalViewMutex);
    mLocalViewFrames.clear();
    mLocalViewGap = true;
    mLocalViewPrevious.reset();
}

bool Recorder::writeLocalViewSamples() {
    if (!mArchiveWriter) {
        failRecording("Replay saver is not initialized while writing the local view samples");
        return false;
    }

    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer || mLocalViewRate <= 20) {
        discardLocalViewFrames();
        return true;
    }

    std::vector<LocalViewFrame>   frames;
    std::optional<LocalViewFrame> previous;
    bool                          gap{};
    auto const                    rotation = localPlayer->getRotation();
    LocalViewFrame const          current{1.0f, rotation.x, rotation.y};
    {
        std::scoped_lock lock(mLocalViewMutex);
        frames.swap(mLocalViewFrames);
        gap      = std::exchange(mLocalViewGap, false);
        previous = std::exchange(mLocalViewPrevious, current);
    }
    if (gap || !previous || frames.empty()) return true;

    // A frame rendered exactly on a tick repeats that tick's pose.
    std::erase_if(frames, [](LocalViewFrame const& frame) {
        return !(frame.fraction > 0.0f && frame.fraction < 1.0f);
    });
    std::stable_sort(frames.begin(), frames.end(), [](auto const& a, auto const& b) {
        return a.fraction < b.fraction;
    });
    frames.erase(
        std::unique(
            frames.begin(),
            frames.end(),
            [](auto const& a, auto const& b) { return a.fraction == b.fraction; }
        ),
        frames.end()
    );

    float const yawSpan = std::remainder(current.yaw - previous->yaw, 360.0f);
    bool const  curved  = std::ranges::any_of(frames, [&](LocalViewFrame const& frame) {
        float const lineYaw   = previous->yaw + yawSpan * frame.fraction;
        float const linePitch = std::lerp(previous->pitch, current.pitch, frame.fraction);
        return std::abs(std::remainder(frame.yaw - lineYaw, 360.0f)) > LocalViewCurveThreshold
            || std::abs(frame.pitch - linePitch) > LocalViewCurveThreshold;
    });
    if (!curved) return true;

    // Keep the frame nearest each evenly spaced point inside the tick.
    int const                   slots = mLocalViewRate / 20;
    std::vector<LocalViewFrame> picked;
    picked.reserve(static_cast<size_t>(slots - 1));
    for (int slot = 1; slot < slots; ++slot) {
        float const target  = static_cast<float>(slot) / static_cast<float>(slots);
        auto const  nearest = std::ranges::min_element(frames, {}, [&](LocalViewFrame const& frame) {
            return std::abs(frame.fraction - target);
        });
        if (picked.empty() || picked.back().fraction != nearest->fraction) picked.push_back(*nearest);
    }
    frames = std::move(picked);
    ++mLocalViewTicks;
    mLocalViewSamples += frames.size();

    if (!mArchiveWriter->submit([frames = std::move(frames)](PlaybackChunkWriter& writer) {
            writer.startAction(ActionNames::LocalViewSamples);
            auto& stream = writer.stream();
            stream.writeVarInt(static_cast<int>(frames.size()));
            for (auto const& frame : frames) {
                stream.writeFloat(frame.fraction);
                stream.writeFloat(frame.pitch);
                stream.writeFloat(frame.yaw);
            }
            writer.finishAction(ActionNames::LocalViewSamples);
        })) {
        auto error = mArchiveWriter->error();
        failRecording(error.value_or("Unable to queue the local view samples"));
        return false;
    }
    return true;
}

bool Recorder::writeLocalPlayerState() {
    auto  clientInstance = playback::game::clientInstance();
    auto* localPlayer    = clientInstance ? clientInstance->getLocalPlayer() : nullptr;
    if (!localPlayer || !mRecordedLocalPlayerRuntimeId) {
        failRecording("The local player is not ready while writing replayable player state");
        return false;
    }

    auto recordChanged = [this](Packet const& packet, std::optional<std::string>& previous) {
        // Reused every tick so the unchanged case does not allocate.
        mLocalPlayerDataScratch.clear();
        BinaryStream serialized(mLocalPlayerDataScratch);
        packet.write(serialized);
        if (previous && *previous == mLocalPlayerDataScratch) return false;
        previous = mLocalPlayerDataScratch;
        recordGamePacket(packet);
        return true;
    };

    auto&              entityContext = localPlayer->getEntityContext();
    auto*              properties    = entityContext.tryGetComponent<PropertyComponent>().as_ptr();
    SetActorDataPacket actorData(localPlayer->getRuntimeID(), *localPlayer->mEntityData, properties, 0, true);
    recordChanged(actorData, mLastLocalPlayerDataPacket);

    PlaybackSetEquipmentPacket equipment(*localPlayer, localPlayer->getRuntimeID(), localPlayer->getSelectedItemSlot());
    auto const* previousEquipment   = mLastLocalPlayerEquipmentPacket ? &*mLastLocalPlayerEquipmentPacket : nullptr;
    auto        equipmentPackets    = equipment.createPackets(previousEquipment);
    mLastLocalPlayerEquipmentPacket = std::move(equipment);
    for (auto const& packet : equipmentPackets) {
        recordGamePacket(*packet);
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
        if (auto mapPacket = detail::makeHeldMapPacket(*localPlayer, *mapId)) recordGamePacket(*mapPacket);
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
                failRecording("Unable to create the local-player swing packet");
                return false;
            }
            auto& animate        = static_cast<AnimatePacket&>(*packet);
            animate.mRuntimeId   = localPlayer->getRuntimeID();
            animate.mAction      = AnimatePacketPayload::Action::Swing;
            animate.mData        = 0.0f;
            animate.mSwingSource = ActorSwingSource::None;
            recordGamePacket(animate);
        }
        mLastLocalPlayerSwingTime = swingTime;
    }

    // Answering or closing a form is never echoed by the server, so the close is recorded as the packet a server sends
    // to close forms.
    bool const formOpen = clientInstance->getTopScreenName() == "third_party_server_screen";
    if (mLocalFormOpen && !formOpen) {
        if (auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::ClientboundCloseScreen)) {
            recordGamePacket(*packet);
        }
    }
    mLocalFormOpen = formOpen;
    return true;
}

} // namespace playback::record
