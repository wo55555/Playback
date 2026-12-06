#include "ReplaySessionInternal.h"

#include "playback/action/Action.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/game/Services.h"
#include "playback/game/compat/DimensionCompat.h"
#include "playback/game/compat/SdkCompat.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayEntityVisibility.h"

#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/SceneType.h"
#include "mc/client/gui/screens/interfaces/ISceneStack.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/file/Path.h"
#include "mc/deps/core/file/PathView.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/entity/components/LocalPlayerDimensionWaitComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/PacketSender.h"
#include "mc/network/packet/ChangeDimensionPacket.h"
#include "mc/network/packet/DimensionDataPacket.h"
#include "mc/network/packet/GameRulesChangedPacket.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/PlayerActionPacket.h"
#include "mc/network/packet/PlayerActionType.h"
#include "mc/network/packet/RemoveActorPacket.h"
#include "mc/network/packet/RemoveObjectivePacket.h"
#include "mc/network/packet/SetTimePacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/server/NetworkChunkPublisher.h"
#include "mc/world/level/DaylightCycle.h"
#include "mc/world/level/DimensionManager.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/Weather.h"
#include "mc/world/level/chunk/ChunkSource.h"
#include "mc/world/level/chunk/ChunkViewSource.h"
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/dimension/DimensionArguments.h"
#include "mc/world/level/storage/GameRule.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"
#include "mc/world/level/storage/ILevelListCache.h"
#include "mc/world/level/storage/LevelData.h"

#include "uuid.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace playback::replay {
using namespace playback::action;
using namespace playback::packet;
using namespace playback::record;
using namespace detail;

namespace detail {

void lockReplayWorldRules(GameRules& gameRules) { game::compat::lockReplayWorldGameRules(gameRules); }

} // namespace detail

namespace {

bool isValidReplayLevelId(std::string_view levelId) {
    if (!levelId.starts_with(ReplayLevelIdPrefix)) return false;

    auto uuidText = levelId.substr(ReplayLevelIdPrefix.size());
    auto uuid     = uuids::uuid::from_string(uuidText);
    return uuid && uuids::to_string(*uuid) == uuidText;
}

} // namespace

void ReplaySession::setTimeOfDayOverride(std::optional<double> ticks) noexcept {
    mTimeOfDayOverride = ticks;
    visuals::setReplayWorldTimeOverride(mTimeOfDayOverride);
    enforceReplayWorldTime();
}

void ReplaySession::setWeatherOverride(visuals::ReplayWeatherMode mode) noexcept {
    if (mWeatherOverride != mode) {
        mWeatherOverride           = mode;
        mWeatherRendererNeedsPrime = mode == visuals::ReplayWeatherMode::Rain
                                  || mode == visuals::ReplayWeatherMode::Snow
                                  || mode == visuals::ReplayWeatherMode::Thunder;
        if (!mWeatherRendererNeedsPrime) mLastPrimedWeatherPos.reset();
    }
    visuals::setReplayWeatherOverride(mWeatherOverride);
    enforceReplayWorldTime();
}

void ReplaySession::enforceReplayWorldTime(std::optional<float> partialTickOverride) {
    if (!mActive) return;

    if (mReplayPlayer && (mReplayTime || mTimeOfDayOverride)) {
        int const effectiveInt =
            mTimeOfDayOverride ? static_cast<int>(std::floor(*mTimeOfDayOverride)) : *mReplayTime;
        auto& level = mReplayPlayer->getLevel();
        if (level.getTime() != effectiveInt) level.setTime(effectiveInt);
    }

    if (mReplayTime) {
        bool const daylightRunning =
            mRecordedDoDaylightCycle
            && (partialTickOverride.has_value() ? (mSeekTargetTick < 0) : (!mIsPaused && mSeekTargetTick < 0));
        float partial = 0.0f;
        if (daylightRunning) {
            if (partialTickOverride.has_value()) {
                partial = *partialTickOverride;
            } else if (auto const sample = getEntityRenderSampleTime()) {
                partial = sample->partialTick();
            }
        }
        visuals::setReplayWorldTimeState(*mReplayTime, daylightRunning, partial);
    }
    visuals::setReplayWorldTimeOverride(mTimeOfDayOverride);
    visuals::setReplayWeatherOverride(mWeatherOverride);

    if (mReplayPlayer) {
        auto& dimension = mReplayPlayer->getDimension();
        if (dimension.mHasWeather && dimension.mWeather.get() != nullptr) {
            float targetRain      = mRecordedRainLevel;
            float targetLightning = mRecordedLightningLevel;
            switch (mWeatherOverride) {
            case visuals::ReplayWeatherMode::Clear:
                targetRain      = 0.0f;
                targetLightning = 0.0f;
                break;
            case visuals::ReplayWeatherMode::Overcast:
            case visuals::ReplayWeatherMode::Rain:
            case visuals::ReplayWeatherMode::Snow:
                targetRain      = 1.0f;
                targetLightning = 0.0f;
                break;
            case visuals::ReplayWeatherMode::Thunder:
                targetRain      = 1.0f;
                targetLightning = 1.0f;
                break;
            case visuals::ReplayWeatherMode::Recorded:
                break;
            }
            bool const modeChanged         = (mWeatherOverride != mLastAppliedWeatherMode);
            bool const recordedRainChanged = (mRecordedRainLevel != mLastAppliedRecordedRainLevel);
            mLastAppliedWeatherMode        = mWeatherOverride;
            auto& weather                  = *dimension.mWeather.get();
            weather.mRainLevel             = targetRain;
            weather.mOldRainLevel          = targetRain;
            weather.mTargetRainLevel       = targetRain;
            weather.mLightningLevel        = targetLightning;
            weather.mOldLightningLevel     = targetLightning;
            weather.mTargetLightningLevel  = targetLightning;
            if (mWeatherOverride == visuals::ReplayWeatherMode::Clear) {
                weather.mFogLevel             = 0.0f;
                mLastAppliedRecordedRainLevel = -1.0f;
            } else if (mWeatherOverride != visuals::ReplayWeatherMode::Recorded) {
                weather.mFogLevel             = 1.0f;
                mLastAppliedRecordedRainLevel = -1.0f;
            } else if (modeChanged || recordedRainChanged) {
                weather.mFogLevel             = mRecordedRainLevel;
                mLastAppliedRecordedRainLevel = mRecordedRainLevel;
                if (mRecordedRainLevel > 0.0f) mWeatherRendererNeedsPrime = true;
            }
        }
    }
}

