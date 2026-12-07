#include "ReplaySessionInternal.h"

#include "playback/CompatApi.h"
#include "playback/audio/MemorySoundAttenuation.h"
#include "playback/audio/MemorySoundHooks.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/format/ModDataCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/EntityCompat.h"
#include "playback/integration/ModDataRegistry.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/sound/SoundEngine.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/deps/shared_types/legacy/actor/ArmorSlot.h"
#include "mc/deps/vanilla_components/OnGroundFlagComponent.h"
#include "mc/entity/components/ActorRotationComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/entity/components/MovementInterpolatorComponent.h"
#include "mc/entity/components/RenderPositionComponent.h"
#include "mc/entity/components/RenderRotationComponent.h"
#include "mc/entity/components/WalkDistComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/world/actor/BuiltInActorComponents.h"
#include "mc/world/level/BlockSource.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/block/BlockChangeContext.h"
#include "mc/world/level/block/StatelessBlockChangeContext.h"
#include "mc/world/level/block/block_serialization_utils/BlockSerializationUtils.h"
#include "mc/world/level/block/block_serialization_utils/NBTState.h"
#include "mc/world/level/dimension/Dimension.h"

#include "zip.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace playback::record;
using namespace detail;

namespace detail {

void resetReplayWalkAnimation(Actor& actor, std::optional<visuals::EntityRenderKey> renderKey) {
    gReplayWalkAnimState.erase(actor.getOrCreateUniqueID().rawID);
    if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO   = 0.0f;
        walk->mWalkAnimSpeed    = 0.0f;
        walk->mWalkAnimPos      = 0.0f;
        walk->mMovementThisTick = 0.0f;
    }
    if (renderKey) {
        visuals::removeReplayEntityWalkAnimation(*renderKey);
    }
}

void advanceReplayWalkAnimation(
    Actor&                                  actor,
    float                                   horizontalDistance,
    bool                                    riding,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
) {
    auto&       state        = gReplayWalkAnimState[actor.getOrCreateUniqueID().rawID];
    float const prevSpeed    = state.speedNew;
    float const prevPos      = state.pos;
    float const targetSpeed  = riding ? 0.0f : std::min(horizontalDistance * 4.0f, 1.0f);
    state.speedOld           = state.speedNew;
    state.speedNew          += (targetSpeed - state.speedNew) * 0.4f;
    state.pos               += state.speedNew;
    state.lastTick           = tick;

    if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = state.speedOld;
        walk->mWalkAnimSpeed  = state.speedNew;
        walk->mWalkAnimPos    = state.pos;
    }
    if (renderKey) {
        visuals::queueReplayEntityWalkAnimation(*renderKey, prevSpeed, state.speedNew, prevPos, state.pos);
    }
}

void decayIdleReplayWalkAnimation(
    Level&                                                             level,
    Actor const*                                                       replayPlayer,
    std::unordered_set<ActorUniqueID> const&                           recordedEntityIds,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& entityRenderKeys,
    int                                                                tick
) {
    for (auto it = gReplayWalkAnimState.begin(); it != gReplayWalkAnimState.end();) {
        auto& state = it->second;
        if (state.lastTick == tick) {
            ++it;
            continue;
        }
        ActorUniqueID const id{it->first};
        if (!recordedEntityIds.contains(id)) {
            it = gReplayWalkAnimState.erase(it);
            continue;
        }
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == replayPlayer) {
            ++it;
            continue;
        }
        float const prevSpeed  = state.speedNew;
        float const prevPos    = state.pos;
        state.speedOld         = state.speedNew;
        state.speedNew        += (0.0f - state.speedNew) * 0.4f;
        state.pos             += state.speedNew;
        state.lastTick         = tick;

        bool const settled = state.speedNew < 1e-4f && state.speedOld < 1e-4f;
        if (settled) {
            state.speedOld = 0.0f;
            state.speedNew = 0.0f;
        }
        if (auto* walk = game::compat::walkAnimationComponent(*actor)) {
            walk->mWalkAnimSpeedO = state.speedOld;
            walk->mWalkAnimSpeed  = state.speedNew;
            walk->mWalkAnimPos    = state.pos;
        }
        if (auto distance = actor->getEntityContext().tryGetComponent<WalkDistComponent>()) {
            distance->mPrevious = distance->mCurrent;
        }
        if (auto const keyIt = entityRenderKeys.find(id); keyIt != entityRenderKeys.end()) {
            visuals::queueReplayEntityWalkAnimation(keyIt->second, prevSpeed, state.speedNew, prevPos, state.pos);
        }
        if (settled) {
            it = gReplayWalkAnimState.erase(it);
        } else {
            ++it;
        }
    }
}

