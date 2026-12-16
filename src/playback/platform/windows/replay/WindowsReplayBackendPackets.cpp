#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayEnvironmentObserver.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/ports/PacketCodec.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayHudHooks.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/deps/core/utility/BinaryStream.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/AddActorPacket.h"
#include "mc/network/packet/AddItemActorPacket.h"
#include "mc/network/packet/AddPaintingPacket.h"
#include "mc/network/packet/AddPlayerPacket.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/ClientboundMapItemDataPacket.h"
#include "mc/network/packet/InventoryContentPacket.h"
#include "mc/network/packet/InventorySlotPacket.h"
#include "mc/network/packet/LevelChunkPacket.h"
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
#include "mc/network/packet/SetDisplayObjectivePacket.h"
#include "mc/network/packet/SubChunkPacket.h"
#include "mc/network/packet/UpdateAttributesPacket.h"
#include "mc/network/packet/UpdatePlayerGameTypePacket.h"
#include "mc/world/ContainerID.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/player/LayeredAbilities.h"
#include "mc/world/actor/player/PlayerListEntry.h"
#include "mc/world/actor/player/SerializedSkinImpl.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/actor/player/TrustedSkinFlag.h"
#include "mc/world/attribute/AttributeData.h"
#include "mc/world/attribute/AttributeInstance.h"
#include "mc/world/attribute/SharedAttributes.h"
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

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace playback::platform::windows::replay {
using namespace detail;

namespace {

SerializedSkinRef createTrustedDefaultSkin() { return game::compat::createTrustedDefaultSkin(); }

ItemStack itemFromDescriptor(NetworkItemStackDescriptor const& descriptor, BlockPalette& palette) {
    return game::compat::itemFromDescriptor(descriptor, palette);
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

// The HUD draws health, hunger, armor and experience from the observer's own attributes, so the recorded player's
// are copied onto it. Only those: movement speed would carry the recorder's sprint into the free camera's FOV.
// Health never drops below 1: a dead local player would open the death screen.
void mirrorRecordedAttributes(Player& observer, UpdateAttributesPacket& packet) {
    auto* attributes = mutableAttributesOf(observer);
    if (!attributes) return;
    for (auto& data : *packet.mAttributeData) {
        if (!isHudAttribute(*data.mName)) continue;
        if (*data.mName == *SharedAttributes::HEALTH().mName && data.mCurrentValue < 1.0f) data.mCurrentValue = 1.0f;
        auto instance = mutableAttributeInstance(*attributes, Attribute::getByName(*data.mName));
        if (!isValidAttributeInstance(instance.mPtr)) continue;
        detail::applyHudAttribute(*attributes, data, instance);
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
    auto const level  = playback::game::clientLevel();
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

void applyTrustedReplaySkin(SerializedSkinRef& skin) {
    if (!skin.mSkinImpl) return;
    skin.mSkinImpl->mObject.mIsPrimaryUser = false;
    skin.mSkinImpl->mObject.mIsTrustedSkin = TrustedSkinFlag::True;
}

} // namespace

// =========================================================================
// IReplayBackend Snapshot, Packet & Persistent-World Overrides
// =========================================================================

void WindowsReplayBackend::beginSnapshot(int32_t chunkIndex, core::format::PlaybackSnapshotContext const& ctx) {
    mActiveChunkIndex      = chunkIndex;
    mActiveSnapshotContext = ctx;
    mIsProcessingSnapshot  = true;

    // The snapshot resends every column it covers, which supersedes chunks a seek still holds.
    clearSeekChunkDeferral();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mEnvironment.state().restoreInitialDaylightCycle();
    if (!clearRecordedEntities()) {
        mReplayFailed = true;
        return;
    }
    if (!clearReplayObjectives()) {
        mReplayFailed = true;
        return;
    }

    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
    }
    mChunkPackets.clear();
    mSubChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mSubChunkPacketMetaCache.clear();
    mInlineLevelChunkPacketIndices.clear();
    mInlineSubChunkPacketIndices.clear();
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;
    mBusySubChunkPackets     = 0;
    mChunkInjectionPending   = false;
    mApplyingChunkSnapshot   = true;
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    mApplyingSnapshotChunks.clear();
    mPendingSnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mInjectedLevelChunks     = 0;
    mInjectedSubChunkPackets = 0;
    mInjectedSubChunkEntries = 0;
    mReusedSnapshotColumns   = 0;
    mDirectLevelChunks       = 0;
    mDirectSubChunkPackets   = 0;
    mDirectSubChunkEntries   = 0;

    integration::ModDataRegistry::instance().resetReplayChannels();
    clearActionError();
}

void WindowsReplayBackend::endSnapshot(int32_t chunkIndex) {
    mIsProcessingSnapshot = false;
    if (mReplayFailed) {
        mApplyingChunkSnapshot = false;
        return;
    }
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} is missing its CreateLocalPlayer action", chunkIndex);
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    if (!mActiveSnapshotContext || (!mReplayPlayer && !refreshReplayPlayer())) {
        getLogger().error("Replay snapshot {} cannot finish without an active player and context", chunkIndex);
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }

    auto const&                              snapshotContext = *mActiveSnapshotContext;
    std::optional<visuals::EntityRenderPose> snapshotCameraView;
    if (snapshotContext.hasView) {
        snapshotCameraView = visuals::EntityRenderPose{
            {snapshotContext.viewX, snapshotContext.viewY, snapshotContext.viewZ},
            snapshotContext.viewPitch,
            snapshotContext.viewYaw,
            snapshotContext.viewYaw,
            snapshotContext.viewYaw
        };
    }
    visuals::queueReplaySubjectCameraOffset(
        {snapshotContext.cameraOffsetX, snapshotContext.cameraOffsetY, snapshotContext.cameraOffsetZ},
        snapshotContext.fov,
        snapshotCameraView
    );

    auto const exportPhase     = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    auto const exportViewpoint = mEngine ? mEngine->exportCameraViewpoint() : std::nullopt;
    bool const useExportView =
        exportPhase != core::replay::ReplayExportTimelinePhase::Inactive && exportViewpoint.has_value();
    bool const useSnapshotView = !mInitialSnapshotApplied || mTeleportToSubjectPending;

    core::format::PlaybackSnapshotContext planCtx      = snapshotContext;
    char const*                           centerSource = "operator-player";
    if (useExportView) {
        auto const& position = *exportViewpoint;
        mReplayPlayer->moveTo(Vec3{position.x, position.y, position.z}, Vec2{position.pitch, position.yaw});
        planCtx.x     = position.x;
        planCtx.y     = position.y;
        planCtx.z     = position.z;
        planCtx.yaw   = position.yaw;
        planCtx.pitch = position.pitch;
        centerSource  = "export-camera";
    } else if (useSnapshotView) {
        mReplayPlayer->moveTo(
            Vec3{snapshotContext.x, snapshotContext.y, snapshotContext.z},
            Vec2{snapshotContext.pitch, snapshotContext.yaw}
        );
        centerSource = "recorded-player";
    } else {
        auto const& position = mReplayPlayer->getPosition();
        auto const& rotation = mReplayPlayer->getRotation();
        planCtx.x            = position.x;
        planCtx.y            = position.y;
        planCtx.z            = position.z;
        planCtx.yaw          = rotation.y;
        planCtx.pitch        = rotation.x;
    }
    mInitialSnapshotApplied = true;

    mChunkInjectionStartedAt = std::chrono::steady_clock::now();
    if (!prepareChunkInjectionPlan(planCtx)) {
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    mChunkPlanPreparationMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt).count();
    getLogger().debug(
        "Prepared replay snapshot {} around ({:.3f}, {:.3f}, {:.3f}) before chunk injection (centerSource={})",
        chunkIndex,
        planCtx.x,
        planCtx.y,
        planCtx.z,
        centerSource
    );

    mChunkInjectionPending                    = true;
    std::optional<size_t> const inFlightLimit = levelChunksInFlightLimit();
    getLogger().debug(
        "Starting distance-prioritized replay chunk streaming with {} columns, {} SubChunk packets, and a LevelChunk "
        "in-flight limit of {} (plan {:.3f} ms)",
        mPendingLevelChunkIndices.size(),
        mPendingSubChunkPackets.size(),
        inFlightLimit ? std::to_string(*inFlightLimit) : std::string("unlimited"),
        mChunkPlanPreparationMs
    );
}

void WindowsReplayBackend::applyConfigurationPacket(uint16_t packetId, std::string_view payload) {
    if (!mIsProcessingSnapshot) {
        failAction("Configuration packet appeared outside a replay snapshot");
        return;
    }

    auto const mcPacketId = static_cast<MinecraftPacketIds>(packetId);
    auto const semantics  = packet::describePacketLifecycle(mcPacketId);
    if (semantics.lifecycle == packet::PacketLifecycle::PreWorldHandshake) {
        return;
    }

    if (!applyGamePacketInternal(mcPacketId, payload)) {
        if (isCrossVersionMode()) {
            getLogger().warn("Dropping incompatible replay configuration packet {}", packetId);
            recordDroppedPacket();
            return;
        }
        getLogger().error("Unable to apply replay configuration packet {}", packetId);
        mReplayFailed = true;
    }
}

void WindowsReplayBackend::applyGamePacket(uint16_t packetId, std::string_view payload) {
    auto const mcPacketId = static_cast<MinecraftPacketIds>(packetId);

    if (mcPacketId == MinecraftPacketIds::FullChunkData || mcPacketId == MinecraftPacketIds::SubChunkPacket) {
        std::optional<std::string> adapted;
        if (isCrossVersionMode() && mcPacketId == MinecraftPacketIds::FullChunkData) {
            adapted = core::protocol::adaptLevelChunkClientBiomeUpdate(
                payload,
                core::protocol::isGameVersionAtLeast(core::format::PlaybackMeta::currentGameVersion(), 60)
            );
        }
        int const index = cacheInlineChunkPacket(mcPacketId, adapted ? std::move(*adapted) : std::string(payload));
        enqueueCachedChunkPacket(index, mcPacketId == MinecraftPacketIds::FullChunkData);
        return;
    }

    if (mIsProcessingSnapshot) {
        if (core::replay::isSnapshotImmediateGamePacket(packetId, payload)) {
            if (!applyGamePacketInternal(mcPacketId, payload)) {
                if (isCrossVersionMode()) recordDroppedPacket();
                else mReplayFailed = true;
            }
            return;
        }
        mPendingSnapshotGamePackets.emplace_back(mcPacketId, std::string(payload));
        return;
    }
    if (!applyGamePacketInternal(mcPacketId, payload)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

void WindowsReplayBackend::applyLocalPlayerPayload(std::string_view payload) {
    if (mIsProcessingSnapshot) {
        if (mPendingSnapshotLocalPlayer) {
            if (isCrossVersionMode()) {
                getLogger().warn("Replay snapshot {} contains duplicate CreateLocalPlayer action", mActiveChunkIndex);
                recordDroppedFrames();
                return;
            }
            getLogger().error("Replay snapshot {} contains more than one CreateLocalPlayer action", mActiveChunkIndex);
            mReplayFailed = true;
            return;
        }
        mPendingSnapshotLocalPlayer = std::string(payload);
        return;
    }

    if (!applyGamePacketInternal(MinecraftPacketIds::AddPlayer, payload, true)) {
        if (isCrossVersionMode()) recordDroppedPacket();
        else mReplayFailed = true;
    }
}

void WindowsReplayBackend::applyPersistentChunk(std::string_view payload) {
    if (!isCrossVersionMode()) return;

    try {
        auto col = core::format::decodePersistentChunkColumn(payload);
        if (!col) {
            recordDroppedFrames();
            return;
        }

        auto levelBase = MinecraftPackets::createPacket(MinecraftPacketIds::FullChunkData);
        if (!levelBase || levelBase->getId() != MinecraftPacketIds::FullChunkData) {
            recordDroppedFrames();
            return;
        }
        auto& level           = static_cast<LevelChunkPacket&>(*levelBase);
        level.mPos            = ChunkPos{col->chunkX, col->chunkZ};
        level.mDimensionId    = game::compat::makeDimensionType(col->dimensionId);
        level.mCacheEnabled   = false;
        level.mSubChunksCount = 0;
        [](auto& pkt) {
            if constexpr (requires { pkt.mClientNeedsToRequestSubchunks; }) {
                pkt.mClientNeedsToRequestSubchunks = true;
            }
        }(level);
        level.mClientRequestSubChunkLimit = -1;
        level.mCacheMetadata->clear();
        level.mSerializedChunk = col->biomesAndBorders;

        BinaryStream levelStream;
        level.write(levelStream);
        int const levelIndex =
            cacheInlineChunkPacket(MinecraftPacketIds::FullChunkData, std::move(levelStream.mBuffer));
        enqueueCachedChunkPacket(levelIndex, true);

        if (!col->subChunks.empty()) {
            auto subBase = MinecraftPackets::createPacket(MinecraftPacketIds::SubChunkPacket);
            if (!subBase || subBase->getId() != MinecraftPacketIds::SubChunkPacket) {
                recordDroppedFrames();
                return;
            }
            auto& subChunkPacket          = static_cast<SubChunkPacket&>(*subBase);
            subChunkPacket.mCacheEnabled  = false;
            subChunkPacket.mDimensionType = game::compat::makeDimensionType(col->dimensionId);
            subChunkPacket.mCenterPos     = SubChunkPos{col->chunkX, col->minimumSubChunkY, col->chunkZ};
            subChunkPacket.mSubChunkData->clear();
            subChunkPacket.mSubChunkData->reserve(col->subChunks.size());

            for (auto const& persistentSub : col->subChunks) {
                SubChunkPacket::SubChunkPosOffset offset{};
                offset.mX         = static_cast<schar>(persistentSub.offsetX);
                offset.mY         = static_cast<schar>(persistentSub.offsetY);
                offset.mZ         = static_cast<schar>(persistentSub.offsetZ);
                auto const result = persistentSub.allAir ? SubChunkPacket::SubChunkRequestResult::SuccessAllAir
                                                         : SubChunkPacket::SubChunkRequestResult::Success;
                subChunkPacket.mSubChunkData->emplace_back(offset, result);
                auto& entry               = subChunkPacket.mSubChunkData->back();
                entry.mSerializedSubChunk = persistentSub.serializedSubChunk;
                [](auto& d) {
                    if constexpr (requires { d.mBlobId->reset(); }) {
                        d.mBlobId = std::nullopt;
                    } else {
                        d.mBlobId = 0;
                    }
                }(entry);

                auto& hm                = *entry.mHeightMapData;
                hm.mRenderHeightMapType = SubChunkPacket::HeightMapDataType::NoData;
                if (persistentSub.heightMapType == 1 && persistentSub.heightMapBytes.size() == 256) {
                    hm.mHeightMapType = SubChunkPacket::HeightMapDataType::HasData;
                    std::array<std::array<schar, 16>, 16> hmArray{};
                    std::memcpy(hmArray.data(), persistentSub.heightMapBytes.data(), 256);
                    hm.mSubchunkHeightMap = hmArray;
                } else {
                    hm.mHeightMapType = static_cast<SubChunkPacket::HeightMapDataType>(persistentSub.heightMapType);
                    [](auto& mapField) {
                        if constexpr (requires { mapField->reset(); }) {
                            mapField->reset();
                        }
                    }(hm.mSubchunkHeightMap);
                }
            }

            BinaryStream subChunkStream;
            subChunkPacket.write(subChunkStream);
            int const subIndex =
                cacheInlineChunkPacket(MinecraftPacketIds::SubChunkPacket, std::move(subChunkStream.mBuffer));
            enqueueCachedChunkPacket(subIndex, false);
        }
    } catch (std::exception const& exception) {
        getLogger().warn("Dropping persistent chunk in cross-version mode: {}", exception.what());
        recordDroppedFrames();
    } catch (...) {
        getLogger().warn("Dropping persistent chunk in cross-version mode");
        recordDroppedFrames();
    }
}

void WindowsReplayBackend::applyPersistentBlockUpdates(core::format::PersistentBlockUpdates const& batch) {
    if (!isCrossVersionMode()) return;

    auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
    if (!replayDimension) {
        recordDroppedBlocks();
        return;
    }
    if (game::compat::dimensionIdValue(replayDimension->getDimensionId()) != batch.dimensionId) {
        return;
    }

    auto&      blockSource   = replayDimension->getBlockSourceFromMainChunkSource();
    auto const changeContext = []<typename Ctx = BlockChangeContext>() -> Ctx {
        if constexpr (requires { Ctx::structureChange(); }) {
            return Ctx::structureChange();
        } else {
            Ctx ctx{};
            ctx.mContextSource = StatelessBlockChangeContext::Structure;
            return ctx;
        }
    }();

    for (auto const& entry : batch.entries) {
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
            bool const     applied = entry.layer == 0 ? blockSource.setBlock(pos, *block, 3, nullptr, changeContext)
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

void WindowsReplayBackend::applyPersistentItemUpdate(core::format::PersistentItemUpdateEntry const& entry) {
    if (!isCrossVersionMode()) return;

    if (!mReplayPlayer) {
        recordDroppedItems();
        return;
    }

    auto& level        = mReplayPlayer->getLevel();
    auto  resolveActor = [&]() -> Actor* {
        bool const isRecordedLocal = entry.actorUniqueId == core::protocol::kRecordedPlayerUniqueId
                                  || entry.actorRuntimeId == core::protocol::kRecordedPlayerRuntimeId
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

    try {
        Actor* actor = resolveActor();
        if (!actor) {
            recordDroppedItems();
            return;
        }
        if (!entry.wasNonEmpty) {
            applySlot(*actor, entry.slot, ItemStack::EMPTY_ITEM());
            return;
        }
        auto tag = CompoundTag::fromBinaryNbt(entry.itemNbt, true);
        if (!tag) {
            recordDroppedItems();
            return;
        }
        ItemStack item = ItemStack::fromTag(*tag, level);
        if (item.isNull()) {
            recordDroppedItems();
            return;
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

bool WindowsReplayBackend::shouldInterruptCurrentTick() const noexcept {
    return mReplayFailed || mSeekDeferral.tickInterrupted() || mDimensionTransition.isPending();
}

// =========================================================================
// Packets Helpers
// =========================================================================

bool WindowsReplayBackend::applyPendingSnapshotLocalPlayer() {
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} has no pending local player to create", mActiveChunkIndex);
        return false;
    }

    auto payload = std::move(*mPendingSnapshotLocalPlayer);
    mPendingSnapshotLocalPlayer.reset();
    if (!applyGamePacketInternal(MinecraftPacketIds::AddPlayer, payload, true)) {
        getLogger().error("Unable to apply the CreateLocalPlayer action for replay snapshot {}", mActiveChunkIndex);
        return false;
    }
    return true;
}

void WindowsReplayBackend::warnSkippedCustomPacket(std::string_view reason) {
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

bool WindowsReplayBackend::applyGamePacketInternal(
    MinecraftPacketIds packetId,
    std::string_view   payload,
    bool               recordedLocalPlayer
) {
    if (isContainerScreenOpener(packetId) || packetId == MinecraftPacketIds::ContainerClose
        || packetId == MinecraftPacketIds::ShowModalForm || packetId == MinecraftPacketIds::ClientboundCloseScreen) {
        return trackScreenPacket(packetId, payload);
    }
    auto const rawPacketId = static_cast<uint16_t>(packetId);
    // An older recording may still carry packets the recorder now ignores.
    auto const semantics = packet::describePacketLifecycle(packetId);
    if (semantics.lifecycle == packet::PacketLifecycle::Ignore) {
        if (!packet::isEntityMovementPacket(rawPacketId)) return true;
        if (mReplayPlayer) {
            auto const runtimeId = packet::readMovementPacketRuntimeId(rawPacketId, payload);
            if (runtimeId && *runtimeId == mReplayPlayer->getRuntimeID().rawID) {
                return true;
            }
        }
    }

    // Registration handshakes belong only to the live peer connection and must not mutate PacketPeers during replay.
    if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket
        && (packet::isLeviLaminaRegisterPacket(payload) || packet::isIgnoredCustomPacket(payload))) {
        return true;
    }
    // The client registry is built once at login; skip post-join ItemRegistryPacket when the recorded
    // table already went in or in cross-version mode (which intentionally keeps the local registry),
    // because deserializing it post-join lacks ScopedItemRegistry.
    if (packetId == MinecraftPacketIds::ItemRegistryPacket
        && (mRecordedItemRegistryApplied.load(std::memory_order_acquire) || isCrossVersionMode())) {
        return true;
    }
    if (isInSeekBulkCatchUp() && core::replay::shouldDropPacketDuringSeekCatchUp(rawPacketId, payload)) {
        return true;
    }
    uint8_t const storageVersion =
        mMeta.storageVersion > 0 ? static_cast<uint8_t>(std::min(mMeta.storageVersion, 255)) : uint8_t{0};
    if (core::replay::shouldDropCrossVersionBlockEdit(rawPacketId, isCrossVersionMode(), storageVersion)) {
        return true;
    }

    if (!mNetworkHandler) {
        if (packetId == MinecraftPacketIds::LeviLaminaRuntimePacket) {
            warnSkippedCustomPacket("unable to create or bind handler");
            return true;
        }
        getLogger().error(
            "Unable to bind replay game packet {}: network handler unavailable",
            static_cast<int>(packetId)
        );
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

    auto const observed = core::replay::ReplayEnvironmentObserver(mEnvironment.state())
                              .observe(
                                  rawPacketId,
                                  payload,
                                  mIsProcessingSnapshot,
                                  mChunkInjectionPending,
                                  mSeekDeferral.timelineStreaming()
                              );
    if (observed.consumed) {
        enforceReplayWorldTime();
        return true;
    }

    std::string_view const     packetPayload = observed.rewritten ? std::string_view{*observed.rewritten} : payload;
    std::optional<std::string> trustedSkin;
    if (packetId == MinecraftPacketIds::PlayerSkin) {
        trustedSkin = ports::packetCodec().setPlayerSkinTrusted(packetPayload, true);
    }
    ReadOnlyBinaryStream stream(trustedSkin ? std::string_view{*trustedSkin} : packetPayload, false);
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
            getLogger().warn("Dropping replay game packet {} after unknown read error", static_cast<int>(packetId));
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

    if (observed.cycleRuleFiltered) {
        enforceReplayWorldTime();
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
                        applyTrustedReplaySkin(*entry.mSkin);
                    }
                } else if (listPkt.mAction == PlayerListPacketType::Remove) {
                    std::string const choice      = nativeUserSubjectChoice();
                    bool              subjectLeft = false;
                    for (auto const& entry : entries) {
                        auto const uuid = entry.mUUID->asString();
                        if (uuid.empty()) continue;
                        if (!choice.empty() && uuid == choice) subjectLeft = true;
                        forgetReplayIdentity(uuid);
                    }
                    if (subjectLeft) {
                        getLogger()
                            .debug("replay subject left uuid={} tick={} fallback=recorder", choice, mCurrentTick);
                        setNativeSubjectChoice({});
                    } else {
                        rebindReplaySubject();
                    }
                }
            } else {
                // 26.40+ carries the action per entry (variant of RemoveEntry / AddEntry) instead of on the packet.
                std::string const choice      = nativeUserSubjectChoice();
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
                                applyTrustedReplaySkin(*item.mSkin);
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
                    setNativeSubjectChoice({});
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
    }

    if (packetId == MinecraftPacketIds::ChangeDimension) {
        if (!mReplayPlayer) return false;
        auto const&                           change   = static_cast<ChangeDimensionPacket const&>(*packet);
        auto const&                           position = *change.mPos;
        auto const&                           rotation = mReplayPlayer->getRotation();
        core::format::PlaybackSnapshotContext ctx{};
        ctx.x     = position.x;
        ctx.y     = position.y;
        ctx.z     = position.z;
        ctx.yaw   = rotation.y;
        ctx.pitch = rotation.x;
        (void)ensureReplayDimension(*change.mDimensionId, ctx);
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
        auto&               addPlayer = static_cast<AddPlayerPacket&>(*packet);
        ActorUniqueID const recordedPlayerUniqueId{core::protocol::kRecordedPlayerUniqueId};
        entityPosition = *addPlayer.mPos;
        entityId       = [&](auto& pkt) -> ActorUniqueID {
            if constexpr (requires { pkt.mAbilitiesData; }) {
                std::optional<ActorUniqueID> sourceId;
                if (recordedLocalPlayer) {
                    sourceId = *pkt.mAbilitiesData->mTargetPlayer;
                } else if (auto client = playback::game::clientInstance(); client && client->getLocalPlayer()) {
                    sourceId = client->getLocalPlayer()->getOrCreateUniqueID();
                }
                if (sourceId) {
                    if (pkt.mAbilitiesData->mTargetPlayer->rawID == sourceId->rawID) {
                        pkt.mAbilitiesData->mTargetPlayer = recordedPlayerUniqueId;
                    }
                    for (auto& link : *pkt.mLinks) {
                        if (link.A->rawID == sourceId->rawID) link.A = recordedPlayerUniqueId;
                        if (link.B->rawID == sourceId->rawID) link.B = recordedPlayerUniqueId;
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

    if (mSeekDeferral.chunksDeferred() && !mIsProcessingSnapshot) {
        if (holdSeekBlockPacket(*packet, payload)) return true;
        if (addsEntity) {
            // An entity added to a column the client has not loaded may never be placed, so its chunk lands first.
            ChunkPos const column{
                static_cast<int>(std::floor(entityPosition.x)) >> 4,
                static_cast<int>(std::floor(entityPosition.z)) >> 4
            };
            auto const* replayDimension = mReplayDimension.load(std::memory_order_acquire);
            if (replayDimension && mSeekDeferral.holdsColumn(core::replay::ChunkColumnKey{column.x, column.z})) {
                auto chunk = replayDimension->mChunkSource->getExistingChunk(column);
                if (!chunk || chunk->mIsEmptyClientChunk
                    || chunk->mLoadState->load(std::memory_order_acquire) != ChunkState::Loaded) {
                    flushSeekChunks();
                    if (mReplayFailed) return false;
                    mSeekDeferral.interruptForChunk(
                        static_cast<uint16_t>(packetId),
                        std::string(payload),
                        recordedLocalPlayer,
                        mChunkInjectionPending
                    );
                    if (!mChunkInjectionPending) return releaseSeekPackets();
                    return true;
                }
            }
        }
    }
    if (mSeekDeferral.timelineStreaming() && !mIsProcessingSnapshot) {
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
                    game::compat::makeDimensionType(static_cast<int>(mapPacket.mDimension)),
                    static_cast<int>(mapPacket.mScale)
                );
            }
        }
    }

    if (packetId == MinecraftPacketIds::RemoveActor && mScreenPreviewState.active().has_value()) {
        auto const id = *static_cast<RemoveActorPacket const&>(*packet).mEntityId;
        if (mScreenPreviewState.shouldCloseForRemovedActor(id.rawID)) {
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
            getLogger().warn("Dropping replay game packet {} after unknown handler error", static_cast<int>(packetId));
            recordDroppedPacket();
            return true;
        }
    } else {
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }

    if (packetId == MinecraftPacketIds::SetTime || observed.weatherEventChanged) {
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
                        game::compat::makeDimensionType(static_cast<int>(map.mDimension)),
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
                cancelNativeMovementInterpolation(*actor, position, rotation, rotation.y, mReplayWalkAnimations);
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
        std::optional<visuals::EntityRenderKey> removedKey;
        if (auto const renderKey = mEntityRenderKeys.find(id); renderKey != mEntityRenderKeys.end()) {
            removedKey = renderKey->second;
            visuals::removeReplayEntityPose(renderKey->second);
            mEntityRenderKeys.erase(renderKey);
        }
        mReplayHandBobTick.erase(id.rawID);
        mReplayWalkAnimations.erase(id.rawID);
        markReplayPlayerAbsent(id);
        if (removedKey && visuals::isReplaySubject(*removedKey)) visuals::setReplaySubject(std::nullopt);
        rebindReplaySubject();
        break;
    }
    case MinecraftPacketIds::SetDisplayObjective: {
        auto const& objectiveName = *static_cast<SetDisplayObjectivePacket const&>(*packet).mObjectiveName;
        mReplayScoreboard.trackObjective(objectiveName);
        break;
    }
    case MinecraftPacketIds::RemoveObjective:
        mReplayScoreboard.untrackObjective(*static_cast<RemoveObjectivePacket const&>(*packet).mObjectiveName);
        break;
    case MinecraftPacketIds::PlayerEquipment: {
        auto const& equipment = static_cast<MobEquipmentPacket const&>(*packet);
        if (equipment.mContainerId != ContainerID::Inventory) break;
        if (equipment.mRuntimeId->rawID == core::protocol::kRecordedPlayerRuntimeId) break;
        auto const level = playback::game::clientLevel();
        if (!level) break;
        int const slot = equipment.mSlot;
        if (slot < 0 || slot >= 9) break;
        if (!mReplayHotbars) {
            mReplayHotbars = std::make_unique<ReplayHotbarStore>();
        }
        auto& hotbar                            = mReplayHotbars->entries[equipment.mRuntimeId->rawID];
        hotbar.items[static_cast<size_t>(slot)] = itemFromDescriptor(*equipment.mItem, level->getBlockPalette());
        hotbar.selected                         = std::clamp(static_cast<int>(equipment.mSelectedSlot), 0, 8);
        break;
    }
    case MinecraftPacketIds::UpdateAttributes: {
        auto& attributes = static_cast<UpdateAttributesPacket&>(*packet);
        if (mReplayPlayer && attributes.mRuntimeId->rawID == core::protocol::kRecordedPlayerRuntimeId) {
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
        if (gameType.mTargetPlayer->rawID == core::protocol::kRecordedPlayerUniqueId) {
            visuals::setReplayHudGameType(static_cast<int>(gameType.mPlayerGameType));
        }
        break;
    }
    default:
        break;
    }
    return true;
}

bool WindowsReplayBackend::flushPendingSnapshotGamePackets(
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

        if (!applyGamePacketInternal(packetId, payload)) {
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

} // namespace playback::platform::windows::replay