void ReplaySession::primePausedWeatherRenderer() {
    if (!mActive || !mWorldReady || mPendingReplayDimension) return;
    bool const needsPrecipitation =
        mWeatherOverride == visuals::ReplayWeatherMode::Rain || mWeatherOverride == visuals::ReplayWeatherMode::Snow
        || mWeatherOverride == visuals::ReplayWeatherMode::Thunder
        || (mWeatherOverride == visuals::ReplayWeatherMode::Recorded && mRecordedRainLevel > 0.0f);
    if (!needsPrecipitation) {
        mWeatherRendererNeedsPrime = false;
        mLastPrimedWeatherPos.reset();
        return;
    }
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;
    auto* playerRenderer = renderer->mLevelRendererPlayer.get();
    if (!playerRenderer) return;
    auto const& rawCamPos = playerRenderer->mWorldSpaceCamera->mPosition.get();
    Vec3 const  camPos{rawCamPos.x, rawCamPos.y, rawCamPos.z};
    bool const  forcePrime = mWeatherRendererNeedsPrime || !mLastPrimedWeatherPos;
    bool const  movedFar   = mIsPaused && mLastPrimedWeatherPos && camPos.distanceToSqr(*mLastPrimedWeatherPos) > 64.0f;
    if (!forcePrime && !movedFar) return;
    playerRenderer->tickRain();
    if (forcePrime) playerRenderer->tickRain();
    mWeatherRendererNeedsPrime = false;
    mLastPrimedWeatherPos      = camPos;
}

void ReplaySession::onWorldReady() {
    if (!mInitialSnapshotApplied) {
        applyInitialSnapshot();
        mInitialSnapshotApplied = true;
        if (mReplayFailed) throw std::runtime_error("Unable to apply replay snapshot");
        return;
    }

    if (mChunkInjectionPending && !tryFinishChunkInjection()) {
        if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
        return;
    }
    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");

    mWorldReady = true;
    getLogger().info("Replay ready at tick {} ({})", mCurrentTick, mIsPaused ? "paused" : "playing");
}

void ReplaySession::applyInitialSnapshot() {
    if (mReaders.empty()) throw std::runtime_error("Replay contains no chunks");

    applySnapshot(*mReaders.front(), true, true);
}