// Replay disables interpolation steps, so packet head/body yaw must be applied directly.
void pinReplayEntityHeadRotation(Actor& actor, float headYaw, float bodyYaw) {
    actor.setYHeadRotations(headYaw, headYaw);
    if (auto bodyRotation = actor.getEntityContext().tryGetComponent<MobBodyRotationComponent>()) {
        bodyRotation->mYBodyRot  = bodyYaw;
        bodyRotation->mYBodyRotO = bodyYaw;
    }
}

// Bedrock's WalkDistComponent advances by exactly the horizontal distance moved (measured live, ratio 1.000).
constexpr float WalkDistancePerBlock = 1.0f;

void applyReplayEntityMovement(
    Actor&                                  actor,
    Vec3 const&                             position,
    visuals::EntityRenderPose const&        previousPose,
    Vec2 const&                             rotation,
    float                                   headYaw,
    bool                                    onGround,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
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

    auto& entityContext = actor.getEntityContext();
    if (onGround) {
        if (!entityContext.hasComponent<OnGroundFlagComponent>()) {
            entityContext.getRegistry().emplace<OnGroundFlagComponent>(entityContext.mEntity);
        }
    } else {
        entityContext.removeComponent<OnGroundFlagComponent>();
    }

    float const horizontal = std::hypot(state.mPosDelta->x, state.mPosDelta->z);
    bool const  riding     = isActorRiding(actor);
    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
        if (!riding) {
            distance->mCurrent += horizontal * WalkDistancePerBlock;
        }
    }
    advanceReplayWalkAnimation(actor, horizontal, riding, tick, renderKey);
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, riding ? 0.0f : horizontal);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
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
    Actor&                                  actor,
    Vec3 const&                             position,
    Vec2 const&                             rotation,
    float                                   headYaw,
    float                                   bodyYaw,
    bool                                    onGround,
    bool                                    snapMovement,
    int                                     tick,
    std::optional<visuals::EntityRenderKey> renderKey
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

    if (auto distance = entityContext.tryGetComponent<WalkDistComponent>()) {
        distance->mPrevious = distance->mCurrent;
    }
    if (snapMovement) {
        resetReplayWalkAnimation(actor, renderKey);
    } else if (gReplayWalkAnimState.contains(actor.getOrCreateUniqueID().rawID)) {
        advanceReplayWalkAnimation(actor, 0.0f, true, tick, renderKey);
    } else if (auto* walk = game::compat::walkAnimationComponent(actor)) {
        walk->mWalkAnimSpeedO = 0.0f;
        walk->mWalkAnimSpeed  = 0.0f;
    }
    if (actor.isPlayer()) {
        updateReplayHandBob(actor, 0.0f);
        gReplayHandBobTick[actor.getOrCreateUniqueID().rawID] = tick;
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

} // namespace detail

namespace {

float decodeRotationByte(uchar value) { return static_cast<float>(static_cast<schar>(value)) * (360.0f / 256.0f); }

} // namespace

