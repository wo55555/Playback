#include "ReplaySessionInternal.h"

#include "playback/action/Action.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/input/EditorInput.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/game/Services.h"
#include "playback/integration/CompatClock.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/FreezeTimelineEvaluator.h"
#include "playback/packet/PacketLifecycle.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayAttachableHooks.h"
#include "playback/visuals/ReplayContainerKeepOpenHook.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayFirstPersonHandHooks.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplaySubjectHideHooks.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/game/IMinecraftGame.h"
#include "mc/client/gui/screens/models/MinecraftScreenModel.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/client/renderer/game/LevelRendererPlayer.h"
#include "mc/deps/core/utility/ReadOnlyBinaryStream.h"
#include "mc/deps/ecs/strict/StrictEntityContext.h"
#include "mc/deps/nbt/CompoundTag.h"
#include "mc/entity/components/ActorHeadRotationComponent.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/ItemInUseTicksDuringMovementComponent.h"
#include "mc/entity/components/MobBodyRotationComponent.h"
#include "mc/network/IPacketHandlerDispatcher.h"
#include "mc/network/MinecraftPackets.h"
#include "mc/network/packet/ItemData.h"
#include "mc/network/packet/ItemRegistryPacket.h"
#include "mc/network/packet/MoveActorAbsolutePacket.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/level/Level.h"
#include "mc/world/level/LevelSettings.h"
#include "mc/world/level/Weather.h"
#if __has_include("mc/world/level/block/definition/ServerBlockProperty.h")
#include "mc/world/level/block/definition/ServerBlockProperty.h"
#endif
#include "mc/world/level/dimension/Dimension.h"
#include "mc/world/level/storage/GameRuleId.h"
#include "mc/world/level/storage/GameRules.h"

#include "snappy.h"
#include "uuid.h"
#include "zip.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace playback::replay {
using namespace playback::action;
using namespace playback::packet;
using namespace playback::record;
using namespace detail;

namespace detail {

std::unordered_map<int64_t, int>                      gReplayHandBobTick;
std::unordered_map<int64_t, ReplayWalkAnimationState> gReplayWalkAnimState;

std::unordered_map<uint64_t, ReplayHotbar> gReplayHotbars;

std::optional<visuals::EntityRenderKey> replayEntityRenderKey(Level const& level, ActorUniqueID id) {
    auto const context = level.fetchStrictEntity(id, false);
    auto const entity  = *context.mEntity;
    if (entity.isNull()) return std::nullopt;
    return visuals::EntityRenderKey{context.mRegistryId, entity.mRawId};
}

visuals::EntityRenderPose replayRenderPose(Actor const& actor) {
    auto const& context  = actor.getEntityContext();
    auto const  rotation = actor.getRotation();

    float headYaw = rotation.y;
    if (auto const headRotation = context.tryGetComponent<ActorHeadRotationComponent>()) {
        headYaw = headRotation->mYHeadRot;
    }

    float bodyYaw = rotation.y;
    if (auto const bodyRotation = context.tryGetComponent<MobBodyRotationComponent>()) {
        bodyYaw = bodyRotation->mYBodyRot;
    }

    return {replayRenderPosition(actor.getPosition()), rotation.x, rotation.y, headYaw, bodyYaw};
}

std::vector<visuals::EntityRenderTarget> collectEntityRenderTargets(
    Level&                                                             level,
    std::unordered_map<ActorUniqueID, visuals::EntityRenderKey> const& renderKeys
) {
    std::vector<visuals::EntityRenderTarget> targets;
    targets.reserve(renderKeys.size());
    for (auto const& [id, key] : renderKeys) {
        targets.push_back({key, level.fetchEntity(id, false)});
    }
    return targets;
}

} // namespace detail

namespace {

// Every client tick a seek spills into is one more frame of visible catch-up, so land it in as few as possible.
constexpr auto SeekCatchUpBudget = std::chrono::milliseconds(2000);
// An interactive seek leaves the rest of each client tick to the editor, so it lands over a few frames instead of one.
constexpr auto SeekFrameBudget = std::chrono::milliseconds(100);

// A seek keeps only the particle events from this many ticks before its landing, and ticks the level once per replay
// tick across them. Emitters such as lingering clouds are spawned by actor ticks and live about 27 ticks.
constexpr int SeekParticleWindowTicks = 40;

// Items flagged to tick during movement (trident) are skipped by the normal use-duration system, and a replayed
// player has no move request to drive the movement one.
void tickReplayItemUse(Actor& actor) {
    auto& context = actor.getEntityContext();
    if (!context.hasComponent<ItemInUseTicksDuringMovementComponent>()) return;
    if (auto inUse = context.tryGetComponent<ItemInUseComponent>()) {
        int& remaining = inUse->mDuration;
        if (remaining > 1) --remaining;
    }
}

std::string createReplayLevelId() {
    static std::random_device randomDevice;
    static std::mt19937       generator(randomDevice());

    auto id = uuids::uuid_random_generator(generator)();
    return std::string(ReplayLevelIdPrefix) + uuids::to_string(id);
}

bool appendChunkCache(std::string const& compressed, std::vector<std::string>& packets) {
    std::string data;
    if (!snappy::Uncompress(compressed.data(), compressed.size(), &data)) return false;

    ReadOnlyBinaryStream stream(data, false);
    while (stream.mReadPointer < data.size()) {
        if (data.size() - stream.mReadPointer < sizeof(uint32_t)) return false;

        uint32_t size = stream.getUnsignedInt().value();
        if (size > data.size() - stream.mReadPointer) return false;

        packets.emplace_back(data.data() + stream.mReadPointer, size);
        stream.mReadPointer += size;
    }
    return true;
}

// A seek replays every particle event it crosses, so they would all pile up on the landing frame.
void clearReplayParticles() {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;

    auto particleEngine = renderer->mParticleEngine.get();
    if (particleEngine) particleEngine->clear();
    if (auto systems = renderer->mParticleSystemEngine.get()) systems->clear();
    // The legacy engine caches one emitter per particle type and only respawns unset ones, so drop the now stale cache.
    if (particleEngine) {
        [](auto& p) {
            if constexpr (requires { p.onDimensionChanged(); }) {
                p.onDimensionChanged();
            }
        }(*particleEngine);
    }
}

// The forced level ticks of a seek never tick the particle systems, which age by wall-clock time between their own
// ticks, so backdate that clock by one replay tick and tick them here.
void ageReplayParticles() {
    auto client = playback::game::clientInstance();
    if (!client) return;
    auto* renderer = client->getLevelRenderer();
    if (!renderer) return;
    auto systems = renderer->mParticleSystemEngine.get();
    if (!systems) return;

    systems->mLastTickTime      = std::chrono::steady_clock::now() - std::chrono::milliseconds(50);
    systems->mLastTickTimeValid = true;
    systems->tick(1.0f, false);
}

} // namespace

ReplaySession::ReplaySession() { action::registerBuiltinReplayActions(mActionRegistry); }

ReplaySession::~ReplaySession() = default;

bool ReplaySession::start(std::filesystem::path filePath) {
    if (mActive || mCleanupState != CleanupState::None || !mReplayLevelId.empty()) {
        getLogger().error("Unable to start replay while another replay world is active or being removed");
        return false;
    }
    auto client = playback::game::clientInstance();
    if (!client || playback::game::clientLevel() || client->hasLevel() || client->isWorldActive()
        || !client->isLeaveGameDone()) {
        getLogger().error("Replay can only be started from the main menu");
        return false;
    }
    auto& game = client->getMinecraftGame_DEPRECATED();
    if (game.isInServer() || game.getServerInstance()) {
        getLogger().error("Replay cannot start until the current world server has completely stopped");
        return false;
    }

    auto screenModel = mScreenModel.lock();
    if (!screenModel) {
        getLogger().error("Unable to start replay because the main menu is not ready");
        return false;
    }

    forceFirstPersonCamera();
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    mScreenPreviewTicks = 0;
    mLastScreenSkipTick = -1;
    mLastScreenSkipAction.clear();
    // Installed once per replay (inert until the subject is hidden) so toggling follow never hooks anything.
    visuals::hookReplaySubjectHide(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayAttachables(true, visuals::SubjectHideReason::Session);
    visuals::hookReplayFirstPersonHands(true, visuals::SubjectHideReason::Session);
    visuals::installReplayHudHooks();

    try {
        if (!init(std::move(filePath))) {
            stop();
            return false;
        }
        if (mSnapshotContexts.empty()) throw std::runtime_error("Replay contains no snapshot contexts");
        auto const configurationPackets = mReaders.front()->readConfigurationPackets();
        if (!prepareReplayResourcePacks(configurationPackets)) {
            throw std::runtime_error("Unable to prepare the recorded resource-pack configuration");
        }
        prepareRecordedBlockRegistry(configurationPackets);
        prepareRecordedItemRegistry(configurationPackets);
        auto const& context = mSnapshotContexts.front();

        mStartGameDaylightLocked        = false;
        mInitialRecordedDoDaylightCycle = true;
        mRecordedDoDaylightCycle        = true;
        mRecordedDoWeatherCycle         = true;
        mRecordedRainLevel              = 0.0f;
        mRecordedLightningLevel         = 0.0f;
        if (mReplayStartGame) {
            auto const&         recordedSettings = *mReplayStartGame->mSettings;
            DaylightCycle const recordedCycle    = recordedSettings.mDaylightCycle;
            mStartGameDaylightLocked =
                recordedCycle == DaylightCycle::AlwaysDay || recordedCycle == DaylightCycle::LockTime;
            if (mStartGameDaylightLocked) {
                mInitialRecordedDoDaylightCycle = false;
            } else {
                mInitialRecordedDoDaylightCycle = recordedSettings.mGameRules->getBool(
                    GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoDaylightCycle)},
                    true
                );
            }
            mRecordedDoDaylightCycle = mInitialRecordedDoDaylightCycle;
            mRecordedDoWeatherCycle  = recordedSettings.mGameRules->getBool(
                GameRuleId{static_cast<int>(GameRules::GameRulesIndex::DoWeatherCycle)},
                true
            );
            mRecordedRainLevel      = recordedSettings.mRainLevel;
            mRecordedLightningLevel = recordedSettings.mLightningLevel;
        }

        LevelSettings settings;
        settings.mGameType                  = GameType::Spectator;
        settings.mForceGameType             = true;
        settings.mGenerator                 = GeneratorType::Void;
        settings.mImmutableWorld            = true;
        settings.mMultiplayerGameIntent     = false;
        settings.mLANBroadcastIntent        = false;
        settings.mDisablePlayerInteractions = true;
        settings.mDefaultSpawn              = BlockPos(Vec3{context.x, context.y, context.z});
        settings.mDaylightCycle             = DaylightCycle::LockTime;
        lockReplayWorldRules(*settings.mGameRules);
        if (mReplayStartGame) settings.mSeed = mReplayStartGame->mSettings->mSeed;

        mReplayLevelId            = createReplayLevelId();
        auto dimensionProfile     = std::make_shared<ReplayDimensionProfile>();
        dimensionProfile->levelId = mReplayLevelId;
        for (auto const& snapshot : mSnapshotContexts) {
            auto const minimum = snapshot.dimensionMinHeight;
            auto const maximum = snapshot.dimensionMaxHeight;
            if (!isValidRecordedHeightRange(minimum, maximum)) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has invalid recorded height range [{}, {})",
                        snapshot.dimensionId,
                        minimum,
                        maximum
                    )
                );
            }

            if (!snapshot.dimensionName.empty()) {
                dimensionProfile->names.insert_or_assign(snapshot.dimensionId, snapshot.dimensionName);
            }

            RecordedDimensionHeightRange const range{minimum, maximum};
            auto const [it, inserted] = dimensionProfile->heightRanges.emplace(snapshot.dimensionId, range);
            if (!inserted && it->second != range) {
                throw std::runtime_error(
                    std::format(
                        "Replay dimension {} has conflicting recorded height ranges [{}, {}) and [{}, {})",
                        snapshot.dimensionId,
                        it->second.minimum,
                        it->second.maximum,
                        minimum,
                        maximum
                    )
                );
            }
        }
        mReplayDimensionDataPayloads.clear();
        extractRecordedCustomDimensions(configurationPackets, *dimensionProfile, mReplayDimensionDataPayloads);
        for (size_t i = 1; i < mReaders.size(); ++i) {
            auto const chunkConfigPackets =
                mReaders[i]->readConfigurationPackets(static_cast<int32_t>(MinecraftPacketIds::DimensionDataPacket));
            extractRecordedCustomDimensions(chunkConfigPackets, *dimensionProfile, mReplayDimensionDataPayloads);
        }
        for (auto const& snapshot : mSnapshotContexts) {
            if (snapshot.dimensionId < kFirstCustomDimensionId) continue;
            auto [it, inserted] = dimensionProfile->customDimensions.try_emplace(snapshot.dimensionId);
            if (!inserted) continue;

            auto& fallback       = it->second;
            fallback.dimensionId = snapshot.dimensionId;
            fallback.name        = !snapshot.dimensionName.empty() ? snapshot.dimensionName
                                                                   : std::format("playback:custom_{}", snapshot.dimensionId);
            fallback.minHeight   = snapshot.dimensionMinHeight;
            fallback.maxHeight   = snapshot.dimensionMaxHeight;
            applyDimensionDefinitionFields(
                fallback.definition,
                fallback.minHeight,
                fallback.maxHeight,
                game::compat::makeDimensionType(snapshot.dimensionId),
                /*isFallback=*/true
            );
            dimensionProfile->names.insert_or_assign(snapshot.dimensionId, fallback.name);
        }
        mReplayDimensionProfile.store(std::move(dimensionProfile), std::memory_order_release);

        mCleanupState = CleanupState::None;
        mActive       = true;
        mChunkModChannels.clear();
        integration::ModDataRegistry::instance().beginReplaySession();
        integration::setCompatReplayClock(mCurrentTick, true);
        publishCompatSnapshot();
        screenModel->startLocalServerAsync(mReplayLevelId, "Playback Replay", settings);
        getLogger().debug("Starting replay from {} in {}", mReplayFilePath, mReplayLevelId);
        return true;
    } catch (std::exception const& e) {
        getLogger().error("Unable to start replay: {}", e.what());
        stop();
        return false;
    }
}