void ReplaySession::applySnapshot(ReplayReader& reader, bool followRecordedPlayer, bool serverPlayerRelocated) {
    if (mChunkInjectionPending) throw std::runtime_error("Previous replay snapshot is still being applied");

    if (!refreshReplayPlayer()) throw std::runtime_error("Replay player is unavailable while applying snapshot");
    auto* replayPlayer = mReplayPlayer;

    if (mReaderIndex >= mSnapshotContexts.size()) {
        throw std::runtime_error("Replay snapshot context index is out of range");
    }
    auto const&        snapshotContext = mSnapshotContexts[mReaderIndex];
    PlaybackView const snapshotView{
        snapshotContext.x,
        snapshotContext.y,
        snapshotContext.z,
        snapshotContext.yaw,
        snapshotContext.pitch
    };
    auto const   targetDimension  = DimensionType{snapshotContext.dimensionId};
    bool const   changesDimension = replayPlayer->getDimensionId() != targetDimension;
    bool const   useSnapshotView  = followRecordedPlayer || changesDimension || mTeleportToSubjectPending;
    PlaybackView transitionView   = snapshotView;
    if (!useSnapshotView) {
        auto const& position = replayPlayer->getPosition();
        auto const& rotation = replayPlayer->getRotation();
        transitionView       = PlaybackView{position.x, position.y, position.z, rotation.y, rotation.x};
    }
    // Actor::teleport lands one eye height above the request. Snapshot and observer positions are already eye height.
    transitionView.y -= kServerEyeHeight;
    bool const relocateWithinDimension  = useSnapshotView && !serverPlayerRelocated;
    if (!ensureReplayDimension(targetDimension, transitionView, relocateWithinDimension)) {
        if (!mReplayFailed) {
            auto const generation = mDimensionTransitionRequest ? mDimensionTransitionRequest->generation : 0;
            mPendingSnapshotApply = PendingSnapshotApply{
                mReaderIndex,
                followRecordedPlayer || changesDimension,
                serverPlayerRelocated || useSnapshotView,
                generation
            };
        }
        return;
    }

    // The snapshot resends every column it covers, which supersedes chunks a seek still holds.
    clearSeekChunkDeferral();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mRecordedDoDaylightCycle = mInitialRecordedDoDaylightCycle;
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

    mSkipCurrentSnapshotConfigPackets = !mSnapshotConfigDirty && !mExportForceSnapshotOnSeek
                                     && mAppliedSnapshotConfigReaderIndex
                                     && *mAppliedSnapshotConfigReaderIndex == mReaderIndex;
    mChunkModChannels.clear();
    integration::ModDataRegistry::instance().resetReplayChannels();
    reader.handleSnapshot(*this);
    mSkipCurrentSnapshotConfigPackets = false;
    reader.resetToStart();
    if (mReplayFailed) {
        mAppliedSnapshotConfigReaderIndex.reset();
        mSnapshotConfigDirty   = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    mAppliedSnapshotConfigReaderIndex = mReaderIndex;
    mSnapshotConfigDirty              = false;
    if (!mPendingSnapshotLocalPlayer) {
        getLogger().error("Replay snapshot {} is missing its CreateLocalPlayer action", mReaderIndex);
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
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

    PlaybackView view;
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive && mExportCameraViewpoint) {
        auto const& position = *mExportCameraViewpoint;
        view                 = PlaybackView{position.x, position.y, position.z, position.yaw, position.pitch};
        replayPlayer->moveTo(Vec3{view.x, view.y, view.z}, Vec2{view.pitch, view.yaw});
    } else if (useSnapshotView) {
        view = snapshotView;
        replayPlayer->moveTo(Vec3{view.x, view.y, view.z}, Vec2{view.pitch, view.yaw});
    } else {
        auto const& position = replayPlayer->getPosition();
        auto const& rotation = replayPlayer->getRotation();
        view                 = PlaybackView{position.x, position.y, position.z, rotation.y, rotation.x};
    }
    mChunkInjectionStartedAt = std::chrono::steady_clock::now();
    if (!prepareChunkInjectionPlan(view)) {
        mReplayFailed          = true;
        mApplyingChunkSnapshot = false;
        return;
    }
    mChunkPlanPreparationMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - mChunkInjectionStartedAt).count();
    getLogger().debug(
        "Prepared replay snapshot {} around ({:.3f}, {:.3f}, {:.3f}) before chunk injection (centerSource={})",
        mReaderIndex,
        view.x,
        view.y,
        view.z,
        followRecordedPlayer ? "recorded-player"
                             : (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive && mExportCameraViewpoint
                                    ? "export-camera"
                                    : "operator-player")
    );

    mChunkInjectionPending = true;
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

bool ReplaySession::ensureReplayDimension(
    DimensionType       target,
    PlaybackView const& view,
    bool                relocateWithinDimension
) {
    if (!mReplayPlayer) return false;
    if (mPendingReplayDimension) {
        if (*mPendingReplayDimension == target) return false;
        getLogger().info(
            "Superseding pending replay dimension transition to {} with new target {}",
            game::compat::dimensionIdValue(*mPendingReplayDimension),
            game::compat::dimensionIdValue(target)
        );
        mDimensionTransitionGeneration.fetch_add(1, std::memory_order_acq_rel);
        if (mDimensionTransitionRequest) {
            mDimensionTransitionRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
            mDimensionTransitionRequest.reset();
        }
        mPendingReplayDimension.reset();
        mDimensionTransitionPending.store(false, std::memory_order_release);
        mDimensionTransitionSettledUpdates = 0;
        mDimensionTransitionStartedAt      = {};
    }
    bool const changesDimension = mReplayPlayer->getDimensionId() != target;
    if (!changesDimension && !relocateWithinDimension) {
        mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
        return true;
    }
    if (changesDimension && mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        mExportCameraViewpoint.reset();
    }

    auto       request         = std::make_shared<DimensionTransitionRequest>();
    auto       playerUuid      = mReplayPlayer->getUuid();
    auto       replayLevelId   = mReplayLevelId;
    auto       sourceDimension = mReplayPlayer->getDimensionId();
    auto       position        = Vec3{view.x, view.y, view.z};
    auto       rotation        = Vec2{view.pitch, view.yaw};
    auto const generation      = mDimensionTransitionGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
    request->generation        = generation;
    auto* generationCounter    = &mDimensionTransitionGeneration;
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    mObserverPreviewInRange = false;

    if (!clearRecordedEntities()) {
        getLogger().error(
            "Unable to clear recorded entities before leaving replay dimension {}",
            game::compat::dimensionIdValue(sourceDimension)
        );
        mReplayFailed = true;
        return false;
    }

    // Stop applying source-dimension protection before destination packets can arrive.
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mReplayDimension.store(nullptr, std::memory_order_release);

    mPendingReplayDimension            = target;
    mDimensionTransitionPending.store(true, std::memory_order_release);
    mDimensionTransitionRequest        = request;
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = std::chrono::steady_clock::now();
    getLogger().debug(
        "Replay dimension transition generation {} started at tick {} from dimension {} to {}",
        generation,
        mCurrentTick,
        game::compat::dimensionIdValue(sourceDimension),
        game::compat::dimensionIdValue(target)
    );
    std::string targetName;
    if (auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire)) {
        if (auto const it = profile->names.find(game::compat::dimensionIdValue(target)); it != profile->names.end()) {
            targetName = it->second;
        }
    }

    ll::thread::ServerThreadExecutor::getDefault().execute([request,
                                                            generation,
                                                            generationCounter,
                                                            playerUuid,
                                                            replayLevelId = std::move(replayLevelId),
                                                            position,
                                                            rotation,
                                                            target,
                                                            targetName = std::move(targetName)] {
        if (generationCounter->load(std::memory_order_acquire) != generation) return;
        auto expected = DimensionTransitionStatus::Pending;
        if (!request->status.compare_exchange_strong(
                expected,
                DimensionTransitionStatus::Dispatching,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            )) {
            return;
        }

        auto fail = [&request] {
            auto expectedStatus = DimensionTransitionStatus::Dispatching;
            request->status.compare_exchange_strong(
                expectedStatus,
                DimensionTransitionStatus::Failed,
                std::memory_order_acq_rel,
                std::memory_order_acquire
            );
        };

        try {
            if (generationCounter->load(std::memory_order_acquire) != generation) return;
            auto level = playback::game::serverLevel();
            if (!level || level->getLevelId() != replayLevelId) {
                getLogger().error("Unable to change replay dimension: replay server level is unavailable");
                fail();
                return;
            }

            auto targetDimension = level->getOrCreateDimension(target).lock();
            // Custom dimension ids are absent from VanillaDimensions, so resolve them by name instead.
            if (!targetDimension && !targetName.empty()) {
                targetDimension = level->getDimensionManager().getOrCreateDimension(targetName).lock();
            }
            auto* player = level->getPlayer(playerUuid);
            if (!targetDimension || !player) {
                getLogger().error(
                    "Unable to change replay dimension to {}: target dimension or server player is unavailable",
                    game::compat::dimensionIdValue(target)
                );
                fail();
                return;
            }

            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }

            // Revisited dimensions need a fresh native LevelChunk publication.
            auto const& chunkPublisher = player->mChunkPublisherView.get();
            if (chunkPublisher) chunkPublisher->clearRegion();
            player->teleport(position, target, rotation);
            if (generationCounter->load(std::memory_order_acquire) != generation) {
                fail();
                return;
            }
            auto expectedStatus = DimensionTransitionStatus::Dispatching;
            if (!request->status.compare_exchange_strong(
                    expectedStatus,
                    DimensionTransitionStatus::Succeeded,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                return;
            }
        } catch (std::exception const& e) {
            getLogger().error("Unable to change replay dimension to {}: {}", game::compat::dimensionIdValue(target), e.what());
            fail();
        } catch (...) {
            getLogger().error("Unable to change replay dimension to {}", game::compat::dimensionIdValue(target));
            fail();
        }
    });
    return false;
}

