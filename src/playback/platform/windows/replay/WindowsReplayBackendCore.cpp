#include "playback/platform/windows/replay/WindowsReplayBackendInternal.h"

#include "playback/audio/MemorySoundHooks.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayPacketPolicy.h"
#include "playback/editor/graphics/CameraRenderHooks.h"
#include "playback/editor/graphics/SeekFreezeHooks.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/game/Services.h"
#include "playback/integration/CompatClock.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/runtime/ClientTickHooks.h"
#include "playback/visuals/ReplayEntityInterpolator.h"
#include "playback/visuals/ReplayEntityVisibility.h"
#include "playback/visuals/ReplayHudHooks.h"
#include "playback/visuals/ReplayHudVisibility.h"
#include "playback/visuals/ReplayWorldEnvHooks.h"
#include "playback/visuals/ReplayWorldEnvState.h"

#include "mc/client/game/ClientInstance.h"
#include "mc/client/network/LegacyClientNetworkHandler.h"
#include "mc/client/particle/ParticleEngine.h"
#include "mc/client/particlesystem/particle/ParticleSystemEngine.h"
#include "mc/client/player/LocalPlayer.h"
#include "mc/client/renderer/game/LevelRenderer.h"
#include "mc/entity/components/ItemInUseComponent.h"
#include "mc/entity/components/ItemInUseTicksDuringMovementComponent.h"
#include "mc/network/packet/ResourcePackStackPacket.h"
#include "mc/network/packet/ResourcePacksInfoPacket.h"
#include "mc/network/packet/StartGamePacket.h"
#include "mc/world/actor/ActorFlags.h"
#include "mc/world/actor/player/SerializedSkinRef.h"
#include "mc/world/level/Level.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace playback::platform::windows::replay {

namespace {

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

WindowsReplayBackend::WindowsReplayBackend()
: mWorldEnvironment(makeWorldEnvironment(*this)),
  mEnvironment(*mWorldEnvironment),
  mReplayHotbars(std::make_unique<ReplayHotbarStore>()) {}

WindowsReplayBackend::~WindowsReplayBackend() = default;

void WindowsReplayBackend::bindSession(ports::IReplaySession* session, core::replay::ReplayEngine* engine) noexcept {
    mSession = session;
    mEngine  = engine;
}

ports::ReplayBackendCapabilities WindowsReplayBackend::capabilities() const noexcept {
    return ports::ReplayBackendCapabilities{
        .supportsLiveWorld        = true,
        .supportsSeekFreeze       = editor::graphics::isSeekFreezeHooked(),
        .supportsDimensionChange  = true,
        .supportsPersistentChunks = true,
        .supportsResourcePacks    = true,
        .supportsMemoryAudio      = audio::isMemorySoundHooked(),
        .supportsModData          = true,
        .supportsScreenPreview    = true,
        .supportsBlockRaycast     = true,
        .supportsAsyncWorldReload = true,
        .usesClientTickLoop       = true,
        .ownsNativeObserverCamera = true,
        .ownsNativeEntityRoster   = true,
        .supportsCameraRoll       = editor::graphics::isCameraRenderHooked(),
        .supportsHideParticles    = visuals::isReplayParticleHideHooked(),
        .supportsSolidSky         = visuals::isPcSolidSkyRendererSupported(),
    };
}

void WindowsReplayBackend::setUsingPersistentChunks(bool enabled) { mUsingPersistentChunks = enabled; }

ports::ServerResourcePackStatus WindowsReplayBackend::serverResourcePackStatus() const noexcept {
    return mServerResourcePackStatus.load(std::memory_order_acquire);
}

bool WindowsReplayBackend::onArchiveOpened(ports::ReplayArchiveContext const& context, std::string* error) {
    (void)error;
    mReplayFilePath        = context.filePath;
    mMeta                  = context.meta;
    mCompatibilityMode     = context.compatibilityReport.mode;
    mUsingPersistentChunks = context.usingPersistentChunks;
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::None, std::memory_order_release);
    mSnapshotContexts     = context.snapshotContexts;
    mInitialConfigPackets = context.initialConfigPackets;
    mActiveSnapshotContext.reset();
    {
        std::scoped_lock lock(mCompatibilityMutex);
        mCompatibilityReport = context.compatibilityReport;
        mDroppedFrames       = 0;
        mDroppedPackets      = 0;
        mDroppedBlocks       = 0;
        mDroppedEntities     = 0;
        mDroppedItems        = 0;
    }