void ReplaySession::clearReplayData() {
    restoreFollowedPlayerHud();
    restoreObserverSkin();
    {
        std::lock_guard lock(mReplayItemRegistryMutex);
        mReplayItemRegistryPayload.clear();
    }
    mClientThreadId.store(std::thread::id{}, std::memory_order_release);
    clearBlockPickState();
    mReplayDimensionProfile.store({}, std::memory_order_release);
    mReplayDimensionDataPayloads.clear();
    mStopRequested.store(false, std::memory_order_release);
    mRequestedSeekTick.store(-1, std::memory_order_release);
    integration::clearCompatReplayClock();
    mActive.store(false, std::memory_order_release);
    integration::clearCompatSessionSnapshot();
    mChunkModChannels.clear();
    integration::ModDataRegistry::instance().endReplaySession();
    mAllowedServerSubTicks.store(0, std::memory_order_release);
    mIsPaused                    = false;
    mWorldReady                  = false;
    mReplayFailed                = false;
    mSkippedCustomPacketWarnings = 0;
    mInjectingPacket.store(nullptr, std::memory_order_release);
    mScreenPreview.reset();
    mRecordedScreens.clear();
    mTriedScreenOpenTick  = -1;
    mScreenCloseWaitTicks = 0;
    mWaitingForScreenClose.store(false, std::memory_order_release);
    mScreenPreviewTicks = 0;
    mLastScreenSkipTick = -1;
    mLastScreenSkipAction.clear();
    visuals::setReplayContainerKeepOpen(false);
    visuals::setReplayHudGameType(-1);
    mLevelSimFrozen       = false;
    mSeekParticlesCleared = false;
    mSeekParticlesStale   = false;
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mReplayDimension.store(nullptr, std::memory_order_release);
    mInitialSnapshotApplied = false;
    mChunkInjectionPending  = false;
    mDimensionEntryChunks   = false;
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty = false;
    mChunkCenterLogKey.clear();
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mIsProcessingSnapshot    = false;
    mCurrentTick             = 0;
    mPreviewPlayheadTick     = 0;
    mResumeAfterFreezeSeek   = false;
    {
        std::scoped_lock lock(mPreviewFreezeMutex);
        mPreviewFreezeTrack = {};
    }
    mReaderIndex               = 0;
    mSeekTargetTick            = -1;
    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mExportCameraViewpoint.reset();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
        mPreviewCustomThirdPerson = false;
        mPreviewCustomThirdPersonSubject.clear();
    }
    mPlaybackSpeed           = 1.0f;
    mClipSpeedScale          = 1.0f;
    mPlaybackTickAccumulator = 0.0f;
    mObserverPreviewInRange  = false;
    mPausedPreviewPose.reset();
    clearPreviewShot();
    setFollowRecordedPlayer(false);
    mFollowExitParkPending    = false;
    mTeleportToSubjectPending = false;
    mPendingObserverPark.reset();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mReplayTime.reset();
    mRecordedDoDaylightCycle        = true;
    mInitialRecordedDoDaylightCycle = true;
    mStartGameDaylightLocked        = false;
    mRecordedDoWeatherCycle         = true;
    mRecordedRainLevel              = 0.0f;
    mRecordedLightningLevel         = 0.0f;
    mTimeOfDayOverride.reset();
    mWeatherOverride              = visuals::ReplayWeatherMode::Recorded;
    mLastAppliedWeatherMode       = visuals::ReplayWeatherMode::Recorded;
    mLastAppliedRecordedRainLevel = -1.0f;
    mWeatherRendererNeedsPrime    = false;
    mLastPrimedWeatherPos.reset();
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mPendingSnapshotApply.reset();
    if (mDimensionTransitionRequest) {
        mDimensionTransitionRequest->status.store(DimensionTransitionStatus::Cancelled, std::memory_order_release);
        mDimensionTransitionRequest.reset();
    }
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;

    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionStartedAt      = {};

    mCompletedDimensionGeneration  = 0;
    mDimensionTransitionGeneration = 0;

    mInjectedLevelChunks     = 0;
    mInjectedSubChunkPackets = 0;
    mInjectedSubChunkEntries = 0;
    mReusedSnapshotColumns   = 0;
    mDirectLevelChunks       = 0;
    mDirectSubChunkPackets   = 0;
    mDirectSubChunkEntries   = 0;
    mReplayPlayer            = nullptr;
    mNetworkHandler          = nullptr;
    mReplayFilePath.clear();
    mMeta                  = PlaybackMeta{};
    mCompatibilityMode     = core::format::ReplayCompatibilityMode::SameProtocol;
    mUsingPersistentChunks = false;
    {
        std::scoped_lock lock(mCompatibilityMutex);
        mCompatibilityReport = {};
        mRecordedGameVersion.clear();
    }
    mReaders.clear();
    mSnapshotContexts.clear();
    mDimensionTransitionTicks.clear();
    mChunkPackets.clear();
    mSubChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mSubChunkPacketMetaCache.clear();
    mMemorySoundCache.clear();
    mMemorySoundSlot = 0;
    mInlineLevelChunkPacketIndices.clear();
    mInlineSubChunkPacketIndices.clear();
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
    mPendingLevelChunkIndices.clear();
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
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mAppliedConfigurationPackets.clear();
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mRecordedLocalPlayerId.reset();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(true);
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mReplayObjectiveNames.clear();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mApplyingChunkSnapshot      = false;
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionStartedAt    = {};
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    mActionRegistry.resetAll();
}

void ReplaySession::finishWorldCleanup() {
    releaseReplayResourcePacks();
    clearReplayData();
    mReplayWorldJoined = false;
    mCleanupState      = CleanupState::None;
    mCleanupWaitTicks  = 0;
    mReplayLevelId.clear();
    mOrphanReplayWorldsScanned = false;
    visuals::setReplayWorldEnvActive(false);
    visuals::clearEntityVisibility();
}

void ReplaySession::clearPendingReloadState() noexcept {
    mPendingReload.reset();
    mPendingRestoreTickAfterReload.reset();
}

bool ReplaySession::requestReloadCurrentReplay(int restoreTick) {
    if (!mActive || mReplayFilePath.empty()) return false;
    auto      reloadPath  = mReplayFilePath;
    int const clampedTick = std::clamp(restoreTick, 0, getTotalTicks());
    stop();
    mPendingReload                 = PendingReloadState{std::move(reloadPath)};
    mPendingRestoreTickAfterReload = clampedTick;
    getLogger().debug(
        "Requesting in-place reload of replay {} (restoreTick={})",
        mPendingReload->replayPath,
        *mPendingRestoreTickAfterReload
    );
    return true;
}

void ReplaySession::stop() {
    clearPendingReloadState();
    if (mReplayLevelId.empty()) {
        finishWorldCleanup();
        return;
    }
    if (mCleanupState != CleanupState::None) return;

    if (auto level = playback::game::clientLevel(); level && !isReplayLevel(level.value())) {
        getLogger().error("Cancelling replay without leaving the non-replay world {}", level->getLevelId());
        mCleanupState     = CleanupState::ReadyToDelete;
        mCleanupWaitTicks = 0;
        clearReplayData();
        mReplayWorldJoined = false;
        return;
    }

    mCleanupState     = CleanupState::WaitingForExit;
    mCleanupWaitTicks = 0;
    clearReplayData();

    auto client = playback::game::clientInstance();
    if (!client) {
        getLogger().error("Unable to leave replay world {} because the client is unavailable", mReplayLevelId);
        return;
    }

    getLogger().debug("Leaving replay world {}", mReplayLevelId);
    client->requestLeaveGameAsync();
}

bool ReplaySession::setPaused(bool paused) {
    if (!mActive) return false;
    if (mIsPaused == paused) return true;

    bool const wasPreviewing = keyframe::wasPreviewCameraApplied();
    // Hold the fraction the preview stopped at, so resuming continues from the same pose instead of the tick boundary.
    if (paused) mFrozenPreviewPartial.store(previewPartialTick(), std::memory_order_release);
    mIsPaused = paused;
    // Pausing parks the observer and resuming hands it to the timeline or the player; neither keeps the old pose.
    mObserverPreviewInRange = false;
    if (!paused) {
        mPausedPreviewPose.reset();
        mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        resumePreviewClockFromFrozenPartial();
    }
    getLogger().debug("Replay {} at tick {}", paused ? "paused" : "playing", mCurrentTick);
    if (paused && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && wasPreviewing) {
        parkReplayCameraAtPreview();
    } else if (mReplayPlayer && mReplayWorldJoined) {
        auto const position = mReplayPlayer->getPosition();
        auto const rotation = mReplayPlayer->getRotation();
        if (paused) {
            cancelNativeMovementInterpolation(*mReplayPlayer, position, rotation, rotation.y);
            if (mObserverServerPositionDirty) syncObserverServerPosition(position, rotation);
        } else if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
            // The epoch bump dropped any sync still queued (such as the one an export end sends); resend it.
            syncObserverServerPosition(position, rotation);
        }
    }
    publishCompatSnapshot();
    return true;
}

int ReplaySession::getTotalTicks() const { return std::max(0, mMeta.totalTicks); }