void ReplaySession::processPendingDimensionTransition() {
    if (!mPendingReplayDimension) return;
    if (!mDimensionTransitionRequest) {
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition lost its server request");
    }

    auto const status = mDimensionTransitionRequest->status.load(std::memory_order_acquire);
    if (status == DimensionTransitionStatus::Failed || status == DimensionTransitionStatus::Cancelled) {
        mReplayFailed = true;
        throw std::runtime_error("Replay server dimension transition failed");
    }

    auto const elapsed          = std::chrono::steady_clock::now() - mDimensionTransitionStartedAt;
    bool const playerAvailable  = refreshReplayPlayer();
    bool const dimensionMatches = playerAvailable && mReplayPlayer->getDimensionId() == *mPendingReplayDimension;
    auto const waitComponent =
        playerAvailable ? mReplayPlayer->getEntityContext().tryGetComponent<LocalPlayerDimensionWaitComponent>()
                        : nullptr;
    bool const waitingForAcknowledgment =
        waitComponent && waitComponent->mWaitingForServerDimensionChangeAcknowledgment;
    auto const client               = playback::game::clientInstance();
    bool const loadingScreenVisible = client
                                   && (client->isShowingLoadingScreen() || client->isShowingProgressScreen()
                                       || client->isShowingWorldProgressScreen());
    bool const readyToRender = client && client->isReadyToRender();

    if (elapsed >= DIMENSION_TRANSITION_TIMEOUT) {
        getLogger().error(
            "Replay dimension transition generation {} to {} timed out after {} ms with request status {}; "
            "playerAvailable={}, currentDimension={}, dimensionMatches={}, waitingForAck={}, loadingScreen={}, "
            "readyToRender={}",
            mDimensionTransitionRequest->generation,
            game::compat::dimensionIdValue(*mPendingReplayDimension),
            std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count(),
            static_cast<int>(status),
            playerAvailable,
            playerAvailable ? game::compat::dimensionIdValue(mReplayPlayer->getDimensionId()) : 0,
            dimensionMatches,
            waitingForAcknowledgment,
            loadingScreenVisible,
            readyToRender
        );
        mReplayFailed = true;
        throw std::runtime_error("Replay dimension transition timed out");
    }

    if (!playerAvailable) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (status == DimensionTransitionStatus::Succeeded && dimensionMatches && waitingForAcknowledgment
        && elapsed >= DIMENSION_ACK_FALLBACK_DELAY) {
        if (client) {
            bool expected = false;
            if (mDimensionTransitionRequest->acknowledgmentFallbackQueued
                    .compare_exchange_strong(expected, true, std::memory_order_acq_rel, std::memory_order_acquire)) {
                PlayerActionPacket acknowledgment{};
                acknowledgment.mAction    = PlayerActionType::ChangeDimensionAck;
                acknowledgment.mRuntimeId = mReplayPlayer->getRuntimeID();
                client->getPacketSender().sendToServer(acknowledgment);
                getLogger().debug(
                    "Sent replay dimension acknowledgment fallback from the client for generation {}",
                    mDimensionTransitionRequest->generation
                );
            }
        }
    }

    bool const acknowledgmentGraceComplete =
        !waitingForAcknowledgment
        || mDimensionTransitionRequest->acknowledgmentFallbackQueued.load(std::memory_order_acquire);
    if (status != DimensionTransitionStatus::Succeeded || !dimensionMatches || !acknowledgmentGraceComplete) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (waitingForAcknowledgment && mDimensionTransitionSettledUpdates == 0) {
        getLogger().warn(
            "Replay dimension transition generation {} reached dimension {} but its client acknowledgment remains "
            "pending; continuing after the fallback grace period",
            mDimensionTransitionRequest->generation,
            game::compat::dimensionIdValue(*mPendingReplayDimension)
        );
    }

    if (!client) {
        mDimensionTransitionSettledUpdates = 0;
        return;
    }

    if (loadingScreenVisible && mDimensionTransitionSettledUpdates == 0) {
        getLogger().debug(
            "Replay dimension transition generation {} reached dimension {} behind the loading screen "
            "(readyToRender={})",
            mDimensionTransitionRequest->generation,
            game::compat::dimensionIdValue(*mPendingReplayDimension),
            readyToRender
        );
    }

    if (++mDimensionTransitionSettledUpdates >= DIMENSION_TRANSITION_SETTLE_UPDATES) {
        completeReplayDimensionTransition();
    }
}