    mCurrentTick            = 0;
    mActiveChunkIndex       = 0;
    mSeekTargetTick         = -1;
    mSeekIsExport           = false;
    mSeekBulkCatchUpDirty   = false;
    mSnapMovementDuringSeek = false;
    mSeekParticlesCleared   = false;
    mSeekParticlesStale     = false;
    mIsProcessingSnapshot   = false;
    mBulkSeekActive         = false;
    mExportTimelineActive   = false;
    mIsPaused               = true;
    mPlaybackSpeed          = 1.0f;
    mMemorySoundSlot        = 0;
    mActionError.reset();
    bumpEntityBindingRevision();
    return true;
}

void WindowsReplayBackend::mergeCompatibilityStats(core::format::ReplayCompatibilityReport& report) const {
    std::scoped_lock lock(mCompatibilityMutex);
    report.droppedFrames   += mDroppedFrames;
    report.droppedPackets  += mDroppedPackets;
    report.droppedBlocks   += mDroppedBlocks;
    report.droppedEntities += mDroppedEntities;
    report.droppedItems    += mDroppedItems;
}

void WindowsReplayBackend::publishCompatSnapshot() const {
    if (!isActive()) {
        integration::clearCompatSessionSnapshot();
        return;
    }

    auto const camera    = resolveEffectiveCompatCamera();
    bool const exporting = exporting::isExportActivityActive() || mExportTimelineActive
                        || (mEngine && mEngine->exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive);
    bool const  paused      = (mEngine ? mEngine->isPaused() : mIsPaused) && !exporting;
    int const   currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    int const   totalTicks  = mEngine ? mEngine->getTotalTicks() : std::max(0, mMeta.totalTicks);
    float const speed       = mEngine ? mEngine->getPlaybackSpeed() : mPlaybackSpeed;

    integration::CompatSessionSnapshot snapshot{};
    snapshot.replayActive             = true;
    snapshot.previewing               = isPreviewing();
    snapshot.paused                   = paused;
    snapshot.catchingUp               = isInSeekBulkCatchUp();
    snapshot.firstPersonFollow        = camera.firstPersonFollow;
    snapshot.thirdPersonFollow        = camera.thirdPersonFollow;
    snapshot.firstPersonModHudVisible = camera.firstPersonFollow && visuals::shouldShowFirstPersonModHud();
    snapshot.wholeHudHidden           = visuals::isWholeHudHiddenNow();
    snapshot.currentTick              = static_cast<int32_t>(currentTick);
    snapshot.totalTicks               = static_cast<int32_t>(totalTicks);
    snapshot.playbackSpeed            = static_cast<double>(speed);
    snapshot.replayTimeSeconds        = getCompatReplayTimeSeconds();
    snapshot.recordedPlayerRuntimeId  = static_cast<uint64_t>(getRecordedPlayerRuntimeId());
    snapshot.followedActorRuntimeId   = static_cast<uint64_t>(resolveFollowedActorRuntimeId(camera.followedSubject));
    integration::publishCompatSessionSnapshot(snapshot);
}