namespace {

[[nodiscard]] integration::CompatTrackCameraMode toCompatMode(state::editing::model::CameraKeyframeMode mode) noexcept {
    using state::editing::model::CameraKeyframeMode;
    switch (mode) {
    case CameraKeyframeMode::FirstPerson:
        return integration::CompatTrackCameraMode::FirstPerson;
    case CameraKeyframeMode::ThirdPerson:
        return integration::CompatTrackCameraMode::ThirdPerson;
    case CameraKeyframeMode::Interpolated:
    default:
        return integration::CompatTrackCameraMode::Interpolated;
    }
}

} // namespace

double ReplaySession::getCompatReplayTimeSeconds() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) return 0.0;
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->source == keyframe::CameraTimelineSource::Export && ctx->time.isValid()) {
        return static_cast<double>(ctx->time.value()) / 20.0;
    }
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) {
        return static_cast<double>(std::max(0, getCurrentTick())) / 20.0;
    }
    if (auto const sample = getCameraRenderSampleTime()) {
        return static_cast<double>(sample->value()) / 20.0;
    }
    return static_cast<double>(std::max(0, getCurrentTick())) / 20.0;
}

int64_t ReplaySession::getRecordedPlayerRuntimeId() const noexcept {
    if (!mActive.load(std::memory_order_acquire) || !mReplayWorldJoined.load(std::memory_order_acquire)
        || !mReplayPlayer || !mRecordedLocalPlayerId) {
        return 0;
    }
    if (auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
        return static_cast<int64_t>(actor->getRuntimeID().rawID);
    }
    return 0;
}

void ReplaySession::setExportCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    bool changed = false;
    {
        std::lock_guard lock(mCompatShotMutex);
        if (mExportShotMode != mode || mExportShotSubject != subject) {
            mExportShotMode    = mode;
            mExportShotSubject = std::move(subject);
            changed            = true;
        }
    }
    if (changed && isActive()) publishCompatSnapshot();
}

integration::CompatCameraResolveResult ReplaySession::resolveEffectiveCompatCamera() const {
    integration::CompatCameraResolveInput input{};
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->source == keyframe::CameraTimelineSource::Export) {
        if (ctx->sample) {
            input.exportRenderShot = integration::CompatTrackCameraShot{
                toCompatMode(ctx->sample->mode),
                ctx->sample->subject,
            };
        } else {
            input.exportRenderShot = integration::CompatTrackCameraShot{
                integration::CompatTrackCameraMode::Interpolated,
                std::nullopt,
            };
        }
    }
    input.exporting =
        (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) || exporting::isExportActivityActive();
    {
        std::lock_guard lock(mCompatShotMutex);
        input.exportTimelineShot = integration::CompatTrackCameraShot{
            toCompatMode(mExportShotMode),
            mExportShotSubject,
        };
        input.previewCustomThirdPerson        = mPreviewCustomThirdPerson;
        input.previewCustomThirdPersonSubject = mPreviewCustomThirdPersonSubject;
    }
    input.interactiveFollow        = mFollowRecordedPlayer.load(std::memory_order_acquire);
    input.interactiveThirdPerson   = mFollowThirdPerson.load(std::memory_order_acquire);
    input.previewPersonShot        = mPreviewShotMode.load(std::memory_order_acquire) == PreviewShotMode::Person;
    input.previewPersonThirdPerson = mShotThirdPerson.load(std::memory_order_acquire);
    if (input.interactiveFollow || input.previewPersonShot) {
        auto subjectChoice = replaySubjectChoice();
        if (input.interactiveFollow) {
            input.interactiveSubject = subjectChoice;
        }
        if (input.previewPersonShot) {
            input.previewPersonSubject = std::move(subjectChoice);
        }
    }
    return integration::resolveCompatCamera(input);
}

int64_t ReplaySession::resolveFollowedActorRuntimeId(std::optional<std::string> const& subjectChoice) const noexcept {
    if (!subjectChoice || !mActive.load(std::memory_order_acquire)
        || !mReplayWorldJoined.load(std::memory_order_acquire) || !mReplayPlayer) {
        return 0;
    }
    auto const id = resolveReplaySubjectId(*subjectChoice);
    if (!id) return 0;
    if (auto* actor = mReplayPlayer->getLevel().fetchEntity(*id, false)) {
        return static_cast<int64_t>(actor->getRuntimeID().rawID);
    }
    return 0;
}

int64_t ReplaySession::getFollowedActorRuntimeId() const noexcept {
    return resolveFollowedActorRuntimeId(resolveEffectiveCompatCamera().followedSubject);
}

void ReplaySession::publishCompatSnapshot() const {
    bool const active = isActive();
    if (!active) {
        integration::clearCompatSessionSnapshot();
        return;
    }

    auto const camera = resolveEffectiveCompatCamera();
    bool const exporting =
        exporting::isExportActivityActive() || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;

    integration::CompatSessionSnapshot snapshot{};
    snapshot.replayActive             = true;
    snapshot.previewing               = isPreviewing();
    snapshot.paused                   = isPaused() && !exporting;
    snapshot.catchingUp               = isInSeekBulkCatchUp();
    snapshot.firstPersonFollow        = camera.firstPersonFollow;
    snapshot.thirdPersonFollow        = camera.thirdPersonFollow;
    snapshot.firstPersonModHudVisible = camera.firstPersonFollow && visuals::shouldShowFirstPersonModHud();
    snapshot.wholeHudHidden           = visuals::isWholeHudHiddenNow();
    snapshot.currentTick              = static_cast<int32_t>(getCurrentTick());
    snapshot.totalTicks               = static_cast<int32_t>(getTotalTicks());
    snapshot.playbackSpeed            = static_cast<double>(effectivePlaybackSpeed());
    snapshot.replayTimeSeconds        = getCompatReplayTimeSeconds();
    snapshot.recordedPlayerRuntimeId  = static_cast<uint64_t>(getRecordedPlayerRuntimeId());
    snapshot.followedActorRuntimeId   = static_cast<uint64_t>(resolveFollowedActorRuntimeId(camera.followedSubject));
    integration::publishCompatSessionSnapshot(snapshot);
}

core::format::ReplayCompatibilityReport ReplaySession::compatibilityReport() const {
    std::scoped_lock lock(mCompatibilityMutex);
    return mCompatibilityReport;
}

std::string ReplaySession::recordedGameVersion() const {
    std::scoped_lock lock(mCompatibilityMutex);
    return mRecordedGameVersion;
}

void ReplaySession::recordDroppedFrames(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mCompatibilityReport.droppedFrames += count;
}

void ReplaySession::recordDroppedPacket(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mCompatibilityReport.droppedPackets += count;
}

void ReplaySession::recordDroppedBlocks(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mCompatibilityReport.droppedBlocks += count;
}

void ReplaySession::recordDroppedEntities(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mCompatibilityReport.droppedEntities += count;
}

void ReplaySession::recordDroppedItems(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mCompatibilityReport.droppedItems += count;
}

void ReplaySession::drainReaderDroppedFrames() {
    if (!isCrossVersionMode()) return;
    uint32_t total = 0;
    for (auto const& reader : mReaders) {
        if (reader) total += reader->takeDroppedUnknownFrames();
    }
    if (total != 0) recordDroppedFrames(total);
}

float ReplaySession::effectivePlaybackSpeed() const noexcept {
    float const base = mPlaybackSpeed > 0.0f ? mPlaybackSpeed : 1.0f;
    return std::clamp(base * mClipSpeedScale, 0.01f, 32.0f);
}

void ReplaySession::setClipSpeedScale(float scale) noexcept {
    mClipSpeedScale = std::isfinite(scale) ? std::clamp(scale, 0.01f, 32.0f) : 1.0f;
    if (isActive()) publishCompatSnapshot();
}

void ReplaySession::adjustPlaybackSpeed(int direction) {
    if (!mActive || direction == 0) return;

    mPlaybackSpeed           = core::replay::ReplayClock::stepPlaybackSpeed(mPlaybackSpeed, direction);
    mPlaybackTickAccumulator = 0.0f;
    publishCompatSnapshot();
    getLogger().debug("Replay speed set to {:.2f}x", mPlaybackSpeed);
}

void ReplaySession::setPlaybackSpeed(float speed) {
    if (!mActive || !std::isfinite(speed)) return;

    // Snap to the same ladder the stepping shortcuts walk, so both entry points agree.
    float const snapped = core::replay::ReplayClock::snapPlaybackSpeed(speed);
    if (std::abs(snapped - mPlaybackSpeed) < 0.0001f) return;
    mPlaybackSpeed           = snapped;
    mPlaybackTickAccumulator = 0.0f;
    publishCompatSnapshot();
    getLogger().debug("Replay speed set to {:.2f}x", mPlaybackSpeed);
}

std::span<float const> ReplaySession::playbackSpeeds() noexcept { return core::replay::playbackSpeeds(); }

void ReplaySession::markReplayTickAdvanced() noexcept {
    mTickAdvancedAt.store(std::chrono::steady_clock::now(), std::memory_order_release);
    mFrozenPreviewPartial.store(-1.0f, std::memory_order_release);
}

// Backdate the tick start by the frozen fraction so the first resumed frame keeps the paused pose.
void ReplaySession::resumePreviewClockFromFrozenPartial() noexcept {
    auto const frozen = mFrozenPreviewPartial.exchange(-1.0f, std::memory_order_acq_rel);
    auto const speed  = effectivePlaybackSpeed();
    auto const offset = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<float>(std::max(0.0f, frozen) / (20.0f * speed))
    );
    mTickAdvancedAt.store(std::chrono::steady_clock::now() - offset, std::memory_order_release);
}

float ReplaySession::previewPartialTick() const noexcept {
    auto const frozen = mFrozenPreviewPartial.load(std::memory_order_acquire);
    if (frozen >= 0.0f) return frozen;

    auto const advancedAt = mTickAdvancedAt.load(std::memory_order_acquire);
    if (advancedAt == SteadyTimePoint{}) return 0.0f;

    auto const speed = effectivePlaybackSpeed();
    auto const elapsed =
        std::chrono::duration_cast<std::chrono::duration<float>>(std::chrono::steady_clock::now() - advancedAt).count();
    constexpr float SecondsPerTick = 1.0f / 20.0f;
    return std::clamp(elapsed * speed / SecondsPerTick, 0.0f, 1.0f);
}

void ReplaySession::setPreviewFreezeTrack(state::editing::model::FreezeTrack const& track) {
    std::scoped_lock lock(mPreviewFreezeMutex);
    mPreviewFreezeTrack = track;
}

state::editing::model::FreezeTrack ReplaySession::previewFreezeTrackCopy() const {
    std::scoped_lock lock(mPreviewFreezeMutex);
    return mPreviewFreezeTrack;
}

int ReplaySession::previewWorldTargetTick(int playheadTick) const {
    int const clampedPlayhead = std::clamp(playheadTick, 0, getTotalTicks());
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return clampedPlayhead;
    auto const track = previewFreezeTrackCopy();
    if (!keyframe::hasActiveFreezeTrack(track)) return clampedPlayhead;
    auto const eval = keyframe::evaluateFreezeAt(track, static_cast<long double>(clampedPlayhead));
    if (!eval.frozen) return clampedPlayhead;
    auto const worldTick = static_cast<int64_t>(std::floor(eval.clientTick));
    return static_cast<int>(std::clamp<int64_t>(worldTick, 0, getTotalTicks()));
}

// Native render alpha uses a different clock and can move replay sampling backwards.
std::optional<visuals::ReplaySampleTime> ReplaySession::getCameraRenderSampleTime() const noexcept {
    if (!mActive || !mReplayWorldJoined) return std::nullopt;

    auto const playheadTick = std::max(0, mPreviewPlayheadTick);
    return visuals::ReplaySampleTime::fromPreview(playheadTick, previewPartialTick());
}