void ReplaySession::completeReplayDimensionTransition() {
    if (!refreshReplayPlayer()) return;
    auto const completedGeneration = mDimensionTransitionRequest->generation;
    auto const elapsed             = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - mDimensionTransitionStartedAt
    );
    getLogger().debug(
        "Replay dimension transition generation {} completed at tick {} in dimension {} after {} ms",
        completedGeneration,
        mCurrentTick,
        game::compat::dimensionIdValue(mReplayPlayer->getDimensionId()),
        elapsed.count()
    );
    mReplayDimension.store(&mReplayPlayer->getDimension(), std::memory_order_release);
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mDimensionTransitionRequest.reset();
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = {};
    mCompletedDimensionGeneration      = completedGeneration;
    resetDimensionScopedReplayState();
    mDimensionEntryChunks    = true;
    mChunkIsolationDimension = mReplayPlayer->getDimensionId();
    // The observer keeps its old coordinates in the new dimension; bring it to the recorded player once that is known.
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) mTeleportToSubjectPending = true;
}

void ReplaySession::resetDimensionScopedReplayState() {
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mChunkInjectionPending            = false;
    mChunkInjectionPlanPrepared       = false;
    mApplyingChunkSnapshot            = false;
    mCenterChunksReady                = false;
    mSnapshotGamePacketPhase          = SnapshotGamePacketPhase::StreamingChunks;
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mRemainingSubChunkPacketsByColumn.clear();
    mPendingSnapshotLocalPlayer.reset();
    mSnapshotChunks.clear();
    mApplyingSnapshotChunks.clear();
    mChunkIsolationDimension.reset();
    mAppliedSnapshotColumns.clear();
    mPendingSnapshotColumns.clear();
    mDirtySnapshotColumns.clear();
    mReusableSnapshotColumns.clear();
    mDirectSnapshotColumns.clear();
    mDirectSubChunkColumns.clear();
    mDirectLevelChunkIndices.clear();
    mCenterChunkPositions.clear();
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(false);
    mRecordedLocalPlayerId.reset();
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
}

