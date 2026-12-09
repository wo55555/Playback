#include "playback/core/replay/ReplayExportTimelineState.h"

namespace playback::core::replay {

bool ReplayExportTimelineState::begin(int startTick, Settle const& guard) {
    if (!guard.active || guard.failed || mPhase != Phase::Inactive) return false;

    startTick      = clampTick(startTick, guard.totalTicks);
    mSeekRequested = true;
    mForceSnapshot = true;
    mTargetTick    = startTick;
    mPhase         = Phase::Initializing;
    return true;
}

bool ReplayExportTimelineState::beginCutSeek(int tick, Settle const& guard, bool force) {
    if (!guard.active || guard.failed || mPhase == Phase::Inactive) return false;

    tick           = clampTick(tick, guard.totalTicks);
    mSeekRequested = true;
    mForceSnapshot = force;
    mTargetTick    = tick;
    mPhase         = Phase::Initializing;
    return true;
}

ReplayExportTimelinePrepareResult ReplayExportTimelineState::prepare(int requestedTick, Settle const& settle) {
    ReplayExportTimelinePrepareResult result;
    if (!settle.active) {
        result.state = TickState::Unavailable;
        return result;
    }
    if (settle.failed) {
        result.state = TickState::Failed;
        return result;
    }
    if (mPhase == Phase::Inactive) {
        result.state = TickState::Unavailable;
        return result;
    }

    requestedTick = clampTick(requestedTick, settle.totalTicks);

    if (mPhase == Phase::Initializing) {
        if (requestedTick != mTargetTick) {
            result.state = TickState::Invalid;
            return result;
        }
    } else {
        // Continuous export never steps backwards, neither against its own target nor the landed playhead.
        if (requestedTick < mTargetTick || requestedTick < settle.currentTick) {
            result.state = TickState::Invalid;
            return result;
        }
        mTargetTick = requestedTick;

        // A seek the export did not ask for would desync the continuous playhead.
        if (settle.pendingSeek >= 0 || settle.seekTargetTick >= 0) {
            result.state = TickState::Failed;
            return result;
        }
    }

    if (!settle.worldJoined || !settle.worldReady || !settle.networkReady) {
        result.state = TickState::Waiting;
        return result;
    }

    if (mPhase == Phase::Initializing) {
        if (settle.pendingSeek >= 0) {
            result.keepExportSeek = true;
            mSeekRequested        = true;
            if (settle.pendingSeek != requestedTick) result.seekRequest = requestedTick;
            result.state = TickState::Waiting;
            return result;
        }
        if (settle.seekTargetTick >= 0 || settle.dimensionPending || settle.injectionPending) {
            result.state = TickState::Waiting;
            return result;
        }
    } else if (settle.dimensionPending || settle.injectionPending) {
        result.state = TickState::Waiting;
        return result;
    }

    if (settle.readerBoundaryPending) {
        result.state = TickState::Waiting;
        return result;
    }
    if (settle.currentTick == requestedTick) {
        result.state = TickState::Ready;
        return result;
    }
    if (settle.readersExhausted && settle.currentTick < requestedTick) {
        result.state = TickState::Failed;
        return result;
    }

    if (mPhase == Phase::Initializing) {
        mSeekRequested     = true;
        result.seekRequest = requestedTick;
    }
    result.state = TickState::Waiting;
    return result;
}

bool ReplayExportTimelineState::finishInitialization(Settle const& settle) {
    if (mPhase != Phase::Initializing || !settle.active || settle.failed) return false;
    if (settle.currentTick != mTargetTick || settle.seekTargetTick >= 0 || settle.pendingSeek >= 0
        || settle.dimensionPending || settle.injectionPending || settle.readerBoundaryPending) {
        return false;
    }

    mSeekRequested = false;
    mForceSnapshot = false;
    mPhase         = Phase::Continuous;
    return true;
}

void ReplayExportTimelineState::end() noexcept {
    mSeekRequested = false;
    mTargetTick    = -1;
    mForceSnapshot = false;
    mPhase         = Phase::Inactive;
    mCameraViewpoint.reset();
    mShotMode = state::editing::model::CameraKeyframeMode::Interpolated;
    mShotSubject.reset();
}

void ReplayExportTimelineState::setCameraViewpoint(std::optional<Viewpoint> viewpoint) noexcept {
    if (viewpoint
        && (!std::isfinite(viewpoint->x) || !std::isfinite(viewpoint->y) || !std::isfinite(viewpoint->z)
            || !std::isfinite(viewpoint->pitch) || !std::isfinite(viewpoint->yaw) || !std::isfinite(viewpoint->roll)
            || !std::isfinite(viewpoint->fov) || viewpoint->fov <= 1.0f || viewpoint->fov >= 179.0f)) {
        viewpoint.reset();
    }
    mCameraViewpoint = viewpoint;
}

bool ReplayExportTimelineState::setCompatCamera(
    state::editing::model::CameraKeyframeMode mode,
    std::optional<std::string>                subject
) {
    if (mShotMode == mode && mShotSubject == subject) return false;
    mShotMode    = mode;
    mShotSubject = std::move(subject);
    return true;
}

} // namespace playback::core::replay