// Pose history spans [appliedTick - 1, appliedTick], so entity sampling trails the camera by one tick.
std::optional<visuals::ReplaySampleTime> ReplaySession::getEntityRenderSampleTime() const noexcept {
    if (!mActive || !mReplayWorldJoined) return std::nullopt;

    auto const appliedTick = std::max(0, mCurrentTick);
    if (appliedTick == 0) return std::nullopt;
    auto const partial = previewPartialTick();
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        auto const track = previewFreezeTrackCopy();
        if (keyframe::hasActiveFreezeTrack(track)) {
            long double const playhead =
                static_cast<long double>(std::max(0, mPreviewPlayheadTick)) + static_cast<long double>(partial);
            auto const eval = keyframe::evaluateFreezeAt(track, playhead);
            if (eval.frozen) {
                long double const entityTime = eval.clientTick - 1.0L;
                if (entityTime < 0.0L) return std::nullopt;
                auto const whole = static_cast<int64_t>(std::floor(entityTime));
                auto const frac  = static_cast<float>(entityTime - static_cast<long double>(whole));
                return visuals::ReplaySampleTime::fromPreview(whole, frac);
            }
        }
    }
    return visuals::ReplaySampleTime::fromPreview(appliedTick - 1, partial);
}

bool ReplaySession::beginExportTimeline(int startTick) {
    if (!mActive || mReplayFailed || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive) return false;

    // The export warm-up waits for a menu-free scene, so a preview from before the export must not stay open.
    closeScreenPreview("exportBegin");
    popReplayScreen();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
    }
    clearPreviewShot();
    setFollowRecordedPlayer(false);
    mTeleportToSubjectPending = false;
    startTick                 = std::clamp(startTick, 0, getTotalTicks());
    mIsPaused                 = true;
    mPlaybackTickAccumulator  = 0.0f;
    mResumeAfterFreezeSeek    = false;
    mPreviewPlayheadTick      = startTick;

    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(startTick, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = true;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = startTick;
    mExportForceSnapshotOnSeek = true;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Initializing;
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    publishCompatSnapshot();
    getLogger().debug("Export timeline initialization queued (startTick={}, currentTick={})", startTick, mCurrentTick);
    return true;
}

bool ReplaySession::beginExportCutSeek(int targetTick, bool forceSnapshot) {
    if (!mActive || mReplayFailed || mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) return false;

    targetTick               = std::clamp(targetTick, 0, getTotalTicks());
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;
    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(targetTick, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = true;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = targetTick;
    mExportForceSnapshotOnSeek = forceSnapshot;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Initializing;
    mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    publishCompatSnapshot();
    getLogger().debug(
        "Export cut seek queued (targetTick={}, currentTick={}, forceSnapshot={})",
        targetTick,
        mCurrentTick,
        forceSnapshot
    );
    return true;
}

void ReplaySession::setExportCameraViewpoint(std::optional<ReplayCameraViewpoint> viewpoint) noexcept {
    if (viewpoint
        && (!std::isfinite(viewpoint->x) || !std::isfinite(viewpoint->y) || !std::isfinite(viewpoint->z)
            || !std::isfinite(viewpoint->pitch) || !std::isfinite(viewpoint->yaw) || !std::isfinite(viewpoint->roll)
            || !std::isfinite(viewpoint->fov) || viewpoint->fov <= 1.0f || viewpoint->fov >= 179.0f)) {
        viewpoint.reset();
    }
    mExportCameraViewpoint = viewpoint;
}

std::optional<ReplayCameraViewpoint> ReplaySession::currentCameraViewpoint() const noexcept {
    if (!isReadyForExport()) return std::nullopt;
    auto const position = mReplayPlayer->getPosition();
    auto const rotation = mReplayPlayer->getRotation();
    float      fov      = 70.0f;
    if (auto const rendererCamera = editor::graphics::currentRendererCameraState();
        rendererCamera && std::isfinite(rendererCamera->fov) && rendererCamera->fov > 1.0f
        && rendererCamera->fov < 179.0f) {
        fov = rendererCamera->fov;
    }
    ReplayCameraViewpoint viewpoint{position.x, position.y, position.z, rotation.x, rotation.y, 0.0f, fov};
    if (!std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y) || !std::isfinite(viewpoint.z)
        || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)) {
        return std::nullopt;
    }
    return viewpoint;
}

std::optional<ReplayCameraViewpoint> ReplaySession::exportCameraViewpoint() const noexcept {
    return mExportCameraViewpoint;
}

void ReplaySession::updateExportObserver(ReplayCameraViewpoint const& viewpoint) {
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive || !mReplayPlayer || !mReplayWorldJoined
        || !mNetworkHandler || mPendingReplayDimension || !std::isfinite(viewpoint.x) || !std::isfinite(viewpoint.y)
        || !std::isfinite(viewpoint.z) || !std::isfinite(viewpoint.pitch) || !std::isfinite(viewpoint.yaw)) {
        return;
    }

    moveObserverTo(Vec3{viewpoint.x, viewpoint.y, viewpoint.z}, Vec2{viewpoint.pitch, viewpoint.yaw});
}

std::unique_ptr<visuals::ScopedReplayEntityPose>
ReplaySession::createReplayEntityRenderScope(visuals::ReplaySampleTime const& sample) {
    if (!sample.isValid() || !mActive || !mReplayWorldJoined || !mWorldReady || !refreshReplayPlayer()) return {};

    auto const targets = collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys);
    return visuals::createReplayEntityRenderScope(targets, sample);
}

ReplayExportTickState ReplaySession::prepareExportTick(int targetTick) {
    if (!mActive) return ReplayExportTickState::Unavailable;
    if (mReplayFailed) return ReplayExportTickState::Failed;
    if (mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) return ReplayExportTickState::Unavailable;

    targetTick               = std::clamp(targetTick, 0, getTotalTicks());
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        if (targetTick != mExportTargetTick) return ReplayExportTickState::Invalid;
    } else {
        if (targetTick < mExportTargetTick || targetTick < mCurrentTick) return ReplayExportTickState::Invalid;
        mExportTargetTick = targetTick;

        if (mRequestedSeekTick.load(std::memory_order_acquire) >= 0 || mSeekTargetTick >= 0) {
            getLogger().error("A normal replay seek was requested while continuous export was active");
            return ReplayExportTickState::Failed;
        }
    }

    if (!mReplayWorldJoined || !mWorldReady || !mNetworkHandler) return ReplayExportTickState::Waiting;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        auto const requestedTick = mRequestedSeekTick.load(std::memory_order_acquire);
        if (requestedTick >= 0) {
            mExportSeekRequested = true;
            if (requestedTick != targetTick) mRequestedSeekTick.store(targetTick, std::memory_order_release);
            return ReplayExportTickState::Waiting;
        }
        if (mSeekTargetTick >= 0 || mPendingReplayDimension || mPendingSnapshotApply || mChunkInjectionPending) {
            return ReplayExportTickState::Waiting;
        }
    } else if (mPendingReplayDimension || mPendingSnapshotApply || mChunkInjectionPending) {
        return ReplayExportTickState::Waiting;
    }

    if (hasPendingReplayReaderBoundary()) return ReplayExportTickState::Waiting;
    if (mCurrentTick == targetTick) return ReplayExportTickState::Ready;
    if (mReaderIndex >= mReaders.size() && mCurrentTick < targetTick) return ReplayExportTickState::Failed;

    if (mExportTimelinePhase == ReplayExportTimelinePhase::Initializing) {
        mExportSeekRequested = true;
        mRequestedSeekTick.store(targetTick, std::memory_order_release);
    }
    return ReplayExportTickState::Waiting;
}

bool ReplaySession::finishExportTimelineInitialization() {
    if (mExportTimelinePhase != ReplayExportTimelinePhase::Initializing || !mActive || mReplayFailed) return false;
    if (mCurrentTick != mExportTargetTick || mSeekTargetTick >= 0
        || mRequestedSeekTick.load(std::memory_order_acquire) >= 0 || mPendingReplayDimension || mPendingSnapshotApply
        || mChunkInjectionPending || hasPendingReplayReaderBoundary()) {
        return false;
    }

    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportForceSnapshotOnSeek = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Continuous;
    syncScreenPreviewAfterSeek();
    publishCompatSnapshot();
    return true;
}

void ReplaySession::endExportTimeline() {
    bool const wasActive = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
    if (!mDeferredSeekEntityMoves.empty()) (void)flushDeferredSeekEntityMoves();
    restoreAfterSeekBulkCatchUp(false);
    mRequestedSeekTick.store(-1, std::memory_order_release);
    mSeekTargetTick            = -1;
    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportCameraViewpoint.reset();
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
        mExportShotSubject.reset();
    }
    mResumeAfterFreezeSeek = false;
    mPreviewPlayheadTick   = mCurrentTick;
    if (wasActive) {
        mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (mReplayPlayer && mReplayWorldJoined) {
            auto const position = mReplayPlayer->getPosition();
            auto const rotation = mReplayPlayer->getRotation();
            syncObserverServerPosition(position, rotation);
        }
    }
    if (isActive()) publishCompatSnapshot();
}

void ReplaySession::finishSeek() {
    if (!mDeferredSeekEntityMoves.empty() && !flushDeferredSeekEntityMoves()) {
        mReplayFailed = true;
    }
    restoreAfterSeekBulkCatchUp(true);
    // Export seeks never tick the level during catch-up, so they always drop the particles it piled up.
    if (mExportSeekRequested) mSeekParticlesStale = true;
    mSeekTargetTick         = -1;
    mExportSeekRequested    = false;
    mSnapMovementDuringSeek = false;
    mSeekFinishCount.fetch_add(1, std::memory_order_acq_rel);
    settleAfterSeek();
    refreshReplayEntityList();
    // Catch-up ticks bypassed the preview clock, so restart it at the tick the seek landed on.
    markReplayTickAdvanced();
    bool const resumeAfterSeek = std::exchange(mResumeAfterFreezeSeek, false);
    if (resumeAfterSeek && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
        mIsPaused               = false;
        mObserverPreviewInRange = false;
        mPausedPreviewPose.reset();
        mObserverServerSyncEpoch.fetch_add(1, std::memory_order_acq_rel);
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (mReplayPlayer && mReplayWorldJoined) {
            syncObserverServerPosition(mReplayPlayer->getPosition(), mReplayPlayer->getRotation());
        }
    } else if (mIsPaused) {
        mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
    }
    syncScreenPreviewAfterSeek();
    syncFollowedPlayerHud();
    publishCompatSnapshot();
}

bool ReplaySession::isInSeekBulkCatchUp() const noexcept {
    return mSeekTargetTick >= 0 && !mExportSeekRequested && !mIsProcessingSnapshot && !mApplyingChunkSnapshot
        && !mChunkInjectionPending && mCurrentTick < mSeekTargetTick - SeekParticleWindowTicks;
}