bool ReplaySession::refreshReplayPlayer() {
    auto  client = playback::game::clientInstance();
    auto* player = client ? client->getLocalPlayer() : nullptr;
    if (!player || !isReplayLevel(player->getLevel())) {
        // Stale on failure: callers must not act on a player object the engine may have already destroyed.
        mReplayPlayer = nullptr;
        return false;
    }

    mReplayPlayer = player;
    if (mPendingReplayDimension && player->getDimensionId() != *mPendingReplayDimension) {
        mReplayDimension.store(nullptr, std::memory_order_release);
    } else {
        mReplayDimension.store(&player->getDimension(), std::memory_order_release);
    }
    return true;
}

bool ReplaySession::clearRecordedEntities() {
    visuals::setReplaySubject(std::nullopt);
    clearReplayPlayers(false);
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mRecordedPlayerIds.clear();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    if (mRecordedEntityIds.empty()) return true;
    if (!mNetworkHandler) return false;

    auto ids = std::move(mRecordedEntityIds);
    mRecordedEntityIds.clear();
    mHeldItemUse.clear();
    for (auto const& id : ids) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveActor);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveActorPacket&>(*packet).mEntityId = id;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

bool ReplaySession::clearReplayObjectives() {
    if (mReplayObjectiveNames.empty()) return true;
    if (!mNetworkHandler) return false;

    auto objectiveNames = std::move(mReplayObjectiveNames);
    mReplayObjectiveNames.clear();
    for (auto& objectiveName : objectiveNames) {
        auto packet = MinecraftPackets::createPacket(MinecraftPacketIds::RemoveObjective);
        if (!packet || !packet->mHandler) return false;
        static_cast<RemoveObjectivePacket&>(*packet).mObjectiveName = objectiveName;

        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }
    return true;
}

bool ReplaySession::isReplayLevel(Level const& level) {
    auto const& session = getInstance();
    return (session.mActive || session.mCleanupState != CleanupState::None) && !session.mReplayLevelId.empty()
        && level.getLevelId() == session.mReplayLevelId;
}

bool ReplaySession::isReplayWorldLevelId(std::string_view levelId) const {
    auto const profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    return profile && levelId == profile->levelId;
}

void ReplaySession::allowServerSubTicks(int count) noexcept {
    if (count <= 0) return;
    int current = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (current < count
           && !mAllowedServerSubTicks
                   .compare_exchange_weak(current, count, std::memory_order_acq_rel, std::memory_order_acquire)) {}
}