void ReplaySession::handleLocalCameraOffset(PlaybackBuffer& data) {
    float const                              x         = data.getFloat().value();
    float const                              y         = data.getFloat().value();
    float const                              z         = data.getFloat().value();
    float const                              fov       = data.getFloat().value();
    bool const                               hasView   = data.getBool().value();
    float const                              viewX     = data.getFloat().value();
    float const                              viewY     = data.getFloat().value();
    float const                              viewZ     = data.getFloat().value();
    float const                              viewYaw   = data.getFloat().value();
    float const                              viewPitch = data.getFloat().value();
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
    if (isInSeekBulkCatchUp()) {
        for (int index = 0; index < count; ++index) {
            (void)data.getFloat().value();
            (void)data.getFloat().value();
            (void)data.getFloat().value();
        }
        return;
    }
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

    float      effectiveVolume = volume;
    auto const compatCamera    = resolveEffectiveCompatCamera();
    bool const isFirstPersonRecorderFollow =
        compatCamera.firstPersonFollow && compatCamera.followedSubject.has_value() && mRecordedLocalPlayerId.has_value()
        && resolveReplaySubjectId(*compatCamera.followedSubject) == mRecordedLocalPlayerId;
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
                auto const                                   entryName = std::format("sounds/{:016x}.bin", contentHash);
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

    auto client = playback::game::clientInstance();
    if (!client) return;
    auto const soundEngine = client->getSoundEngine().get();
    if (!soundEngine) return;

    uint8_t const slot = mMemorySoundSlot;
    mMemorySoundSlot   = static_cast<uint8_t>((mMemorySoundSlot + 1) & 7);
    auto const alias   = std::format("playback_mem/{:016x}#{}", contentHash, slot);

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

void ReplaySession::handleModChannelDict(PlaybackBuffer& data) {
    auto       entries   = core::format::readModChannelDict(data);
    bool const fullyRead = (data.mReadPointer == data.getWritePointer());
    data.mReadPointer    = data.getWritePointer();
    if (!entries || !fullyRead) {
        recordDroppedFrames();
        return;
    }
    for (auto& entry : *entries) {
        uint16_t const id = entry.channelId;
        mChunkModChannels.insert_or_assign(id, std::move(entry));
    }
}

void ReplaySession::handleModStateBaseline(PlaybackBuffer& data) {
    auto       entries   = core::format::readModStateBaseline(data);
    bool const fullyRead = (data.mReadPointer == data.getWritePointer());
    data.mReadPointer    = data.getWritePointer();
    if (!entries || !fullyRead) {
        recordDroppedFrames();
        return;
    }

    uint32_t const flags = PLAYBACK_RECORD_BASELINE | (isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : 0u);
    int64_t const  liveRecordedPlayerId = getRecordedPlayerRuntimeId();
    int64_t const  localActorId =
        liveRecordedPlayerId != 0 ? liveRecordedPlayerId : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    auto& registry = integration::ModDataRegistry::instance();
    for (auto const& entry : *entries) {
        auto const it = mChunkModChannels.find(entry.channelId);
        if (it == mChunkModChannels.end()) continue;
        auto const&   channel = it->second;
        int64_t const actorId = entry.isLocalPlayer ? localActorId : entry.actorRuntimeId;
        registry.deliverModRecord(
            channel.name,
            channel.kind,
            channel.version,
            static_cast<int64_t>(mCurrentTick),
            actorId,
            flags,
            entry.payload
        );
    }
}

void ReplaySession::handleModData(PlaybackBuffer& data) {
    auto       entry     = core::format::readModData(data);
    bool const fullyRead = (data.mReadPointer == data.getWritePointer());
    data.mReadPointer    = data.getWritePointer();
    if (!entry || !fullyRead) {
        recordDroppedFrames();
        return;
    }

    auto const it = mChunkModChannels.find(entry->channelId);
    if (it == mChunkModChannels.end()) return;
    auto const& channel = it->second;
    int64_t     actorId = entry->actorRuntimeId;
    if (entry->isLocalPlayer) {
        int64_t const liveRecordedPlayerId = getRecordedPlayerRuntimeId();
        actorId                            = liveRecordedPlayerId != 0 ? liveRecordedPlayerId
                                                                       : static_cast<int64_t>(record::RecordedPlayerRuntimeIdValue);
    }
    uint32_t const flags = isInSeekBulkCatchUp() ? PLAYBACK_RECORD_CATCH_UP : PLAYBACK_RECORD_NONE;
    integration::ModDataRegistry::instance().deliverModRecord(
        channel.name,
        channel.kind,
        channel.version,
        static_cast<int64_t>(mCurrentTick),
        actorId,
        flags,
        entry->payload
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
        bool const isRecordedLocal = entry.actorUniqueId == record::RecordedPlayerUniqueIdValue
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
    bool const bulkCatchUp    = isInSeekBulkCatchUp();

    auto const markerOrCount = data.getVarInt().value();
    if (markerOrCount == 0) {
        auto const count = data.getVarInt().value();
        if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

        if (bulkCatchUp) {
            for (int index = 0; index < count; ++index) {
                ActorUniqueID const id{data.getVarInt64().value()};
                Vec3 const          position{data.getFloat().value(), data.getFloat().value(), data.getFloat().value()};
                Vec2 const          rotation{data.getFloat().value(), data.getFloat().value()};
                float const         headYaw  = data.getFloat().value();
                float const         bodyYaw  = data.getFloat().value();
                bool const          onGround = data.getBool().value();
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{position, rotation, headYaw, bodyYaw, onGround, false, false, false}
                );
                mSeekBulkCatchUpDirty = true;
            }
            return;
        }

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
                    mCurrentTick,
                    renderKey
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
            if (snapMovement) {
                cancelNativeMovementInterpolation(*actor, position, rotation, headYaw);
                if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
            } else {
                applyReplayEntityMovement(
                    *actor,
                    position,
                    previousPose,
                    rotation,
                    headYaw,
                    onGround,
                    mCurrentTick,
                    renderKey
                );
            }
        }
        return;
    }

    auto const count = markerOrCount;
    if (count < 0) throw std::runtime_error("Entity movement count cannot be negative");

    if (bulkCatchUp) {
        for (int index = 0; index < count; ++index) {
            ActorUniqueID const id{data.getVarInt64().value()};
            bool const          isPlayer = data.getBool().value();
            auto const          x        = data.getFloat().value();
            auto const          y        = data.getFloat().value();
            auto const          z        = data.getFloat().value();
            Vec3 const          targetPosition{x, y, z};
            if (isPlayer) {
                auto const pitch    = data.getFloat().value();
                auto const yaw      = data.getFloat().value();
                auto const headYaw  = data.getFloat().value();
                bool const onGround = data.getBool().value();
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{
                        targetPosition,
                        Vec2{pitch, yaw},
                        headYaw,
                        yaw,
                        onGround,
                        false,
                        true,
                        false
                }
                );
                mSeekBulkCatchUpDirty = true;
            } else {
                auto const header   = data.getByte().value();
                auto const rotX     = data.getByte().value();
                auto const rotY     = data.getByte().value();
                auto const headRotY = data.getByte().value();
                auto const bodyRotY = data.getByte().value();
                bool const onGround = (header & 1) != 0;
                if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) continue;
                mDeferredSeekEntityMoves.insert_or_assign(
                    id,
                    DeferredSeekEntityMove{
                        targetPosition,
                        Vec2{decodeRotationByte(rotX), decodeRotationByte(rotY)},
                        decodeRotationByte(headRotY),
                        decodeRotationByte(bodyRotY),
                        onGround,
                        true,
                        false,
                        true,
                        header,
                        rotX,
                        rotY,
                        headRotY,
                        bodyRotY
                }
                );
                mSeekBulkCatchUpDirty = true;
            }
        }
        return;
    }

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
                mCurrentTick,
                renderKey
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
            if (snapMovement) {
                cancelNativeMovementInterpolation(*actor, targetPosition, rotation, currentPose.headYaw);
                if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
            } else {
                applyReplayEntityMovement(
                    *actor,
                    targetPosition,
                    previousPose,
                    rotation,
                    currentPose.headYaw,
                    onGround,
                    mCurrentTick,
                    renderKey
                );
            }
        }
    }
}

} // namespace playback::replay