bool ReplaySession::applyDeferredSeekEntityMove(ActorUniqueID id, DeferredSeekEntityMove const& move) {
    if (!mRecordedEntityIds.contains(id) || !mReplayPlayer) return true;
    auto* actor = mReplayPlayer->getLevel().fetchEntity(id, false);
    if (!actor) return true;
    if (move.requirePlayer && !actor->isPlayer()) return true;
    if (move.requireNonPlayer && actor->isPlayer()) return true;
    bool const observerIsFree = !mIsPaused;
    if (observerIsFree && actor == mReplayPlayer) return true;

    bool const snapMovement = mSeekTargetTick >= 0 && mSnapMovementDuringSeek;
    auto const previousPose = replayRenderPose(*actor);
    auto const renderKey    = replayEntityRenderKey(actor->getLevel(), id);
    auto const currentPose  = visuals::EntityRenderPose{
        replayRenderPosition(move.position),
        move.rotation.x,
        move.rotation.y,
        move.headYaw,
        move.bodyYaw,
    };

    if (detail::isActorRiding(*actor)) {
        if (renderKey) {
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
        }
        applyReplayRidingMovement(
            *actor,
            move.position,
            move.rotation,
            move.headYaw,
            move.bodyYaw,
            move.onGround,
            snapMovement,
            mCurrentTick,
            renderKey
        );
        return true;
    }

    std::shared_ptr<Packet> packet;
    if (actor->isPlayer()) {
        packet = MinecraftPackets::createPacket(MinecraftPacketIds::MovePlayer);
        if (packet) {
            auto& movePacket          = static_cast<MovePlayerPacket&>(*packet);
            movePacket.mPlayerID      = actor->getRuntimeID();
            movePacket.mPos           = move.position;
            movePacket.mRot           = move.rotation;
            movePacket.mYHeadRot      = move.headYaw;
            movePacket.mResetPosition = PlayerPositionModeComponent::PositionMode::Teleport;
            detail::setMovePlayerTeleportData(movePacket);
            movePacket.mOnGround = move.onGround;
        }
    } else {
        packet = MinecraftPackets::createPacket(MinecraftPacketIds::MoveAbsoluteActor);
        if (packet) {
            auto& moveData      = *static_cast<MoveActorAbsolutePacket&>(*packet).mMoveData;
            moveData.mRuntimeId = actor->getRuntimeID();
            moveData.mPos       = move.position;
            if (move.hasRawBytes) {
                moveData.mHeader->mRaw = static_cast<uchar>(move.rawHeader | 2);
                moveData.mRotX         = static_cast<schar>(move.rawRotX);
                moveData.mRotY         = static_cast<schar>(move.rawRotY);
                moveData.mRotYHead     = static_cast<schar>(move.rawHeadRotY);
                moveData.mRotYBody     = static_cast<schar>(move.rawBodyRotY);
            } else {
                auto quantizeRotation = [](float degrees) {
                    return static_cast<schar>(std::floor(degrees * 256.0f / 360.0f));
                };
                moveData.mHeader->mRaw = static_cast<uchar>((move.onGround ? 1 : 0) | 2);
                moveData.mRotX         = quantizeRotation(move.rotation.x);
                moveData.mRotY         = quantizeRotation(move.rotation.y);
                moveData.mRotYHead     = quantizeRotation(move.headYaw);
                moveData.mRotYBody     = quantizeRotation(move.bodyYaw);
            }
        }
    }

    if (!packet || !mNetworkHandler || !packet->mHandler) {
        mReplayFailed = true;
        return false;
    }
    {
        mInjectingPacket.store(packet.get(), std::memory_order_release);
        InjectionReset reset{mInjectingPacket};
        packet->mHandler->handle(mNetworkHandler->mServerGuid.get(), *mNetworkHandler, packet);
    }

    if (renderKey) {
        mEntityRenderKeys.insert_or_assign(id, *renderKey);
        visuals::queueReplayEntityPose(*renderKey, previousPose, currentPose);
    }
    pinReplayEntityHeadRotation(*actor, move.headYaw, move.bodyYaw);
    if (snapMovement) {
        cancelNativeMovementInterpolation(*actor, move.position, move.rotation, move.headYaw);
        if (renderKey) visuals::removeReplayEntityWalkAnimation(*renderKey);
    } else {
        applyReplayEntityMovement(
            *actor,
            move.position,
            previousPose,
            move.rotation,
            move.headYaw,
            move.onGround,
            mCurrentTick,
            renderKey
        );
    }
    return true;
}

bool ReplaySession::flushDeferredSeekEntityMove(ActorUniqueID id) {
    auto const it = mDeferredSeekEntityMoves.find(id);
    if (it == mDeferredSeekEntityMoves.end()) return true;
    DeferredSeekEntityMove const move = it->second;
    mDeferredSeekEntityMoves.erase(it);
    return applyDeferredSeekEntityMove(id, move);
}

bool ReplaySession::flushDeferredSeekEntityMoves() {
    if (mDeferredSeekEntityMoves.empty()) return true;
    auto pending = std::move(mDeferredSeekEntityMoves);
    mDeferredSeekEntityMoves.clear();
    if (!mReplayPlayer) return true;

    auto&                                                         level = mReplayPlayer->getLevel();
    std::vector<std::pair<ActorUniqueID, DeferredSeekEntityMove>> ridingMoves;
    for (auto const& [id, move] : pending) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor) continue;
        if (detail::isActorRiding(*actor)) {
            ridingMoves.emplace_back(id, move);
            continue;
        }
        if (!applyDeferredSeekEntityMove(id, move)) return false;
    }
    for (auto const& [id, move] : ridingMoves) {
        if (!applyDeferredSeekEntityMove(id, move)) return false;
    }
    return true;
}

void ReplaySession::restoreAfterSeekBulkCatchUp(bool syncRosterAndObserver) {
    if (!std::exchange(mSeekBulkCatchUpDirty, false)) return;
    integration::setCompatReplayClock(mCurrentTick, true);
    enforceReplayWorldTime();
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto const& id : mRecordedPlayerIds) {
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            auto& player = static_cast<Player&>(*actor);
            if (player.getStatusFlag(ActorFlags::Gliding)) {
                updateReplayGlidingTicks(player, true);
            }
        }
    }
    if (syncRosterAndObserver) {
        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        syncSeekObserver();
    }
    updateReplaySubjectPosture(false);
}

bool ReplaySession::tryRedirectSeekInPlace(bool duringChunkInjection) {
    if (mExportSeekRequested || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive || mSeekTargetTick < 0
        || mPendingSnapshotApply || mPendingReplayDimension || mReaders.empty() || !mReplayPlayer) {
        return false;
    }

    int pendingRaw = mRequestedSeekTick.load(std::memory_order_acquire);
    if (pendingRaw < 0) return false;

    int const clampedPlayhead = std::clamp(pendingRaw, 0, getTotalTicks());
    int const newTargetTick   = previewWorldTargetTick(clampedPlayhead);
    if (newTargetTick < mCurrentTick) return false;

    size_t selectedReader = mReaders.size() - 1;
    int    chunkStart     = 0;
    size_t chunkIndex     = 0;
    for (auto const& [_, chunkMeta] : mMeta.chunks) {
        int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
        if (newTargetTick < chunkEnd || chunkIndex + 1 == mReaders.size()) {
            selectedReader = chunkIndex;
            break;
        }
        chunkStart = chunkEnd;
        ++chunkIndex;
    }
    if (selectedReader >= mSnapshotContexts.size()) return false;

    bool const changesDimension =
        mReplayPlayer->getDimensionId() != DimensionType{mSnapshotContexts[selectedReader].dimensionId};
    if (changesDimension) return false;

    if (selectedReader != mReaderIndex) {
        size_t const firstReader = std::min(selectedReader, mReaderIndex);
        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
        size_t       readerIndex = 0;
        for (auto const& [_, chunkMeta] : mMeta.chunks) {
            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                return false;
            }
            ++readerIndex;
        }
    }

    if (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0) {
        auto const* landing    = recordedScreenOpenAt(newTargetTick);
        bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
        if (!sameScreen) return false;
        mScreenCloseWaitTicks = 0;
        mWaitingForScreenClose.store(false, std::memory_order_release);
    }

    if (!mRequestedSeekTick
             .compare_exchange_strong(pendingRaw, -1, std::memory_order_acq_rel, std::memory_order_acquire)) {
        return false;
    }

    mResumeAfterFreezeSeek = false;
    mPreviewPlayheadTick   = clampedPlayhead;
    mSeekTargetTick        = newTargetTick;
    if (mCurrentTick < mSeekTargetTick - SeekParticleWindowTicks) {
        mSeekWindowEntered = false;
        if (mSeekParticlesCleared) {
            mSeekParticlesCleared = false;
            mSeekParticlesStale   = true;
        }
    }
    if (!duringChunkInjection) syncSeekObserver();
    getLogger().debug(
        "Redirected active replay seek in place to tick {} (currentTick={}, duringChunkInjection={})",
        newTargetTick,
        mCurrentTick,
        duringChunkInjection
    );
    return true;
}

// Per-action snapping misses entities that never moved during catch-up, so settle every recorded one here.
void ReplaySession::settleAfterSeek() {
    if (mSeekParticlesStale) clearReplayParticles();
    mSeekParticlesStale   = false;
    mSeekParticlesCleared = false;
    if (!mReplayPlayer || !mReplayWorldJoined) return;

    auto& level = mReplayPlayer->getLevel();
    for (auto const& id : mRecordedEntityIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == mReplayPlayer) continue;
        auto const rotation = actor->getRotation();
        cancelNativeMovementInterpolation(*actor, actor->getPosition(), rotation, rotation.y);
        if (auto const renderKey = replayEntityRenderKey(level, id)) {
            auto const pose = replayRenderPose(*actor);
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, pose, pose);
        }
    }
    visuals::commitReplayEntityPoses(mCurrentTick);
    visuals::refreshReplayRidingAttachments(collectEntityRenderTargets(level, mEntityRenderKeys));
}

void ReplaySession::beginSeek(int targetTick) {
    targetTick = std::clamp(targetTick, 0, getTotalTicks());
    if (mReaders.empty()) return;
    if (!refreshReplayPlayer()) throw std::runtime_error("Replay player is unavailable while seeking");

    if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick < 0
        && !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension && !mSeekChunksDeferred
        && !hasPendingReplayReaderBoundary() && targetTick == mCurrentTick) {
        bool const resumeAfterSeek = std::exchange(mResumeAfterFreezeSeek, false);
        mIsPaused                  = !resumeAfterSeek;
        mPlaybackTickAccumulator   = 0.0f;
        if (mIsPaused) mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
        publishCompatSnapshot();
        return;
    }

    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    visuals::setReplaySubject(std::nullopt);

    size_t selectedReader = mReaders.size() - 1;
    int    selectedStart  = 0;
    int    chunkStart     = 0;
    size_t chunkIndex     = 0;
    for (auto const& [_, chunkMeta] : mMeta.chunks) {
        int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
        if (targetTick < chunkEnd || chunkIndex + 1 == mReaders.size()) {
            selectedReader = chunkIndex;
            selectedStart  = chunkStart;
            break;
        }
        chunkStart = chunkEnd;
        ++chunkIndex;
    }

    bool const exportSeek    = mExportSeekRequested;
    mIsPaused                = true;
    mPlaybackTickAccumulator = 0.0f;
    mSeekTargetTick          = targetTick;
    mSeekWindowEntered       = false;
    mSeekTickResuming        = false;
    mSnapMovementDuringSeek  = !exportSeek || mExportTimelinePhase == ReplayExportTimelinePhase::Initializing;
    mSeekParticlesCleared    = false;
    mSeekParticlesStale      = false;
    if (selectedReader >= mSnapshotContexts.size()) {
        throw std::runtime_error("Replay seek snapshot context index is out of range");
    }

    auto const currentDimension      = mReplayPlayer->getDimensionId();
    auto const targetDimension       = DimensionType{mSnapshotContexts[selectedReader].dimensionId};
    bool const changesDimension      = currentDimension != targetDimension;
    bool       crossesForcedSnapshot = false;
    if (selectedReader != mReaderIndex) {
        size_t const firstReader = std::min(selectedReader, mReaderIndex);
        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
        size_t       readerIndex = 0;
        for (auto const& [_, chunkMeta] : mMeta.chunks) {
            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                crossesForcedSnapshot = true;
                break;
            }
            ++readerIndex;
        }
    }
    bool const followRecordedPlayer = changesDimension || crossesForcedSnapshot;
    bool const forceExportSnapshot  = exportSeek && mExportTimelinePhase == ReplayExportTimelinePhase::Initializing
                                  && (mExportForceSnapshotOnSeek || selectedReader != mReaderIndex);
    if (targetTick >= mCurrentTick && !followRecordedPlayer && !forceExportSnapshot) {
        auto const* landing    = recordedScreenOpenAt(targetTick);
        bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
        if (!sameScreen) {
            closeScreenPreview("seek");
            if (!mScreenPreview) popReplayScreen();
        }
        if (exportSeek) mSnapMovementDuringSeek = mExportTimelinePhase == ReplayExportTimelinePhase::Initializing;
        getLogger().debug(
            "Fast-forwarding replay from tick {} to tick {} without reloading snapshots",
            mCurrentTick,
            targetTick
        );
        rebindReplaySubject();
        publishCompatSnapshot();
        return;
    }

    if (forceExportSnapshot) {
        getLogger().debug(
            "Rebuilding replay snapshot for export initialization at tick {} (snapshotTick={})",
            targetTick,
            selectedStart
        );
    }

    // A reloaded world keeps the particles of the place it left, so they are dropped even when the landing ticks
    // nothing. The same interval does not close: the screen stays until the landing tick leaves it.
    auto const* landing    = recordedScreenOpenAt(targetTick);
    bool const  sameScreen = mScreenPreview && landing && mScreenPreview->shows(*landing);
    if (changesDimension || forceExportSnapshot || !sameScreen) {
        closeScreenPreview("seek");
        if (!mScreenPreview) popReplayScreen();
    }
    mSeekParticlesStale = true;
    mReaderIndex        = selectedReader;
    mCurrentTick        = selectedStart;
    integration::setCompatReplayClock(mCurrentTick, true);
    applySnapshot(*mReaders[mReaderIndex], followRecordedPlayer);
    publishCompatSnapshot();
    getLogger()
        .debug("Seeking replay to tick {} from snapshot {} at tick {}", targetTick, selectedReader, selectedStart);
}