bool ReplaySession::shouldSuppressServerSubTick(Level& level) noexcept {
    if (!isIsolatingReplayWorld() || !hasJoinedReplayWorld() || isDimensionTransitionPending()
        || isReplayWorldCleanupPending() || !isReplayWorldLevelId(level.getLevelId())) {
        return false;
    }

    int allowed = mAllowedServerSubTicks.load(std::memory_order_acquire);
    while (allowed > 0) {
        if (mAllowedServerSubTicks
                .compare_exchange_weak(allowed, allowed - 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return false;
        }
    }
    return true;
}

void ReplaySession::configureReplayDimension(DimensionArguments& arguments) const {
    auto profile = mReplayDimensionProfile.load(std::memory_order_acquire);
    if (!profile || arguments.mDerived->mLevel.getLevelId() != profile->levelId) return;

    auto const dimensionId = game::compat::dimensionIdValue(*arguments.mDimId);
    if (auto const name = profile->names.find(dimensionId); name != profile->names.end()) {
        arguments.mName = name->second;
    }

    auto const range = profile->heightRanges.find(dimensionId);
    if (range == profile->heightRanges.end()) return;

    arguments.mHeightRange->mMin = static_cast<short>(range->second.minimum);
    arguments.mHeightRange->mMax = static_cast<short>(range->second.maximum);
}

void ReplaySession::setMinecraftScreenModel(std::shared_ptr<MinecraftScreenModel> const& screenModel) {
    mScreenModel = screenModel;
}

void ReplaySession::onLevelJoined(Player& player) {
    if (!mActive) return;
    if (!isReplayLevel(player.getLevel())) {
        getLogger().error(
            "The replay world did not open; replay cancelled (joinedLevelId={}, expectedLevelId={})",
            player.getLevel().getLevelId(),
            mReplayLevelId
        );
        mPendingRestoreTickAfterReload.reset();
        stop();
        return;
    }

    allowServerSubTicks(4);
    mReplayWorldJoined.store(true, std::memory_order_release);
    mReplayPlayer      = &player;
    if (!refreshReplayPlayer()) {
        getLogger().error("Replay player is unavailable immediately after joining the replay world");
    }

    auto& level = player.getLevel();
    lockReplayWorldRules(level.getGameRules());
    level.getLevelData().setDaylightCycle(DaylightCycle::LockTime);
    visuals::setReplayWorldEnvActive(true);
    enforceReplayWorldTime();

    if (mPendingRestoreTickAfterReload) {
        int const restoreTick = *mPendingRestoreTickAfterReload;
        mPendingRestoreTickAfterReload.reset();
        requestSeek(restoreTick);
    }
}

void ReplaySession::onLevelStartJoin() {
    mScreenModel.reset();
    if (mActive && mReplayWorldJoined) {
        stop();
        return;
    } else if (!mActive && mPendingReload) {
        getLogger().info("Cancelling pending replay reload because another world join started");
        clearPendingReloadState();
    }
    clearNetworkContext();
}

void ReplaySession::onLevelExit() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    if (mReplayLevelId.empty()) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive || !mReplayWorldJoined) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mReplayWorldJoined = false;
    mCleanupWaitTicks  = 0;
}

void ReplaySession::onLevelJoinCancelled() {
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    mPendingRestoreTickAfterReload.reset();
    if (mReplayLevelId.empty() || mReplayWorldJoined) return;
    if (mCleanupState == CleanupState::None) {
        if (!mActive) return;
        mCleanupState = CleanupState::ReadyToDelete;
    } else if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState = CleanupState::ReadyToDelete;
    } else {
        return;
    }

    clearReplayData();
    mCleanupWaitTicks = 0;
}

bool ReplaySession::tryStartPendingReload(ClientInstance& client) {
    if (!mPendingReload || mActive || !mReplayLevelId.empty()) {
        return false;
    }

    auto const now = std::chrono::steady_clock::now();
    bool const showingBlockingScreen =
        client.isShowingLoadingScreen() || client.isShowingProgressScreen() || client.isShowingWorldProgressScreen();
    if (showingBlockingScreen) {
        mPendingReload->readySince.reset();
    } else if (!mPendingReload->readySince) {
        mPendingReload->readySince = now;
    }

    auto const   sceneStackHolder = client.getCurrentSceneStack();
    ISceneStack* sceneStack       = sceneStackHolder.get();
    auto const   topScene         = client.getTopSceneType();
    bool const   onStartMenu =
        (static_cast<uint32_t>(topScene) & static_cast<uint32_t>(ui::SceneType::StartMenuScene)) != 0;
    bool const startMenuOnStack  = sceneStack && sceneStack->isOnSceneStack(ui::SceneType::StartMenuScene);
    int const  scheduledPopCount = sceneStack ? sceneStack->getScheduledPopCount() : 0;
    bool const popRateLimited =
        mPendingReload->lastPopAt
        && ((now - *mPendingReload->lastPopAt)
            < std::chrono::milliseconds(playback::core::replay::kPendingReloadPopCooldownMs));
    int64_t const elapsedMs =
        (!showingBlockingScreen && mPendingReload->readySince)
            ? std::chrono::duration_cast<std::chrono::milliseconds>(now - *mPendingReload->readySince).count()
            : 0;

    playback::core::replay::PendingReloadInputs const inputs{
        .showingBlockingScreen = showingBlockingScreen,
        .onStartMenu           = onStartMenu,
        .startMenuOnStack      = startMenuOnStack,
        .scheduledPopCount     = scheduledPopCount,
        .screenModelReady      = !mScreenModel.expired(),
        .popRateLimited        = popRateLimited,
        .elapsedMs             = elapsedMs,
    };

    switch (playback::core::replay::evaluatePendingReload(inputs)) {
    case playback::core::replay::PendingReloadAction::PopToStartMenu:
        mPendingReload->lastPopAt = now;
        getLogger().info(
            "Returning to start menu to complete replay reload (topScene=0x{:x})",
            static_cast<uint32_t>(topScene)
        );
        sceneStack->popScreensBackTo(ui::SceneType::StartMenuScene);
        return false;
    case playback::core::replay::PendingReloadAction::StartReplay: {
        auto reloadPath = std::move(mPendingReload->replayPath);
        mPendingReload.reset();
        if (!start(std::move(reloadPath))) {
            mPendingRestoreTickAfterReload.reset();
        }
        return true;
    }
    case playback::core::replay::PendingReloadAction::AbortTimeout:
        getLogger().error(
            "Aborting pending replay reload after timeout (topScene=0x{:x}, startMenuOnStack={}, "
            "screenModelExpired={})",
            static_cast<uint32_t>(topScene),
            startMenuOnStack,
            mScreenModel.expired()
        );
        clearPendingReloadState();
        return false;
    case playback::core::replay::PendingReloadAction::Wait:
        return false;
    }
    return false;
}

