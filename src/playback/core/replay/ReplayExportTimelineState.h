#pragma once

#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/editing/models/CameraKeyframe.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <utility>

namespace playback::core::replay {

// Mirrors replay::ReplayExportTimelinePhase. Inactive: no export timeline. Initializing: the first seek of a
// timeline or cut has not landed yet. Continuous: ticks only move forward.
enum class ReplayExportTimelinePhase : uint8_t { Inactive, Initializing, Continuous };

// World and reader facts the session already knows. The machine never reads them itself.
struct ReplayExportTimelineSettle {
    bool active{false};
    bool failed{false};
    int  currentTick{0};
    int  totalTicks{0};
    // -1 means no seek is queued. Mirrors the session's requested-seek slot.
    int  pendingSeek{-1};
    bool worldJoined{false};
    bool worldReady{false};
    // True when a network handler (or its Android stand-in) can accept packets.
    bool networkReady{false};
    // pendingReplayDimension() or a dimension snapshot still waiting to be applied.
    bool dimensionPending{false};
    bool injectionPending{false};
    bool readerBoundaryPending{false};
    // Every reader has been consumed while the playhead is still short of the target.
    bool readersExhausted{false};
    // The session's own seek target; >= 0 means a seek is still landing.
    int seekTargetTick{-1};
};

struct ReplayExportTimelinePrepareResult {
    ports::ReplayExportTickState state{ports::ReplayExportTickState::Unavailable};
    // Set only when the machine wants the session to queue a seek. nullopt leaves the queued seek untouched.
    std::optional<int> seekRequest;
    // Initializing only: the already-queued seek belongs to the export and must stay flagged as one.
    bool keepExportSeek{false};
};

// Pure export-timeline decisions copied from replay::ReplaySession. Side effects (pausing, publishing, moving the
// observer) stay with the caller; this class only records what those calls decided.
class ReplayExportTimelineState {
public:
    using Phase     = ReplayExportTimelinePhase;
    using TickState = ports::ReplayExportTickState;
    using Settle    = ReplayExportTimelineSettle;
    using Viewpoint = keyframe::CameraRenderState;

    [[nodiscard]] Phase                           phase() const noexcept { return mPhase; }
    [[nodiscard]] int                             targetTick() const noexcept { return mTargetTick; }
    [[nodiscard]] bool                            forceSnapshot() const noexcept { return mForceSnapshot; }
    [[nodiscard]] bool                            seekRequested() const noexcept { return mSeekRequested; }
    [[nodiscard]] std::optional<Viewpoint> const& cameraViewpoint() const noexcept { return mCameraViewpoint; }
    [[nodiscard]] state::editing::model::CameraKeyframeMode shotMode() const noexcept { return mShotMode; }
    [[nodiscard]] std::optional<std::string> const&         shotSubject() const noexcept { return mShotSubject; }

    // Rejected while inactive, failed, or already exporting. Clamps startTick into [0, totalTicks].
    [[nodiscard]] bool begin(int startTick, Settle const& guard);

    // Rejected while inactive. Clamps tick and re-enters Initializing, optionally forcing a snapshot on landing.
    [[nodiscard]] bool beginCutSeek(int tick, Settle const& guard, bool force);

    [[nodiscard]] ReplayExportTimelinePrepareResult prepare(int requestedTick, Settle const& settle);

    // True only once the initializing seek has landed and nothing is still pending.
    [[nodiscard]] bool finishInitialization(Settle const& settle);

    void end() noexcept;

    // A seek landing or a cancelled dimension transition drops the flag without ending the timeline.
    void clearSeekRequested() noexcept { mSeekRequested = false; }

    // Drops a viewpoint whose position, angles, or fov are non-finite, or whose fov is outside (1, 179).
    void setCameraViewpoint(std::optional<Viewpoint> viewpoint) noexcept;

    // Returns true only when the mode or subject actually changed.
    [[nodiscard]] bool
    setCompatCamera(state::editing::model::CameraKeyframeMode mode, std::optional<std::string> subject);

private:
    [[nodiscard]] static int clampTick(int tick, int totalTicks) noexcept {
        return std::clamp(tick, 0, std::max(totalTicks, 0));
    }

    Phase                                     mPhase{Phase::Inactive};
    int                                       mTargetTick{-1};
    bool                                      mForceSnapshot{false};
    bool                                      mSeekRequested{false};
    std::optional<Viewpoint>                  mCameraViewpoint;
    state::editing::model::CameraKeyframeMode mShotMode{state::editing::model::CameraKeyframeMode::Interpolated};
    std::optional<std::string>                mShotSubject;
};

} // namespace playback::core::replay
