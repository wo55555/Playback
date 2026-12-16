#pragma once

#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/state/editing/models/Track.h"

#include <optional>

namespace playback::core::replay {

/// Shared replay timeline clock and speed-ladder state independent of platform runtime.
class ReplayClock {
public:
    struct FrameAdvance {
        int                steps{0};
        bool               reachedEnd{false};
        std::optional<int> worldSeekTarget{};
        float              partialTick{0.0f};
    };

    struct FrameStepPlan {
        int                playheadSteps{0};
        int                worldSteps{0};
        std::optional<int> worldSeekTarget;
        bool               reachedEnd{false};
        float              partialTick{0.0f};
    };

    /// Snaps an arbitrary finite speed to the nearest entry on the PlaybackSpeeds ladder (clamped to [0.05, 20.0]).
    [[nodiscard]] static float snapPlaybackSpeed(float speed) noexcept;

    /// Steps along PlaybackSpeeds from `currentSpeed` by one notch in `direction` (-1 slower, +1 faster).
    [[nodiscard]] static float stepPlaybackSpeed(float currentSpeed, int direction) noexcept;

    void reset(int totalTicks, bool paused = false) noexcept;
    void setTotalTicks(int totalTicks) noexcept;

    void               setPaused(bool paused) noexcept;
    [[nodiscard]] bool isPaused() const noexcept;

    void seek(int tick) noexcept;
    void setCurrentAndAppliedTick(int tick) noexcept;
    void setAppliedTick(int tick) noexcept;

    [[nodiscard]] int   currentTick() const noexcept;
    [[nodiscard]] int   appliedTick() const noexcept;
    [[nodiscard]] int   totalTicks() const noexcept;
    [[nodiscard]] float previewPartialTick() const noexcept;

    [[nodiscard]] float playbackSpeed() const noexcept;
    void                adjustPlaybackSpeed(int direction) noexcept;
    void                setPlaybackSpeed(float speed) noexcept;
    void                setClipSpeedScale(float scale) noexcept;

    void setFreezeTrack(state::editing::model::FreezeTrack const& track);
    [[nodiscard]] state::editing::model::FreezeTrack const& freezeTrack() const noexcept;
    [[nodiscard]] int                                       worldTargetTickForPlayhead(int playheadTick) const noexcept;

    // Export timelines sample the landed playhead and skip freeze tracks, matching ReplaySession.
    void setExportTimelineActive(bool active) noexcept;

    [[nodiscard]] FrameStepPlan planFrameAdvance(float dtSeconds, int maxStepsPerFrame) const noexcept;

    /// Replay the plan from the same clock state, accepting only dispatched world steps.
    FrameAdvance commitFrameAdvance(
        float dtSeconds,
        int   maxStepsPerFrame,
        int   committedWorldSteps,
        bool  dispatchReachedEnd = false
    ) noexcept;
    [[nodiscard]] FrameAdvance advanceFrame(float dtSeconds, int maxStepsPerFrame = 16) noexcept;

    [[nodiscard]] std::optional<ReplaySampleTime> entityRenderSampleTime(bool sessionActive) const noexcept;
    [[nodiscard]] std::optional<ReplaySampleTime> cameraRenderSampleTime(bool sessionActive) const noexcept;

private:
    struct FrameSimulation {
        FrameStepPlan plan;
        int           currentTick;
        int           appliedTick;
        float         accumulator;
    };

    [[nodiscard]] FrameSimulation
    simulateFrameAdvance(float dtSeconds, int maxStepsPerFrame, int worldBudget) const noexcept;

    int                                mTotalTicks{0};
    int                                mCurrentTick{0};
    int                                mAppliedTick{0};
    float                              mTickAccumulator{0.0f};
    float                              mPreviewPartialTick{0.0f};
    float                              mPlaybackSpeed{1.0f};
    float                              mClipSpeedScale{1.0f};
    bool                               mPaused{false};
    bool                               mExportTimelineActive{false};
    state::editing::model::FreezeTrack mFreezeTrack{};
};

} // namespace playback::core::replay