void ReplaySession::tryFinalizeWorldCleanup() {
    auto client = playback::game::clientInstance();
    if (!client || !client->isLeaveGameDone() || client->hasLevel() || client->isWorldActive()) return;

    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) return;

    auto& cache          = game.getLevelListCache();
    auto  basePathBuffer = cache.getBasePath();
    auto  worldsPath     = std::filesystem::path(basePathBuffer.get());

    if (mCleanupState == CleanupState::None) {
        if (tryStartPendingReload(*client) || hasPendingReload()) return;
        if (mActive || !mReplayLevelId.empty() || mOrphanReplayWorldsScanned) return;

        std::error_code ec;
        auto            entries = std::filesystem::directory_iterator(worldsPath, ec);
        if (ec) {
            if (mCleanupWaitTicks++ == 0) {
                getLogger().error("Unable to scan for orphaned replay worlds: {}", ec.message());
            }
            return;
        }

        for (auto const& entry : entries) {
            if (!entry.is_directory(ec)) {
                if (ec) break;
                continue;
            }

            auto levelId = entry.path().filename().string();
            if (!isValidReplayLevelId(levelId)) continue;

            getLogger().debug("Found orphaned replay world {}; scheduling removal", levelId);
            mReplayLevelId    = std::move(levelId);
            mCleanupState     = CleanupState::ReadyToDelete;
            mCleanupWaitTicks = 0;
            break;
        }
        if (ec) {
            getLogger().error("Unable to finish scanning for orphaned replay worlds: {}", ec.message());
            return;
        }
        if (mCleanupState == CleanupState::None) {
            mOrphanReplayWorldsScanned = true;
            mCleanupWaitTicks          = 0;
            return;
        }
    }

    if (mCleanupState == CleanupState::WaitingForExit) {
        mCleanupState      = CleanupState::ReadyToDelete;
        mReplayWorldJoined = false;
        mCleanupWaitTicks  = 0;
    }

    if (!isValidReplayLevelId(mReplayLevelId)) {
        if (mCleanupWaitTicks++ == 0) {
            getLogger().error("Refusing to remove invalid replay world id {}", mReplayLevelId);
        }
        return;
    }

    auto worldPath = worldsPath / mReplayLevelId;

    std::error_code ec;
    bool            worldFilesExist = std::filesystem::exists(worldPath, ec);
    if (ec) {
        if (mCleanupWaitTicks++ == 0) {
            getLogger().error("Unable to inspect replay world {}: {}", mReplayLevelId, ec.message());
        }
        return;
    }

    bool levelIsCached = cache.hasLevelWithId(mReplayLevelId);
    if (!levelIsCached && !worldFilesExist) {
        getLogger().debug("Removed replay world {}", mReplayLevelId);
        finishWorldCleanup();
        (void)tryStartPendingReload(*client);
        return;
    }

    if (mCleanupState == CleanupState::ReadyToDelete) {
        getLogger().debug("Removing replay world {}", mReplayLevelId);
        mCleanupState     = CleanupState::DeleteIssued;
        mCleanupWaitTicks = 0;
        try {
            cache.deleteLevel(mReplayLevelId);
        } catch (std::exception const& e) {
            getLogger().error("Unable to remove replay world {}: {}", mReplayLevelId, e.what());
        } catch (...) {
            getLogger().error("Unable to remove replay world {}", mReplayLevelId);
        }
        return;
    }

    ++mCleanupWaitTicks;
    if (mCleanupWaitTicks == REPLAY_WORLD_DELETE_TIMEOUT_TICKS) {
        getLogger().error("Replay world {} still exists after deletion was requested", mReplayLevelId);
    }
}

void ReplaySession::captureNetworkContext(LegacyClientNetworkHandler& handler) {
    if (mNetworkHandler == &handler) return;

    mNetworkHandler = &handler;
}

void ReplaySession::clearNetworkContext() { mNetworkHandler = nullptr; }

} // namespace playback::replay