void ReplaySession::tick() {
    if (!mActive) return;
    ++mSessionTickSerial;
    try {
        CompatSnapshotGuard compatScope{*this};
        if (!mReplayWorldJoined || !mNetworkHandler || !refreshReplayPlayer()) return;
        // The level stays live on every early return; only a settled pause or slow-motion gap freezes it.
        struct LevelFreezeScope {
            ReplaySession& session;
            bool           freeze{};
            ~LevelFreezeScope() { session.syncLevelSimPause(freeze); }
        } levelFreeze{*this};
        // First-person keeps the observer camera offset stable.
        forceFirstPersonCamera();
        enforceReplayWorldTime();
        primePausedWeatherRenderer();
        updateScreenPreview();
        syncFollowedPlayerHud();

        if (mPendingSnapshotApply) {
            if (mPendingReplayDimension) return;
            if ((mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                return;
            }
            auto pending = *mPendingSnapshotApply;
            mPendingSnapshotApply.reset();
            if (pending.readerIndex >= mReaders.size()) {
                throw std::runtime_error("Pending replay snapshot index is out of range");
            }
            if (pending.dimensionGeneration != 0 && pending.dimensionGeneration != mCompletedDimensionGeneration) {
                throw std::runtime_error("Pending replay snapshot does not match the completed dimension transition");
            }
            applySnapshot(*mReaders[pending.readerIndex], pending.followRecordedPlayer, pending.serverPlayerRelocated);
            return;
        }

        if (mPendingReplayDimension) return;

        if (!mWorldReady) {
            onWorldReady();
            return;
        }
        // An interactive seek holds the frame frozen until it lands, so its chunks drain under the seek's frame budget
        // instead of the per-tick playback budget. Both injections below share one deadline.
        std::optional<std::chrono::steady_clock::time_point> seekFrameDeadline;
        auto const injectionDeadline = [&]() -> std::optional<std::chrono::steady_clock::time_point> {
            if (mExportSeekRequested || mExportTimelinePhase != ReplayExportTimelinePhase::Inactive
                || mSeekTargetTick < 0) {
                return std::nullopt;
            }
            if (!seekFrameDeadline) seekFrameDeadline = std::chrono::steady_clock::now() + SeekFrameBudget;
            return seekFrameDeadline;
        };
        if (mChunkInjectionPending) {
            if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive
                && mSeekTargetTick >= 0 && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
                (void)tryRedirectSeekInPlace(true);
            }
            bool const snapshotEntitiesFinishing =
                mApplyingChunkSnapshot || mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList;
            if (!tryFinishChunkInjection(injectionDeadline())) {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                // A timeline batch keeps loading under the per-tick budget while playback goes on.
                if (chunkInjectionHoldsReplay()) return;
            } else {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                // Yielding the tick that dispatches snapshot entities lets the client rebuild players/actors before
                // catch-up.
                if (snapshotEntitiesFinishing) return;
            }
        }

        if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick >= 0
            && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
            (void)tryRedirectSeekInPlace(false);
        }

        auto const pendingRequestedSeek = mRequestedSeekTick.load(std::memory_order_acquire);
        if (hasPendingReplayReaderBoundary() && pendingRequestedSeek < 0) {
            if (nextReaderForcesSnapshot()
                && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                return;
            }
            bool const stopAtEnd = mExportTimelinePhase == ReplayExportTimelinePhase::Inactive && mSeekTargetTick < 0;
            (void)advanceReplayReader(stopAtEnd);
            if (chunkInjectionHoldsReplay() || mPendingSnapshotApply || mPendingReplayDimension) return;
        }

        if (pendingRequestedSeek >= 0
            && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)) {
            bool keepOpenForSameScreenFastForward = false;
            if (!mReaders.empty()) {
                int const clampedSeek    = mExportSeekRequested ? std::clamp(pendingRequestedSeek, 0, getTotalTicks())
                                                                : previewWorldTargetTick(pendingRequestedSeek);
                size_t    selectedReader = mReaders.size() - 1;
                int       chunkStart     = 0;
                size_t    chunkIndex     = 0;
                for (auto const& [_, chunkMeta] : mMeta.chunks) {
                    int const chunkEnd = chunkStart + std::max(0, chunkMeta.duration);
                    if (clampedSeek < chunkEnd || chunkIndex + 1 == mReaders.size()) {
                        selectedReader = chunkIndex;
                        break;
                    }
                    chunkStart = chunkEnd;
                    ++chunkIndex;
                }
                if (selectedReader < mSnapshotContexts.size()) {
                    bool const changesDimension =
                        mReplayPlayer->getDimensionId() != DimensionType{mSnapshotContexts[selectedReader].dimensionId};
                    bool crossesForcedSnapshot = false;
                    if (selectedReader != mReaderIndex) {
                        size_t const firstReader = std::min(selectedReader, mReaderIndex);
                        size_t const lastReader  = std::max(selectedReader, mReaderIndex);
                        size_t       readerIndex = 0;
                        for (auto const& [_, chunkMeta] : mMeta.chunks) {
                            if (readerIndex > firstReader && readerIndex <= lastReader && chunkMeta.forcePlaySnapshot) {
                                crossesForcedSnapshot = true;
                                break;
                            }
                            ++readerIndex;
                        }
                    }
                    bool const followRecordedPlayer = changesDimension || crossesForcedSnapshot;
                    bool const forceExportSnapshot  = mExportSeekRequested
                                                  && mExportTimelinePhase == ReplayExportTimelinePhase::Initializing
                                                  && (mExportForceSnapshotOnSeek || selectedReader != mReaderIndex);
                    bool const fastForward =
                        clampedSeek >= mCurrentTick && !followRecordedPlayer && !forceExportSnapshot;
                    auto const* landing              = recordedScreenOpenAt(clampedSeek);
                    bool const  sameScreen           = mScreenPreview && landing && mScreenPreview->shows(*landing);
                    keepOpenForSameScreenFastForward = fastForward && sameScreen;
                }
            }
            if (!keepOpenForSameScreenFastForward) {
                if (!ensureReplayScreenClosedForMutation("seek")) return;
            } else {
                mScreenCloseWaitTicks = 0;
                mWaitingForScreenClose.store(false, std::memory_order_release);
            }
        }

        // A seek may reload a snapshot, which needs the streaming batch to land first; the gate above waits for it.
        int const requestedSeek =
            mChunkInjectionPending ? -1 : mRequestedSeekTick.exchange(-1, std::memory_order_acq_rel);
        if (requestedSeek >= 0) {
            mResumeAfterFreezeSeek = false;
            if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive) {
                mPreviewPlayheadTick = std::clamp(requestedSeek, 0, getTotalTicks());
                beginSeek(previewWorldTargetTick(mPreviewPlayheadTick));
            } else {
                beginSeek(requestedSeek);
            }
            if (mPendingSnapshotApply || mPendingReplayDimension) return;
        }
        if (mPendingSnapshotApply || mPendingReplayDimension) return;
        // A seek cleared from outside, such as by an export, leaves nothing to land the held chunks.
        if (mSeekChunksDeferred && mSeekTargetTick < 0) {
            flushSeekChunks();
            if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
        }
        // Start snapshot chunk injection on the same tick; if snapshot entities finish here, yield 1 tick so the
        // client can rebuild newly spawned players/actors before catch-up resumes. A streaming batch already had its
        // budget for this tick above.
        if (chunkInjectionHoldsReplay()) {
            bool const snapshotEntitiesFinishing =
                mApplyingChunkSnapshot || mSnapshotGamePacketPhase == SnapshotGamePacketPhase::WaitingAfterPlayerList;
            if (!tryFinishChunkInjection(injectionDeadline())) {
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                return;
            }
            if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
            if (snapshotEntitiesFinishing) return;
        }

        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        refreshReplayEntityList();

        if (mSeekTargetTick >= 0) {
            if (!mChunkInjectionPending) syncSeekObserver();
            auto const catchUpStart     = std::chrono::steady_clock::now();
            auto const budget           = mExportSeekRequested ? SeekCatchUpBudget : SeekFrameBudget;
            auto const deadline         = catchUpStart + budget;
            bool       advancedThisCall = false;
            while (mCurrentTick < mSeekTargetTick) {
                if (!mExportSeekRequested && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive
                    && mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
                    if (!tryRedirectSeekInPlace(false) || mCurrentTick >= mSeekTargetTick) break;
                }
                // Draining here instead of returning keeps the rest of this client tick usable for replay.
                if (mChunkInjectionPending) {
                    auto const injectDeadline =
                        mExportSeekRequested
                            ? deadline
                            : std::min(deadline, std::chrono::steady_clock::now() + OuterChunkInjectionBudget * 4);
                    if (!tryFinishChunkInjection(injectDeadline)) {
                        if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                        break;
                    }
                    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                }
                if (mPendingSnapshotApply || mPendingReplayDimension) break;
                // The terrain loaded so far is the landing's base, so it lands once as the window opens. Chunks sent
                // inside the window stay held for the final flush instead of each stopping catch-up for a frame.
                if (!mSeekWindowEntered && mCurrentTick >= mSeekTargetTick - SeekParticleWindowTicks) {
                    // The flush and the plan after it each take about a frame's budget, so a frame already half spent
                    // leaves them to the next one.
                    auto const halfSpent = [&] {
                        return std::chrono::steady_clock::now() - catchUpStart >= budget / 2;
                    };
                    if (mSeekChunksDeferred && advancedThisCall && !mExportSeekRequested && halfSpent()) break;
                    mSeekWindowEntered = true;
                    if (mSeekChunksDeferred) {
                        flushSeekChunks();
                        if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                        if (!mExportSeekRequested && halfSpent()) break;
                        continue;
                    }
                }
                bool const bulkCatchUp = isInSeekBulkCatchUp();
                if (!bulkCatchUp) {
                    if (!mDeferredSeekEntityMoves.empty() && !flushDeferredSeekEntityMoves()) {
                        throw std::runtime_error("Unable to apply deferred replay entity movements");
                    }
                    restoreAfterSeekBulkCatchUp(false);
                    refreshReplayPlayerRoster();
                    refreshReplaySubjectBinding();
                    syncSeekObserver();
                }
                // A tick resumed after its entity's chunks landed already ticked the level the first time through.
                bool const resumingTick = std::exchange(mSeekTickResuming, false);
                // Export seeks keep the clear at the landing frame so their first frames stay unchanged.
                bool const inParticleWindow =
                    !mExportSeekRequested && mCurrentTick >= mSeekTargetTick - SeekParticleWindowTicks;
                if (inParticleWindow) {
                    if (!mSeekParticlesCleared) {
                        mSeekParticlesCleared = true;
                        // Ticks skipped before the window left their particle events piled up at age zero.
                        if (mSeekParticlesStale) {
                            clearReplayParticles();
                            mSeekParticlesStale = false;
                        }
                        // A paused level would tick its particles as frozen.
                        syncLevelSimPause(false);
                    }
                    // Like normal playback the level ticks before each replay tick, so the landing is not aged past it.
                    if (!resumingTick) {
                        if (runtime::runNativeLevelTick()) ageReplayParticles();
                        else mSeekParticlesStale = true;
                    }
                } else {
                    mSeekParticlesStale = true;
                }
                if (!advanceReplayTick(false)) {
                    getLogger().warn("Replay ended at tick {} while seeking to tick {}", mCurrentTick, mSeekTargetTick);
                    flushSeekChunks();
                    if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                    if (mChunkInjectionPending) {
                        mSeekTargetTick = mCurrentTick;
                        return;
                    }
                    finishSeek();
                    return;
                }
                if (hasPendingReplayReaderBoundary()) break;
                advancedThisCall = true;
                if (std::chrono::steady_clock::now() >= deadline) break;
            }

            if (mCurrentTick >= mSeekTargetTick) {
                flushSeekChunks();
                if (mReplayFailed) throw std::runtime_error("Unable to apply replay chunks");
                if (mChunkInjectionPending) return;
                getLogger().debug("Replay seek completed at tick {}", mCurrentTick);
                finishSeek();
                // The next level tick runs before the next replay tick, so a paused landing is frozen from here.
                levelFreeze.freeze = mIsPaused && mExportTimelinePhase == ReplayExportTimelinePhase::Inactive;
            }
            return;
        }

        if (mExportTimelinePhase == ReplayExportTimelinePhase::Continuous) {
            if (mCurrentTick > mExportTargetTick) {
                throw std::runtime_error("Continuous export replay tick moved past its frame target");
            }
            if (mCurrentTick < mExportTargetTick) {
                if (!advanceReplayTick(false)) {
                    throw std::runtime_error("Replay ended before the continuous export frame target");
                }
                refreshReplayEntityList();
            }
            return;
        }

        bool const exportActive = mExportTimelinePhase != ReplayExportTimelinePhase::Inactive;
        if (!exportActive) {
            int const desiredWorldTick = previewWorldTargetTick(mPreviewPlayheadTick);
            if (mCurrentTick != desiredWorldTick && !mChunkInjectionPending && !mPendingSnapshotApply
                && !mPendingReplayDimension && !hasPendingReplayReaderBoundary()) {
                mResumeAfterFreezeSeek = !mIsPaused;
                beginSeek(desiredWorldTick);
                return;
            }
        }
        if (mIsPaused) {
            // Like every other wait for chunks, a streaming batch keeps the level live until it lands.
            levelFreeze.freeze = !exportActive && !mChunkInjectionPending;
            holdItemUseBetweenTicks();
            return;
        }
        float const speed         = effectivePlaybackSpeed();
        mPlaybackTickAccumulator += speed;
        int const ticksToAdvance  = static_cast<int>(mPlaybackTickAccumulator);
        mPlaybackTickAccumulator -= static_cast<float>(ticksToAdvance);
        auto const freezeTrack    = previewFreezeTrackCopy();
        bool const hasFreeze      = !exportActive && keyframe::hasActiveFreezeTrack(freezeTrack);
        if (!hasFreeze) {
            if (ticksToAdvance == 0) holdItemUseBetweenTicks();
            for (int tick = 0; tick < ticksToAdvance && !chunkInjectionHoldsReplay() && !mPendingSnapshotApply
                               && !mPendingReplayDimension && !hasPendingReplayReaderBoundary();
                 ++tick) {
                int const before = mCurrentTick;
                syncPreviewObserverForTick(before + 1);
                if (!advanceReplayTick(true)) break;
                if (mCurrentTick != before) {
                    mPreviewPlayheadTick = mCurrentTick;
                    markReplayTickAdvanced();
                }
            }
            // The next client tick runs before its replay tick, so freeze it only when that replay tick will not
            // advance.
            bool const settled = !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension;
            levelFreeze.freeze = settled && !exportActive && mPlaybackTickAccumulator + speed < 1.0f;
        } else {
            bool      worldAdvanced = false;
            int const totalTicks    = getTotalTicks();
            for (int tick = 0; tick < ticksToAdvance && !chunkInjectionHoldsReplay() && !mPendingSnapshotApply
                               && !mPendingReplayDimension && !hasPendingReplayReaderBoundary();
                 ++tick) {
                if (mPreviewPlayheadTick >= totalTicks
                    && previewWorldTargetTick(mPreviewPlayheadTick) == mCurrentTick) {
                    mIsPaused                = true;
                    mPlaybackTickAccumulator = 0.0f;
                    mFrozenPreviewPartial.store(0.0f, std::memory_order_release);
                    getLogger().debug("Replay finished and paused at tick {}", mPreviewPlayheadTick);
                    break;
                }
                int const nextPlayhead  = mPreviewPlayheadTick + 1;
                int const nextWorldTick = previewWorldTargetTick(nextPlayhead);
                syncPreviewObserverForTick(nextPlayhead);
                if (nextWorldTick == mCurrentTick) {
                    mPreviewPlayheadTick = nextPlayhead;
                    markReplayTickAdvanced();
                    continue;
                }
                if (nextWorldTick == mCurrentTick + 1) {
                    int const before = mCurrentTick;
                    if (!advanceReplayTick(true)) break;
                    if (mCurrentTick != before) {
                        mPreviewPlayheadTick = nextPlayhead;
                        markReplayTickAdvanced();
                        worldAdvanced = true;
                    }
                    continue;
                }
                // The jump may reload a snapshot, so it waits for the streaming batch to land.
                if (mChunkInjectionPending) break;
                mPreviewPlayheadTick   = nextPlayhead;
                mResumeAfterFreezeSeek = true;
                beginSeek(nextWorldTick);
                if (mPendingSnapshotApply || mPendingReplayDimension) return;
                break;
            }
            if (!worldAdvanced) holdItemUseBetweenTicks();
            auto const freezeNow =
                keyframe::evaluateFreezeAt(freezeTrack, static_cast<long double>(mPreviewPlayheadTick));
            bool const settled = !mChunkInjectionPending && !mPendingSnapshotApply && !mPendingReplayDimension;
            levelFreeze.freeze =
                settled && (freezeNow.worldFrozen || (!worldAdvanced && mPlaybackTickAccumulator + speed < 1.0f));
        }
    } catch (std::exception const& e) {
        getLogger().error("Replay session failed: {}", e.what());
        stop();
    }
}