void WindowsReplayBackend::onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) {
    mSeekTargetTick       = targetTick;
    mSeekIsExport         = exportSeek;
    mSeekParticlesCleared = false;
    mSeekDeferral.resetSeekWindow();
    auto const exportPhase  = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    mSnapMovementDuringSeek = !exportSeek || exportPhase == core::replay::ReplayExportTimelinePhase::Initializing;
    if (forceSnapshot) {
        mSeekParticlesStale = true;
    }
    if (!mChunkInjectionPending) {
        syncSeekObserver();
    }
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onSeekFinished(int landedTick, bool resumeAfterSeek) {
    mCurrentTick = landedTick;
    restoreAfterSeekBulkCatchUp(true);
    if (mSeekIsExport || (mEngine && mEngine->isExportSeekRequested())) {
        mSeekParticlesStale = true;
    }
    mSeekTargetTick         = -1;
    mSeekIsExport           = false;
    mSnapMovementDuringSeek = false;
    mSeekFinishCount.fetch_add(1, std::memory_order_acq_rel);
    settleAfterSeek();
    refreshReplayEntityList();

    auto const exportPhase = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    if (resumeAfterSeek && exportPhase == core::replay::ReplayExportTimelinePhase::Inactive) {
        mIsPaused               = false;
        mObserverPreviewInRange = false;
        mPausedPreviewPose.reset();
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (mReplayPlayer && mReplayWorldJoined.load(std::memory_order_acquire)) {
            syncObserverServerPosition(mReplayPlayer->getPosition(), mReplayPlayer->getRotation());
        }
    } else {
        mIsPaused = mEngine ? mEngine->isPaused() : true;
    }
    syncFollowedPlayerHud();
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onPausedChanged(bool paused) {
    bool const wasPreviewing = keyframe::wasPreviewCameraApplied();
    mIsPaused                = paused;
    mObserverPreviewInRange  = false;
    if (!paused) {
        mPausedPreviewPose.reset();
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
    }
    int const currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    detail::getLogger().debug("Replay {} at tick {}", paused ? "paused" : "playing", currentTick);
    auto const exportPhase = mEngine ? mEngine->exportPhase() : core::replay::ReplayExportTimelinePhase::Inactive;
    if (paused && exportPhase == core::replay::ReplayExportTimelinePhase::Inactive && wasPreviewing) {
        parkReplayCameraAtPreview();
    } else if (mReplayPlayer && mReplayWorldJoined.load(std::memory_order_acquire)) {
        auto const position = mReplayPlayer->getPosition();
        auto const rotation = mReplayPlayer->getRotation();
        if (paused) {
            detail::cancelNativeMovementInterpolation(
                *mReplayPlayer,
                position,
                rotation,
                rotation.y,
                mReplayWalkAnimations
            );
            if (mObserverServerPositionDirty) syncObserverServerPosition(position, rotation);
        } else if (exportPhase == core::replay::ReplayExportTimelinePhase::Inactive) {
            // The epoch bump dropped any sync still queued (such as the one an export end sends); resend it.
            syncObserverServerPosition(position, rotation);
        }
    }
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onPlaybackSpeedChanged(float speed) {
    mPlaybackSpeed = speed;
    if (isActive()) {
        publishCompatSnapshot();
    }
    detail::getLogger().debug("Replay speed set to {:.2f}x", speed);
}

void WindowsReplayBackend::onExportTimeline(bool active) {
    mExportTimelineActive = active;
    if (active) {
        // The export warm-up waits for a menu-free scene, so a preview from before the export must not stay open.
        closeScreenPreview("exportBegin");
        detail::popReplayScreen();
        clearPreviewShot();
        setNativeFollowRecordedPlayer(false);
        mTeleportToSubjectPending = false;
        mIsPaused                 = true;
        mSeekIsExport             = true;
        mSeekTargetTick           = mEngine ? mEngine->activeSeekTarget() : -1;
        mSnapMovementDuringSeek   = true;
        restoreAfterSeekBulkCatchUp(false);
        invalidateObserverServerSync();
        mObserverServerPositionDirty = false;
        mLastObserverServerSyncChunk.reset();
        if (isActive()) {
            publishCompatSnapshot();
        }
        return;
    }

    restoreAfterSeekBulkCatchUp(false);
    mSeekTargetTick         = -1;
    mSeekIsExport           = false;
    mSnapMovementDuringSeek = false;
    if (mEngine) {
        mCurrentTick = mEngine->getCurrentTick();
    }
    invalidateObserverServerSync();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    if (mReplayPlayer && mReplayWorldJoined.load(std::memory_order_acquire)) {
        syncObserverServerPosition(mReplayPlayer->getPosition(), mReplayPlayer->getRotation());
    }
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onExportInitFinished() {
    mSnapMovementDuringSeek = false;
    syncScreenPreviewAfterSeek();
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onExportCompatCameraChanged(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string_view>           subject
) {
    integration::CompatTrackCameraShot nextShot{
        toCompatMode(mode),
        subject ? std::optional<std::string>(*subject) : std::nullopt,
    };
    bool changed = false;
    {
        std::lock_guard lock(mCompatShotMutex);
        if (!mExportCompatShot || mExportCompatShot->mode != nextShot.mode
            || mExportCompatShot->subject != nextShot.subject) {
            mExportCompatShot = std::move(nextShot);
            changed           = true;
        }
    }
    if (changed && isActive()) {
        publishCompatSnapshot();
    }
}

bool WindowsReplayBackend::isReplaySettled() const {
    return !mChunkInjectionPending && !mApplyingChunkSnapshot && !mIsProcessingSnapshot && !chunkInjectionHoldsReplay()
        && !mDimensionTransition.pendingSnapshotApply() && !pendingReplayDimension();
}

void WindowsReplayBackend::setTimeOfDayOverride(std::optional<double> ticks) {
    mEnvironment.setTimeOfDayOverride(ticks);
    // One publish before enforce. enforce publishes the same override again, matching the previous order.
    visuals::setReplayWorldTimeOverride(mEnvironment.state().timeOfDayOverride());
    enforceReplayWorldTime();
}

void WindowsReplayBackend::setWeatherOverride(core::replay::ReplayWeatherMode mode) {
    if (mEnvironment.state().weatherOverride() != mode) {
        mEnvironment.setWeatherOverride(mode);
        // Prime flag and the last primed position are set before enforce, which may set the flag again.
        mWeatherRendererNeedsPrime = mode == core::replay::ReplayWeatherMode::Rain
                                  || mode == core::replay::ReplayWeatherMode::Snow
                                  || mode == core::replay::ReplayWeatherMode::Thunder;
        if (!mWeatherRendererNeedsPrime) mLastPrimedWeatherPos.reset();
    }
    visuals::setReplayWeatherOverride(mEnvironment.state().weatherOverride());
    enforceReplayWorldTime();
}

void WindowsReplayBackend::setSolidSky(bool enabled, uint32_t color) { visuals::setReplaySolidSky(enabled, color); }

uint64_t WindowsReplayBackend::entityBindingRevision() const {
    return mEntityBindingRevision.load(std::memory_order_acquire);
}

void WindowsReplayBackend::bumpEntityBindingRevision() noexcept {
    mEntityBindingRevision.fetch_add(1, std::memory_order_release);
}

void WindowsReplayBackend::applyEntityVisibility(
    state::editing::model::SceneVisibility const& visibility,
    uint64_t                                      subjectGeneration
) {
    auto update = mEntityVisibilityDiff.computeUpdate(
        visibility,
        static_cast<size_t>(subjectGeneration),
        [this](std::string_view key) { return resolveNativeSubjectRawId(key); }
    );
    if (!update) return;

    visuals::setEntityVisibility(std::move(*update));
}

void WindowsReplayBackend::clearEntityVisibility() {
    invalidateEntityVisibility();
    visuals::clearEntityVisibility();
}

void WindowsReplayBackend::invalidateEntityVisibility() noexcept { mEntityVisibilityDiff.invalidate(); }

bool WindowsReplayBackend::beginClientTick() {
    if (!mActive.load(std::memory_order_acquire)) return false;
    ++mSessionTickSerial;
    if (!mReplayWorldJoined.load(std::memory_order_acquire) || !mNetworkHandler || !refreshReplayPlayer()) {
        publishCompatSnapshot();
        return false;
    }

    // First-person keeps the observer camera offset stable.
    detail::forceFirstPersonCamera();
    enforceReplayWorldTime();
    primePausedWeatherRenderer();
    updateScreenPreview();
    syncFollowedPlayerHud();

    if (!mWorldReady && !mReplayFailed && !mDimensionTransition.isPending()
        && !mDimensionTransition.pendingSnapshotApply()) {
        mWorldReady = true;
    }
    if (mWorldReady && !mDimensionTransition.isPending() && !mDimensionTransition.pendingSnapshotApply()
        && !mApplyingChunkSnapshot && !chunkInjectionHoldsReplay()) {
        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        refreshReplayEntityList();
    }
    return true;
}

void WindowsReplayBackend::endClientTick(bool freezeLevel) {
    syncLevelSimPause(freezeLevel);
    if (isActive()) {
        publishCompatSnapshot();
    }
}

void WindowsReplayBackend::onWorldReady() {
    mWorldReady = true;
    refreshReplayPlayerRoster();
    refreshReplaySubjectBinding();
    refreshReplayEntityList();
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    bool const paused      = mEngine ? mEngine->isPaused() : mIsPaused;
    detail::getLogger().info("Replay ready at tick {} ({})", currentTick, paused ? "paused" : "playing");
    if (isActive()) {
        publishCompatSnapshot();
    }
}

// The native pause flag leaves item-use ticking alone, which runs the use animation on between replay ticks.
void WindowsReplayBackend::holdItemUseBetweenTicks() {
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

void WindowsReplayBackend::beforePreviewTickAdvance(int nextTick) { syncPreviewObserverForTick(nextTick); }

void WindowsReplayBackend::afterReplayTickAdvanced(bool bulkCatchUp) {
    if (bulkCatchUp) {
        mSeekBulkCatchUpDirty = true;
    }
    if (mActive.load(std::memory_order_acquire) && mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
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
        if (!bulkCatchUp && mExportTimelineActive) {
            refreshReplayEntityList();
        }
    }
}

bool WindowsReplayBackend::onSeekWindowEntered(int /*currentTick*/, int /*targetTick*/, bool exportSeek) {
    mSeekDeferral.setWindowEntered(true);
    if (mSeekDeferral.chunksDeferred()) {
        flushSeekChunks();
        if (mReplayFailed) {
            throw std::runtime_error("Unable to apply replay chunks");
        }
        return mChunkInjectionPending || !exportSeek;
    }
    return false;
}

void WindowsReplayBackend::beforeSeekCatchUpTick(int currentTick, int targetTick, bool exportSeek, bool bulkCatchUp) {
    if (!bulkCatchUp) {
        restoreAfterSeekBulkCatchUp(false);
        refreshReplayPlayerRoster();
        refreshReplaySubjectBinding();
        syncSeekObserver();
    }
    // A tick resumed after its entity's chunks landed already ticked the level the first time through.
    bool const resumingTick = mSeekDeferral.consumeTickResuming();
    // Export seeks keep the clear at the landing frame so their first frames stay unchanged.
    bool const inParticleWindow = core::replay::isInSeekParticleWindow(currentTick, targetTick, exportSeek);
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
}

void WindowsReplayBackend::onSessionFailure(std::string_view reason) {
    int const currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    detail::getLogger().error("Replay failed at tick {}: {}", currentTick, reason);
    mReplayFailed = true;
    stop();
}

void WindowsReplayBackend::stop() {
    if (mEngine) {
        mEngine->requestStop();
    } else {
        leaveReplayWorld();
    }
}

void WindowsReplayBackend::tick() {
    if (mEngine) {
        mEngine->tickClientTick();
    }
}

void WindowsReplayBackend::failAction(std::string message) {
    if (!mActionError) mActionError = std::move(message);
}

void WindowsReplayBackend::clearReplayData() {
    mActive.store(false, std::memory_order_release);
    mAllowedServerSubTicks.store(0, std::memory_order_release);
    mWorldReady   = false;
    mReplayFailed = false;
    mInjectingPacket.store(nullptr, std::memory_order_release);
    mChunkCompletionObserved.store(false, std::memory_order_release);
    mReplayDimension.store(nullptr, std::memory_order_release);
    mInitialSnapshotApplied = false;
    mChunkInjectionPending  = false;
    mSeekDeferral.setDimensionEntryChunks(false);
    clearSeekChunkDeferral();
    mSeekBulkCatchUpDirty = false;
    mBulkSeekActive       = false;
    mChunkCenterLogKey.clear();
    mSnapshotGamePacketPhase = SnapshotGamePacketPhase::StreamingChunks;
    mIsProcessingSnapshot    = false;
    mCurrentTick             = 0;
    mActiveChunkIndex        = 0;
    mSeekTargetTick          = -1;
    mSeekIsExport            = false;
    mSnapMovementDuringSeek  = false;
    mSeekParticlesCleared    = false;
    mSeekParticlesStale      = false;
    mIsPaused                = true;
    mPlaybackSpeed           = 1.0f;
    mExportTimelineActive    = false;
    {
        std::lock_guard lock(mCompatShotMutex);
        mExportCompatShot.reset();
        mPreviewCustomThirdPerson = false;
        mPreviewCustomThirdPersonSubject.clear();
    }
    mObserverPreviewInRange = false;
    mPausedPreviewPose.reset();
    clearPreviewShot();
    setNativeFollowRecordedPlayer(false);
    mFollowExitParkPending    = false;
    mTeleportToSubjectPending = false;
    mPendingObserverPark.reset();
    mFollowHeldPose.reset();
    mObserverServerPositionDirty = false;
    mLastObserverServerSyncChunk.reset();
    invalidateObserverServerSync();
    mEnvironment.reset();
    mWeatherRendererNeedsPrime = false;
    mLastPrimedWeatherPos.reset();
    mReplayHasServerResourcePacks          = false;
    mLoadedWithServerResourcePacksDisabled = false;
    mServerResourcePackStatus.store(ports::ServerResourcePackStatus::None, std::memory_order_release);
    mUsingPersistentChunks = false;
    mReplayStartGame.reset();
    mReplayDimensionDataPayloads.clear();
    mScreenPreviewState.reset();
    mWaitingForScreenClose.store(false, std::memory_order_release);
    visuals::setReplayWorldEnvActive(false);
    clearEntityVisibility();
    mDimensionCoordinator.reset();
    mChunkInjectionTicks     = 0;
    mChunkInjectionIdleTicks = 0;
    mPendingLevelChunkCursor = 0;
    mPendingSubChunkCursor   = 0;

    mInjectedLevelChunks     = 0;
    mInjectedSubChunkPackets = 0;
    mInjectedSubChunkEntries = 0;
    mReusedSnapshotColumns   = 0;
    mDirectLevelChunks       = 0;
    mDirectSubChunkPackets   = 0;
    mDirectSubChunkEntries   = 0;
    mBusySubChunkPackets     = 0;
    restoreObserverSkin();
    restoreFollowedPlayerHud();
    mReplayPlayer = nullptr;
    clearNetworkContext();
    mReplayFilePath.clear();
    mMeta              = core::format::PlaybackMeta{};
    mCompatibilityMode = core::format::ReplayCompatibilityMode::SameProtocol;
    {
        std::scoped_lock lock(mCompatibilityMutex);
        mCompatibilityReport = {};
        mDroppedFrames       = 0;
        mDroppedPackets      = 0;
        mDroppedBlocks       = 0;
        mDroppedEntities     = 0;
        mDroppedItems        = 0;
    }
    mSnapshotContexts.clear();
    mInitialConfigPackets.clear();
    mActiveSnapshotContext.reset();
    mChunkPackets.clear();
    mSubChunkPackets.clear();
    mChunkPacketMetaCache.clear();
    mSubChunkPacketMetaCache.clear();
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
    mFlushingSnapshotGamePackets = false;
    mSkippedCustomPacketWarnings = 0;
    mRecordedEntityIds.clear();
    mRecordedPlayerIds.clear();
    mRecordedLocalPlayerId.reset();
    mHeldItemUse.clear();
    mReplayHandBobTick.clear();
    mReplayWalkAnimations.clear();
    if (mReplayHotbars) mReplayHotbars->clear();
    clearReplayPlayers(true);
    visuals::setReplaySubject(std::nullopt);
    mEntityRenderKeys.clear();
    bumpEntityBindingRevision();
    visuals::clearReplayEntityPoses();
    mReplayScoreboard.clear();
    mCenterChunkPositions.clear();
    mRemainingSubChunkPacketsByColumn.clear();
    mApplyingChunkSnapshot      = false;
    mChunkInjectionPlanPrepared = false;
    mCenterChunksReady          = false;
    mChunkInjectionStartedAt    = {};
    mChunkInjectionDurationsMs.clear();
    mChunkPlanPreparationMs = 0.0;
    clearBlockPickState();
    clearActionError();
    integration::clearCompatSessionSnapshot();
}

void WindowsReplayBackend::finishWorldCleanup() {
    releaseReplayResourcePacks();
    clearReplayData();
    mReplayWorldJoined.store(false, std::memory_order_release);
    mCleanupState.store(CleanupState::None, std::memory_order_release);
    mCleanupWaitTicks = 0;
    mReplayLevelId.clear();
    mOrphanReplayWorldsScanned = false;
    visuals::setReplayWorldEnvActive(false);
    clearEntityVisibility();
}

void WindowsReplayBackend::clearPendingReloadState() noexcept {
    mPendingReload.reset();
    mPendingRestoreTickAfterReload.reset();
}

void WindowsReplayBackend::recordDroppedFrames(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mDroppedFrames                     += count;
    mCompatibilityReport.droppedFrames += count;
}

void WindowsReplayBackend::recordDroppedPacket(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mDroppedPackets                     += count;
    mCompatibilityReport.droppedPackets += count;
}

void WindowsReplayBackend::recordDroppedBlocks(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mDroppedBlocks                     += count;
    mCompatibilityReport.droppedBlocks += count;
}

void WindowsReplayBackend::recordDroppedEntities(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mDroppedEntities                     += count;
    mCompatibilityReport.droppedEntities += count;
}

void WindowsReplayBackend::recordDroppedItems(uint32_t count) {
    if (count == 0) return;
    std::scoped_lock lock(mCompatibilityMutex);
    mDroppedItems                     += count;
    mCompatibilityReport.droppedItems += count;
}

bool WindowsReplayBackend::isInSeekBulkCatchUp() const noexcept {
    if (mBulkSeekActive) return true;
    int const  targetTick  = mSeekTargetTick >= 0 ? mSeekTargetTick : (mEngine ? mEngine->activeSeekTarget() : -1);
    bool const exportSeek  = mSeekIsExport || (mEngine && mEngine->isExportSeekRequested());
    int const  currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    return targetTick >= 0 && !exportSeek && !mIsProcessingSnapshot && !mApplyingChunkSnapshot
        && !mChunkInjectionPending && currentTick < targetTick - core::replay::kSeekParticleWindowTicks;
}

void WindowsReplayBackend::restoreAfterSeekBulkCatchUp(bool syncRosterAndObserver) {
    if (!std::exchange(mSeekBulkCatchUpDirty, false)) return;
    int const currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    integration::setCompatReplayClock(currentTick, true);
    enforceReplayWorldTime();
    if (mReplayPlayer) {
        auto& level = mReplayPlayer->getLevel();
        for (auto const& id : mRecordedPlayerIds) {
            auto* actor = level.fetchEntity(id, false);
            if (!actor || actor == mReplayPlayer || !actor->isPlayer()) continue;
            auto& player = static_cast<Player&>(*actor);
            if (player.getStatusFlag(ActorFlags::Gliding)) {
                detail::updateReplayGlidingTicks(player, true);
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

// Per-action snapping misses entities that never moved during catch-up, so settle every recorded one here.
void WindowsReplayBackend::settleAfterSeek() {
    if (mSeekParticlesStale) clearReplayParticles();
    mSeekParticlesStale   = false;
    mSeekParticlesCleared = false;
    if (!mReplayPlayer || !mReplayWorldJoined.load(std::memory_order_acquire)) return;

    auto& level = mReplayPlayer->getLevel();
    for (auto const& id : mRecordedEntityIds) {
        auto* actor = level.fetchEntity(id, false);
        if (!actor || actor == mReplayPlayer) continue;
        auto const rotation = actor->getRotation();
        detail::cancelNativeMovementInterpolation(
            *actor,
            actor->getPosition(),
            rotation,
            rotation.y,
            mReplayWalkAnimations
        );
        if (auto const renderKey = detail::replayEntityRenderKey(level, id)) {
            auto const pose = detail::replayRenderPose(*actor);
            mEntityRenderKeys.insert_or_assign(id, *renderKey);
            visuals::queueReplayEntityPose(*renderKey, pose, pose);
        }
    }
    int const currentTick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    visuals::commitReplayEntityPoses(currentTick);
    visuals::refreshReplayRidingAttachments(detail::collectEntityRenderTargets(level, mEntityRenderKeys));
}

// The native pause flag stops animation and particle updates; the replay drives entity state itself.
void WindowsReplayBackend::syncLevelSimPause(bool freeze) {
    if (mLevelSimFrozen == freeze || !mReplayPlayer) return;
    mReplayPlayer->getLevel().setSimPaused(freeze);
    mLevelSimFrozen = freeze;
}

bool WindowsReplayBackend::sendRecordedTickPacket() {
    if (!mActive.load(std::memory_order_acquire) || !mWorldReady || mIsPaused || !mEngine) return false;
    mEngine->tickClientTick();
    return true;
}

double WindowsReplayBackend::getCompatReplayTimeSeconds() const noexcept {
    if (!mActive.load(std::memory_order_acquire)) return 0.0;
    if (auto const ctx = keyframe::currentCameraTimelineRenderContext();
        ctx && ctx->source == keyframe::CameraTimelineSource::Export && ctx->time.isValid()) {
        return static_cast<double>(ctx->time.value()) / 20.0;
    }
    bool const exporting = mExportTimelineActive
                        || (mEngine && mEngine->exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive);
    if (exporting) {
        int const tick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
        return static_cast<double>(std::max(0, tick)) / 20.0;
    }
    if (mEngine) {
        if (auto const sample = mEngine->getCameraRenderSampleTime()) {
            return static_cast<double>(sample->value()) / 20.0;
        }
    }
    int const tick = mEngine ? mEngine->getCurrentTick() : mCurrentTick;
    return static_cast<double>(std::max(0, tick)) / 20.0;
}

int64_t WindowsReplayBackend::getRecordedPlayerRuntimeId() const noexcept {
    if (!mActive.load(std::memory_order_acquire) || !mReplayWorldJoined.load(std::memory_order_acquire)
        || !mReplayPlayer || !mRecordedLocalPlayerId) {
        return 0;
    }
    if (auto* actor = mReplayPlayer->getLevel().fetchEntity(*mRecordedLocalPlayerId, false)) {
        return static_cast<int64_t>(actor->getRuntimeID().rawID);
    }
    return 0;
}

int64_t WindowsReplayBackend::getFollowedActorRuntimeId() const noexcept {
    return resolveFollowedActorRuntimeId(resolveEffectiveCompatCamera().followedSubject);
}

int64_t
WindowsReplayBackend::resolveFollowedActorRuntimeId(std::optional<std::string> const& subjectChoice) const noexcept {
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

integration::CompatCameraResolveResult WindowsReplayBackend::resolveEffectiveCompatCamera() const {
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
    input.exporting = mExportTimelineActive
                   || (mEngine && mEngine->exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive)
                   || exporting::isExportActivityActive();
    {
        std::lock_guard lock(mCompatShotMutex);
        input.exportTimelineShot              = mExportCompatShot.value_or(integration::CompatTrackCameraShot{});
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

std::unique_ptr<visuals::ScopedReplayEntityPose>
WindowsReplayBackend::createReplayEntityRenderScope(core::replay::ReplaySampleTime const& sample) {
    if (!sample.isValid() || !mActive.load(std::memory_order_acquire)
        || !mReplayWorldJoined.load(std::memory_order_acquire) || !mWorldReady || !refreshReplayPlayer()) {
        return {};
    }

    auto const targets = detail::collectEntityRenderTargets(mReplayPlayer->getLevel(), mEntityRenderKeys);
    return visuals::createReplayEntityRenderScope(targets, sample);
}

} // namespace playback::platform::windows::replay
