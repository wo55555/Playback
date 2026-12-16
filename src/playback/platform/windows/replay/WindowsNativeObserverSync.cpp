#include "playback/platform/windows/replay/WindowsNativeObserverCamera.h"

#include "playback/platform/windows/game/Services.h"
#include "playback/platform/windows/replay/WindowsReplayContext.h"

#include "ll/api/thread/ServerThreadExecutor.h"

#include "mc/deps/core/math/Vec2.h"
#include "mc/world/actor/player/Player.h"
#include "mc/world/level/Level.h"

namespace playback::platform::windows::replay {

void WindowsNativeObserverCamera::syncObserverServerPosition(keyframe::CameraRenderState const& pose) {
    if (!mContext.joined.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)) {
        return;
    }
    Player* player;
    {
        std::scoped_lock lock(mContext.stateMutex);
        player = mContext.replayPlayer;
    }
    if (!player) return;
    auto const replayLevelId = mContext.replayLevelId();
    if (replayLevelId.empty()) return;
    auto const playerUuid = player->getUuid();

    // Only the newest request may move the server copy. Bump the generation before rearming after a reset.
    std::shared_ptr<AsyncServerSyncState> state       = mServerSyncState;
    auto const                            capturedGen = state->generation.fetch_add(1, std::memory_order_acq_rel) + 1;
    state->invalidated.store(false, std::memory_order_release);
    mContext.allowServerSubTicks(2);
    state->pendingCount.fetch_add(1, std::memory_order_acq_rel);
    try {
        ll::thread::ServerThreadExecutor::getDefault().execute([state, playerUuid, replayLevelId, capturedGen, pose] {
            struct PendingGuard {
                AsyncServerSyncState& sync;
                ~PendingGuard() { sync.pendingCount.fetch_sub(1, std::memory_order_acq_rel); }
            } guard{*state};
            auto const stale = [&] {
                return state->invalidated.load(std::memory_order_acquire)
                    || state->generation.load(std::memory_order_acquire) != capturedGen;
            };
            if (stale()) return;
            auto level = playback::game::serverLevel();
            if (!level || level->getLevelId() != replayLevelId) return;
            auto* serverPlayer = level->getPlayer(playerUuid);
            if (!serverPlayer || stale()) return;

            constexpr float serverEyeHeight = 1.62f;
            serverPlayer->teleport(
                ::Vec3{pose.x, pose.y - serverEyeHeight, pose.z},
                serverPlayer->getDimensionId(),
                ::Vec2{pose.pitch, pose.yaw}
            );
        });
    } catch (...) {
        // An enqueue failure never reaches the task's guard.
        state->pendingCount.fetch_sub(1, std::memory_order_acq_rel);
        throw;
    }
    mLastObserverServerSyncChunk = ChunkPos{pose.x, pose.z};
    mObserverServerPositionDirty = false;
}

void WindowsNativeObserverCamera::invalidateObserverServerSync() noexcept {
    mServerSyncState->invalidated.store(true, std::memory_order_release);
    mServerSyncState->generation.fetch_add(1, std::memory_order_acq_rel);
    mLastObserverServerSyncChunk.reset();
    mObserverServerPositionDirty = false;
}

bool WindowsNativeObserverCamera::hasPendingObserverServerSync() const noexcept {
    return mServerSyncState->pendingCount.load(std::memory_order_acquire) != 0;
}

bool WindowsNativeObserverCamera::isFollowViewActive() const noexcept {
    return mContext.followViewActive.load(std::memory_order_acquire);
}

std::optional<keyframe::CameraRenderState>
WindowsNativeObserverCamera::pinFollowObserverForRender(std::optional<core::replay::ReplaySampleTime> /*sampleTime*/) {
    if (!mContext.worldReady.load(std::memory_order_acquire) || !mContext.joined.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)
        || mContext.exportTimelineActive.load(std::memory_order_acquire)) {
        return std::nullopt;
    }
    auto const render = mContext.snapshotObserverRenderState();
    if (!render.followViewActive || !render.evaluatedCamera) return std::nullopt;

    // Core already sampled the frame. The observer tracks the eyes even when the drawn camera orbits them.
    auto const& anchor = render.eyeAnchor ? *render.eyeAnchor : *render.evaluatedCamera;
    pinCameraForRender(anchor);
    ChunkPos const chunk{anchor.x, anchor.z};
    if (!mLastObserverServerSyncChunk || mLastObserverServerSyncChunk->x != chunk.x
        || mLastObserverServerSyncChunk->z != chunk.z) {
        syncObserverServerPosition(anchor);
    }
    return render.evaluatedCamera;
}

void WindowsNativeObserverCamera::updateObserverPreview() {
    if (!mContext.worldReady.load(std::memory_order_acquire) || !mContext.joined.load(std::memory_order_acquire)
        || mContext.dimensionTransitionPending.load(std::memory_order_acquire)
        || mContext.exportTimelineActive.load(std::memory_order_acquire)
        || mContext.waitingForScreenClose.load(std::memory_order_acquire)) {
        return;
    }
    auto const render = mContext.snapshotObserverRenderState();
    if (render.waitingForScreenClose || !render.evaluatedCamera) return;
    if (render.parkPending) {
        parkObserverAtPose(*render.evaluatedCamera);
    } else {
        setObserverPose(render.followViewActive && render.eyeAnchor ? *render.eyeAnchor : *render.evaluatedCamera);
    }
}

void WindowsNativeObserverCamera::resetForSessionEnd() {
    invalidateObserverServerSync();
    mPlaybackSpeed = 1.0f;
    {
        std::scoped_lock lock(mCompatShotMutex);
        mExportCompatShot.reset();
    }
    clearBlockPickState();
}

} // namespace playback::platform::windows::replay