void ReplaySession::updateControlPlane() {
    mClientThreadId.store(std::this_thread::get_id(), std::memory_order_release);
    if (mStopRequested.exchange(false, std::memory_order_acq_rel)) {
        if (mActive) stop();
        return;
    }
    processPendingBlockPick();
    if (!mActive || !mReplayWorldJoined || !mPendingReplayDimension) return;

    try {
        CompatSnapshotGuard compatScope{*this};
        auto                request = mDimensionTransitionRequest;
        if (!request) throw std::runtime_error("Replay dimension transition lost its server request");

        if (mRequestedSeekTick.load(std::memory_order_acquire) >= 0) {
            auto expected = DimensionTransitionStatus::Pending;
            if (request->status.compare_exchange_strong(
                    expected,
                    DimensionTransitionStatus::Cancelled,
                    std::memory_order_acq_rel,
                    std::memory_order_acquire
                )) {
                mPendingSnapshotApply.reset();
                mPendingReplayDimension.reset();
                mDimensionTransitionPending.store(false, std::memory_order_release);
                mDimensionTransitionRequest.reset();
                mDimensionTransitionStartedAt      = {};
                mDimensionTransitionSettledUpdates = 0;
                mSeekTargetTick                    = -1;
                mExportSeekRequested               = false;
                mSnapMovementDuringSeek            = false;
                mDeferredSeekEntityMoves.clear();
                mSeekBulkCatchUpDirty = false;
                if (!mChunkInjectionPending) resetDimensionScopedReplayState();
                (void)refreshReplayPlayer();
                return;
            }
        }

        processPendingDimensionTransition();
    } catch (std::exception const& e) {
        getLogger().error("Replay control plane failed: {}", e.what());
        mReplayFailed = true;
        stop();
    } catch (...) {
        getLogger().error("Replay control plane failed");
        mReplayFailed = true;
        stop();
    }
}

