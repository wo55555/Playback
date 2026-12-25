#pragma once

#include "CameraTimelineEvaluator.h"
#include "playback/core/replay/ReplaySampleTime.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace playback::keyframe {

enum class CameraTimelineSource : uint8_t { Preview, Export };

using CameraTimelineHandle = std::shared_ptr<CameraTimelineEvaluator const>;

struct CameraTimelineSample {
    CameraRenderState                         state;
    std::string                               cameraId;
    state::editing::model::CameraKeyframeMode mode{state::editing::model::CameraKeyframeMode::Interpolated};
    std::optional<std::string>                subject;
};

using CameraTimelineAppliedFlag = std::shared_ptr<std::atomic_bool>;

struct CameraTimelineRenderContext {
    core::replay::ReplaySampleTime      time;
    CameraTimelineSource                source{CameraTimelineSource::Preview};
    uint64_t                            renderToken{};
    std::optional<CameraTimelineSample> sample;
    CameraTimelineAppliedFlag           appliedFlag;
    uint64_t                            frameIndex{};
};

using CameraTimelineRenderContextHandle = std::shared_ptr<CameraTimelineRenderContext const>;

class ScopedCameraTimelineRenderContext {
public:
    explicit ScopedCameraTimelineRenderContext(CameraTimelineRenderContextHandle context) noexcept;
    ~ScopedCameraTimelineRenderContext();

    ScopedCameraTimelineRenderContext(ScopedCameraTimelineRenderContext const&)            = delete;
    ScopedCameraTimelineRenderContext& operator=(ScopedCameraTimelineRenderContext const&) = delete;

private:
    CameraTimelineRenderContextHandle mPrevious;
};

void publishCameraTimeline(CameraTimelineSource source, CameraTimelineHandle timeline);
void clearCameraTimeline(CameraTimelineSource source, CameraTimelineHandle const& expected = {});

[[nodiscard]] CameraTimelineHandle currentCameraTimeline(CameraTimelineSource source) noexcept;

[[nodiscard]] std::optional<CameraTimelineSample> sampleCameraTimeline(
    CameraTimelineSource                          source,
    core::replay::ReplaySampleTime const&         time,
    std::string_view                              cameraId   = {},
    std::optional<core::replay::ReplaySampleTime> entityTime = std::nullopt
) noexcept;

[[nodiscard]] bool hasCameraTimeline(CameraTimelineSource source) noexcept;

// Tracks whether the preview camera was applied in the most recently rendered frame.
[[nodiscard]] bool wasPreviewCameraApplied() noexcept;

// Bumped whenever the preview timeline is republished or cleared, so cached poses can be invalidated.
[[nodiscard]] uint64_t previewTimelineGeneration() noexcept;
void                   setPreviewCameraApplied(bool applied) noexcept;

// Remembers the most recently applied preview pose so the free camera can be parked there on pause.
void                                           bumpPreviewPoseGeneration() noexcept;
[[nodiscard]] uint64_t                         previewPoseGeneration() noexcept;
void                                           setLastPreviewPose(CameraRenderState const& pose, uint64_t generation = 0) noexcept;
[[nodiscard]] std::optional<CameraRenderState> takeLastPreviewPose() noexcept;

[[nodiscard]] CameraTimelineRenderContextHandle publishCameraTimelineRenderContext(CameraTimelineRenderContext context);
void                                            clearCameraTimelineRenderContext(
                                               CameraTimelineSource                     source,
                                               CameraTimelineRenderContextHandle const& expected = {}
                                           ) noexcept;

[[nodiscard]] CameraTimelineRenderContextHandle currentCameraTimelineRenderContext() noexcept;

} // namespace playback::keyframe