bool ReplaySession::init(std::filesystem::path filePath) {
    auto path       = filePath.string();
    int  errorCode  = 0;
    auto rawArchive = zip_open(path.c_str(), ZIP_RDONLY, &errorCode);
    if (!rawArchive) {
        getLogger().error("Unable to open replay archive: {}", filePath);
        return false;
    }
    std::unique_ptr<zip_t, decltype(&zip_close)> archive(rawArchive, &zip_close);

    auto metadata = detail::readArchiveEntry(archive.get(), "metadata.json");
    if (!metadata) {
        getLogger().error("Replay archive does not contain metadata.json");
        return false;
    }

    mMeta                        = PlaybackMeta::fromJson(*metadata);
    auto const compatibilityMode = mMeta.compatibilityWithRuntime();
    if (compatibilityMode == core::format::ReplayCompatibilityMode::Incompatible) {
        getLogger().error(
            "Replay archive is incompatible with runtime (schema={} runtimeSchema={}, protocol={} runtimeProtocol={}, "
            "gameVersion={})",
            mMeta.schemaVersion,
            PlaybackMeta::SchemaVersion,
            mMeta.protocolVersion,
            PlaybackMeta::currentProtocolVersion(),
            mMeta.gameVersion.empty() ? "unknown" : mMeta.gameVersion
        );
        return false;
    }
    if (mMeta.chunks.empty()) {
        getLogger().error("Replay archive does not contain replay chunks");
        return false;
    }
    mCompatibilityMode     = compatibilityMode;
    mUsingPersistentChunks = isCrossVersionMode() && mMeta.storageVersion > 0;
    {
        std::scoped_lock lock(mCompatibilityMutex);
        mCompatibilityReport      = {};
        mCompatibilityReport.mode = compatibilityMode;
        mRecordedGameVersion      = mMeta.gameVersion;
    }
    auto const unknownPolicy = core::format::unknownFramePolicyFor(compatibilityMode);
    if (isCrossVersionMode()) {
        getLogger().info(
            "Opening replay in cross-version mode={} (recorded={}, protocol={}, storageVersion={}, "
            "runtime={}, runtimeProtocol={}, persistentChunks={})",
            core::format::compatibilityModeName(compatibilityMode),
            mMeta.gameVersion.empty() ? "unknown" : mMeta.gameVersion,
            mMeta.protocolVersion,
            mMeta.storageVersion,
            PlaybackMeta::currentGameVersion(),
            PlaybackMeta::currentProtocolVersion(),
            mUsingPersistentChunks
        );
    }
    mReaders.clear();
    mSnapshotContexts.clear();
    mDimensionTransitionTicks.clear();
    mChunkPackets.clear();
    mSubChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mSubChunkPacketMetaCache.clear();
    mMemorySoundCache.clear();
    mMemorySoundSlot = 0;
    mInlineLevelChunkPacketIndices.clear();
    mInlineSubChunkPacketIndices.clear();

    int64_t chunkStartTick = 0;
    for (auto const& [chunkName, chunkMeta] : mMeta.chunks) {
        auto chunk = detail::readArchiveEntry(archive.get(), chunkName);
        if (!chunk) {
            getLogger().error("Replay archive does not contain {}", chunkName);
            return false;
        }
        auto reader = std::make_unique<ReplayReader>(*chunk);
        reader->setUnknownFramePolicy(unknownPolicy);
        auto context          = reader->readSnapshotContext();
        auto recordTransition = [&](int64_t transitionTick) {
            if (transitionTick >= 0 && transitionTick <= std::max(0, mMeta.totalTicks)
                && transitionTick <= std::numeric_limits<int>::max()) {
                mDimensionTransitionTicks.emplace_back(static_cast<int>(transitionTick));
            }
        };
        // A dimension change rotates the chunk instead of leaving a packet, so the contexts are the authority.
        if (!mSnapshotContexts.empty() && mSnapshotContexts.back().dimensionId != context.dimensionId) {
            recordTransition(chunkStartTick - 1);
        }
        for (int offset : reader->readDimensionTransitionTickOffsets()) {
            recordTransition(chunkStartTick + static_cast<int64_t>(offset));
        }
        if (uint32_t const dropped = reader->takeDroppedUnknownFrames(); dropped != 0) {
            recordDroppedFrames(dropped);
        }
        mReaders.emplace_back(std::move(reader));
        mSnapshotContexts.emplace_back(context);
        chunkStartTick += std::max(0, chunkMeta.duration);
    }
    std::sort(mDimensionTransitionTicks.begin(), mDimensionTransitionTicks.end());
    mDimensionTransitionTicks.erase(
        std::unique(mDimensionTransitionTicks.begin(), mDimensionTransitionTicks.end()),
        mDimensionTransitionTicks.end()
    );
    for (int cacheIndex = 0;; ++cacheIndex) {
        auto entryName = "level_chunk_caches/" + std::to_string(cacheIndex) + ".bin";
        if (zip_name_locate(archive.get(), entryName.c_str(), 0) < 0) break;

        auto cache = detail::readArchiveEntry(archive.get(), entryName);
        if (!cache || !appendChunkCache(*cache, mChunkPackets)) {
            getLogger().error("Unable to read replay chunk cache {}", entryName);
            return false;
        }
    }
    for (int cacheIndex = 0;; ++cacheIndex) {
        auto entryName = "sub_chunk_caches/" + std::to_string(cacheIndex) + ".bin";
        if (zip_name_locate(archive.get(), entryName.c_str(), 0) < 0) break;

        auto cache = detail::readArchiveEntry(archive.get(), entryName);
        if (!cache || !appendChunkCache(*cache, mSubChunkPackets)) {
            getLogger().error("Unable to read replay subchunk cache {}", entryName);
            return false;
        }
    }

    mReplayFilePath = std::move(filePath);
    mClientThreadId.store(std::thread::id{}, std::memory_order_release);
    clearBlockPickState();
    mCurrentTick               = 0;
    mPreviewPlayheadTick       = 0;
    mResumeAfterFreezeSeek     = false;
    mReaderIndex               = 0;
    mSeekTargetTick            = -1;
    mExportSeekRequested       = false;
    mSnapMovementDuringSeek    = false;
    mExportTimelinePhase       = ReplayExportTimelinePhase::Inactive;
    mExportTargetTick          = -1;
    mExportForceSnapshotOnSeek = false;
    mPlaybackSpeed             = 1.0f;
    mClipSpeedScale            = 1.0f;
    mPlaybackTickAccumulator   = 0.0f;
    mReplayTime.reset();
    mPendingReplayDimension.reset();
    mDimensionTransitionPending.store(false, std::memory_order_release);
    mPendingSnapshotApply.reset();
    mDimensionTransitionRequest.reset();
    mDimensionTransitionSettledUpdates = 0;
    mDimensionTransitionGeneration     = 0;
    mCompletedDimensionGeneration      = 0;
    mDimensionTransitionStartedAt      = {};
    mRequestedSeekTick.store(-1, std::memory_order_relaxed);
    mReplayWorldJoined.store(false, std::memory_order_release);
    mAllowedServerSubTicks.store(0, std::memory_order_release);
    mWorldReady                  = false;
    mReplayFailed                = false;
    mSkippedCustomPacketWarnings = 0;
    mIsPaused                    = true;
    mStopRequested.store(false, std::memory_order_relaxed);
    mInjectingPacket.store(nullptr, std::memory_order_release);
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mReplayDimension.store(nullptr, std::memory_order_release);
    mInitialSnapshotApplied = false;
    mChunkInjectionPending  = false;
    mDimensionEntryChunks   = false;
    clearSeekChunkDeferral();
    mDeferredSeekEntityMoves.clear();
    mSeekBulkCatchUpDirty    = false;
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;
    restoreObserverSkin();
    mReplayPlayer = nullptr;
    {
        std::scoped_lock lock(mPendingLevelChunksMutex);
        mPendingLevelChunks.clear();
        mCompletedLevelChunkPositions.clear();
        mNewlyCompletedLevelChunkPositions.clear();
        mRetainedReplayChunks.clear();
    }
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
    mPendingLevelChunkIndices.clear();
    mPendingSubChunkIndices.clear();
    mPendingSubChunkPackets.clear();
    clearSubChunkReadiness();
    mPendingSnapshotLocalPlayer.reset();
    mPendingSnapshotGamePackets.clear();
    mAppliedConfigurationPackets.clear();
    mAppliedSnapshotConfigReaderIndex.reset();
    mSnapshotConfigDirty              = true;
    mSkipCurrentSnapshotConfigPackets = false;
    mFlushingSnapshotGamePackets      = false;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mRecordedLocalPlayerId.reset();
    gReplayHandBobTick.clear();
    gReplayWalkAnimState.clear();
    gReplayHotbars.clear();
    clearReplayPlayers(true);
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    visuals::clearReplayEntityPoses();
    mReplayObjectiveNames.clear();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mApplyingChunkSnapshot      = false;
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionStartedAt    = {};
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    mActionRegistry.resetAll();
    clearNetworkContext();
    return true;
}

bool ReplaySession::sendRecordedTickPacket() {
    if (!mActive || !mWorldReady || mIsPaused) return false;

    return advanceReplayTick(true);
}

bool ReplaySession::hasPendingReplayReaderBoundary() const {
    return mReaderIndex < mReaders.size() && !mReaders[mReaderIndex]->hasRemainingActions();
}

bool ReplaySession::nextReaderForcesSnapshot() const {
    if (mReaderIndex + 1 >= mReaders.size()) return false;
    auto chunkMeta = mMeta.chunks.begin();
    std::advance(chunkMeta, static_cast<std::ptrdiff_t>(mReaderIndex + 1));
    return chunkMeta->second.forcePlaySnapshot;
}

bool ReplaySession::advanceReplayReader(bool stopAtEnd) {
    drainReaderDroppedFrames();
    ++mReaderIndex;
    if (mReaderIndex >= mReaders.size()) {
        if (stopAtEnd) {
            mIsPaused                = true;
            mPlaybackTickAccumulator = 0.0f;
            getLogger().debug("Replay finished and paused at tick {}", mCurrentTick);
        }
        return false;
    }

    auto chunkMeta = mMeta.chunks.begin();
    std::advance(chunkMeta, static_cast<std::ptrdiff_t>(mReaderIndex));
    if (chunkMeta->second.forcePlaySnapshot) {
        applySnapshot(*mReaders[mReaderIndex], false);
    } else {
        mChunkModChannels.clear();
        for (auto& entry : mReaders[mReaderIndex]->readSnapshotModChannelDict()) {
            uint16_t const id = entry.channelId;
            mChunkModChannels.insert_or_assign(id, std::move(entry));
        }
        mReaders[mReaderIndex]->resetToStart();
    }
    drainReaderDroppedFrames();
    if (mReplayFailed) throw std::runtime_error("Unable to apply a replay action");
    return true;
}

bool ReplaySession::advanceReplayTick(bool stopAtEnd) {
    if (!mActive || !mWorldReady) return false;

    int const startingTick = mCurrentTick;
    while (mActive && mCurrentTick == startingTick) {
        if (mReaderIndex >= mReaders.size()) {
            drainReaderDroppedFrames();
            if (stopAtEnd) {
                mIsPaused                = true;
                mPlaybackTickAccumulator = 0.0f;
                getLogger().debug("Replay finished and paused at tick {}", mCurrentTick);
            }
            return false;
        }

        auto& reader = mReaders[mReaderIndex];
        if (!reader->handleNextAction(*this)) {
            if (nextReaderForcesSnapshot()
                && (mScreenPreview || hasPoppableReplayScreenOpen() || mScreenCloseWaitTicks > 0)
                && !ensureReplayScreenClosedForMutation("snapshot")) {
                drainReaderDroppedFrames();
                return true;
            }
            return advanceReplayReader(stopAtEnd);
        }

        if (mPendingReplayDimension) {
            drainReaderDroppedFrames();
            return true;
        }
        // The rest of the tick resumes from the same action once the batch an entity needs has landed.
        if (mSeekTickInterrupted) {
            drainReaderDroppedFrames();
            return true;
        }

        if (mReplayFailed) {
            drainReaderDroppedFrames();
            throw std::runtime_error("Unable to apply a replay action");
        }
    }
    drainReaderDroppedFrames();
    if (mActive && mReplayPlayer) {
        auto&      level       = mReplayPlayer->getLevel();
        bool const bulkCatchUp = isInSeekBulkCatchUp();
        if (!mHeldItemUse.empty()) mHeldItemUse.clear();
        for (auto const& id : mRecordedPlayerIds) {
            auto* actor = level.fetchEntity(id, false);
            if (!actor || !actor->isPlayer()) continue;
            tickReplayItemUse(*actor);
            if (bulkCatchUp) continue;
            if (auto inUse = actor->getEntityContext().tryGetComponent<ItemInUseComponent>()) {
                int const duration = inUse->mDuration;
                mHeldItemUse[id]   = {static_cast<void const*>(inUse->mItem.get().get()), duration};
            }
        }
    }
    return true;
}

// The native pause flag stops animation and particle updates; the replay drives entity state itself.
void ReplaySession::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze || !mReplayPlayer) return;
    mReplayPlayer->getLevel().setSimPaused(freeze);
    mLevelSimFrozen = freeze;
}

// The native pause flag leaves item-use ticking alone, which runs the use animation on between replay ticks.
void ReplaySession::holdItemUseBetweenTicks() {
    if (!mReplayPlayer) return;
    auto& level = mReplayPlayer->getLevel();
    for (auto const& id : mRecordedPlayerIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || !actor->isPlayer()) continue;
        auto inUse = actor->getEntityContext().tryGetComponent<ItemInUseComponent>();
        if (!inUse) {
            mHeldItemUse.erase(id);
            continue;
        }
        int&        duration = inUse->mDuration;
        void const* item     = static_cast<void const*>(inUse->mItem.get().get());
        auto const  held     = mHeldItemUse.find(id);
        // A new item or a snapshot-reloaded use has no tick to hold yet; take its current state as the baseline.
        if (held == mHeldItemUse.end() || held->second.item != item || duration > held->second.duration) {
            mHeldItemUse[id] = {item, duration};
            continue;
        }
        if (duration < held->second.duration) duration = held->second.duration;
    }
}

} // namespace playback::replay
