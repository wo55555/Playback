#include "playback/core/replay/ReplayExportTimelineState.h"

#include <limits>
#include <optional>
#include <string>

#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/keyframe/CameraRenderState.h"
#include "playback/ports/IReplaySession.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using Phase     = ReplayExportTimelinePhase;
using TickState = ports::ReplayExportTickState;
using Settle    = ReplayExportTimelineSettle;

Settle settled(int currentTick = 0, int totalTicks = 100) {
    return Settle{
        .active                = true,
        .failed                = false,
        .currentTick           = currentTick,
        .totalTicks            = totalTicks,
        .pendingSeek           = -1,
        .worldJoined           = true,
        .worldReady            = true,
        .networkReady          = true,
        .dimensionPending      = false,
        .injectionPending      = false,
        .readerBoundaryPending = false,
        .readersExhausted      = false,
        .seekTargetTick        = -1,
    };
}

keyframe::CameraRenderState viewpoint(float fov = 70.0f) {
    return keyframe::CameraRenderState{1.0f, 2.0f, 3.0f, 10.0f, -5.0f, 0.0f, fov};
}

TEST(ReplayExportTimelineStateTest, BeginRejectedUnlessInactiveAndHealthy) {
    ReplayExportTimelineState state;
    auto const                guard = settled();

    EXPECT_FALSE(state.begin(4, Settle{.active = false, .totalTicks = 100}));
    EXPECT_EQ(state.phase(), Phase::Inactive);

    Settle failed = guard;
    failed.failed = true;
    EXPECT_FALSE(state.begin(4, failed));

    EXPECT_TRUE(state.begin(4, guard));
    EXPECT_EQ(state.phase(), Phase::Initializing);
    EXPECT_EQ(state.targetTick(), 4);
    EXPECT_TRUE(state.forceSnapshot());
    EXPECT_TRUE(state.seekRequested());

    EXPECT_FALSE(state.begin(6, guard));
    EXPECT_EQ(state.targetTick(), 4);
}

TEST(ReplayExportTimelineStateTest, BeginClampsStartTickToTimeline) {
    ReplayExportTimelineState state;

    EXPECT_TRUE(state.begin(-8, settled(0, 20)));
    EXPECT_EQ(state.targetTick(), 0);

    state.end();
    EXPECT_TRUE(state.begin(500, settled(0, 20)));
    EXPECT_EQ(state.targetTick(), 20);
}

TEST(ReplayExportTimelineStateTest, CutSeekRequiresActiveTimelineAndReentersInitializing) {
    ReplayExportTimelineState state;
    auto const                guard = settled();

    EXPECT_FALSE(state.beginCutSeek(3, guard, true));
    EXPECT_EQ(state.phase(), Phase::Inactive);

    EXPECT_TRUE(state.begin(0, guard));
    auto const finished = state.prepare(0, settled(0));
    EXPECT_EQ(finished.state, TickState::Ready);
    EXPECT_TRUE(state.finishInitialization(settled(0)));
    EXPECT_EQ(state.phase(), Phase::Continuous);

    EXPECT_TRUE(state.beginCutSeek(12, guard, false));
    EXPECT_EQ(state.phase(), Phase::Initializing);
    EXPECT_EQ(state.targetTick(), 12);
    EXPECT_FALSE(state.forceSnapshot());
    EXPECT_TRUE(state.seekRequested());

    Settle failed = guard;
    failed.failed = true;
    EXPECT_FALSE(state.beginCutSeek(1, failed, true));
    EXPECT_EQ(state.targetTick(), 12);
}

TEST(ReplayExportTimelineStateTest, PrepareUnavailableWhenInactiveAndFailedBeforeInactive) {
    ReplayExportTimelineState state;

    auto const idle = state.prepare(5, settled());
    EXPECT_EQ(idle.state, TickState::Unavailable);
    EXPECT_FALSE(idle.seekRequest.has_value());

    EXPECT_TRUE(state.begin(0, settled()));
    Settle dead = settled();
    dead.failed = true;
    EXPECT_EQ(state.prepare(0, dead).state, TickState::Failed);

    state.end();
    Settle inactive = settled();
    inactive.active = false;
    EXPECT_EQ(state.prepare(0, inactive).state, TickState::Unavailable);
}

TEST(ReplayExportTimelineStateTest, InitializingRejectsTickThatDiffersFromTarget) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(7, settled()));

    auto const result = state.prepare(8, settled(0));
    EXPECT_EQ(result.state, TickState::Invalid);
    EXPECT_EQ(state.targetTick(), 7);
    EXPECT_FALSE(result.seekRequest.has_value());
}

TEST(ReplayExportTimelineStateTest, InitializingWaitsWhileWorldOrNetworkIsMissing) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(4, settled()));

    Settle world      = settled(0);
    world.worldJoined = false;
    EXPECT_EQ(state.prepare(4, world).state, TickState::Waiting);

    world.worldJoined = true;
    world.worldReady  = false;
    EXPECT_EQ(state.prepare(4, world).state, TickState::Waiting);

    world.worldReady   = true;
    world.networkReady = false;
    auto const result  = state.prepare(4, world);
    EXPECT_EQ(result.state, TickState::Waiting);
    EXPECT_FALSE(result.seekRequest.has_value());
    EXPECT_FALSE(result.keepExportSeek);
}

TEST(ReplayExportTimelineStateTest, InitializingKeepsQueuedSeekAndCorrectsItsTick) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(9, settled()));

    Settle queued        = settled(0);
    queued.pendingSeek   = 3;
    auto const corrected = state.prepare(9, queued);
    EXPECT_EQ(corrected.state, TickState::Waiting);
    EXPECT_TRUE(corrected.keepExportSeek);
    ASSERT_TRUE(corrected.seekRequest.has_value());
    EXPECT_EQ(*corrected.seekRequest, 9);
    EXPECT_TRUE(state.seekRequested());

    queued.pendingSeek  = 9;
    auto const matching = state.prepare(9, queued);
    EXPECT_EQ(matching.state, TickState::Waiting);
    EXPECT_TRUE(matching.keepExportSeek);
    EXPECT_FALSE(matching.seekRequest.has_value());
}

TEST(ReplayExportTimelineStateTest, InitializingWaitsOnLandingDimensionAndInjection) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(2, settled()));

    Settle landing         = settled(0);
    landing.seekTargetTick = 2;
    EXPECT_EQ(state.prepare(2, landing).state, TickState::Waiting);

    landing.seekTargetTick   = -1;
    landing.dimensionPending = true;
    EXPECT_EQ(state.prepare(2, landing).state, TickState::Waiting);

    landing.dimensionPending = false;
    landing.injectionPending = true;
    EXPECT_EQ(state.prepare(2, landing).state, TickState::Waiting);
}

TEST(ReplayExportTimelineStateTest, ReaderBoundaryWaitsAndReadyReportsNoSeek) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(5, settled()));

    Settle boundary                = settled(5);
    boundary.readerBoundaryPending = true;
    auto const waiting             = state.prepare(5, boundary);
    EXPECT_EQ(waiting.state, TickState::Waiting);
    EXPECT_FALSE(waiting.seekRequest.has_value());

    auto const ready = state.prepare(5, settled(5));
    EXPECT_EQ(ready.state, TickState::Ready);
    EXPECT_FALSE(ready.seekRequest.has_value());
    EXPECT_FALSE(ready.keepExportSeek);
}

TEST(ReplayExportTimelineStateTest, ExhaustedReaderStillAllowsCaptureOfLastCommittedTick) {
    ReplayExportTimelineState state;
    ASSERT_TRUE(state.begin(3, settled()));
    ASSERT_TRUE(state.finishInitialization(settled(3)));

    auto boundary             = settled(4);
    boundary.readersExhausted = true;
    auto const frame          = state.prepare(4, boundary);
    EXPECT_EQ(frame.state, TickState::Ready);
    EXPECT_FALSE(frame.seekRequest.has_value());
    EXPECT_EQ(state.prepare(4, boundary).state, TickState::Ready);
    EXPECT_EQ(state.prepare(5, boundary).state, TickState::Failed);
}

TEST(ReplayExportTimelineStateTest, ExhaustedReadersFailAndShortfallRequestsSeek) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(6, settled()));

    Settle exhausted           = settled(2);
    exhausted.readersExhausted = true;
    EXPECT_EQ(state.prepare(6, exhausted).state, TickState::Failed);
    EXPECT_TRUE(state.seekRequested());

    auto const behind = state.prepare(6, settled(2));
    EXPECT_EQ(behind.state, TickState::Waiting);
    ASSERT_TRUE(behind.seekRequest.has_value());
    EXPECT_EQ(*behind.seekRequest, 6);
    EXPECT_TRUE(state.seekRequested());
    EXPECT_EQ(state.phase(), Phase::Initializing);
}

TEST(ReplayExportTimelineStateTest, ContinuousRejectsBackwardTicksAndStraySeeks) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(0, settled()));
    EXPECT_TRUE(state.finishInitialization(settled(0)));

    EXPECT_EQ(state.prepare(0, settled(0)).state, TickState::Ready);

    Settle ahead = settled(4);
    EXPECT_EQ(state.prepare(3, ahead).state, TickState::Invalid);
    EXPECT_EQ(state.targetTick(), 0);

    EXPECT_EQ(state.prepare(2, settled(4)).state, TickState::Invalid);

    EXPECT_TRUE(state.prepare(4, settled(4)).state == TickState::Ready);
    EXPECT_EQ(state.targetTick(), 4);

    Settle stray      = settled(4);
    stray.pendingSeek = 9;
    EXPECT_EQ(state.prepare(6, stray).state, TickState::Failed);
    EXPECT_EQ(state.targetTick(), 6);

    stray.pendingSeek    = -1;
    stray.seekTargetTick = 6;
    EXPECT_EQ(state.prepare(6, stray).state, TickState::Failed);
}

TEST(ReplayExportTimelineStateTest, ContinuousWaitsWithoutQueuingSeek) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(0, settled()));
    EXPECT_TRUE(state.finishInitialization(settled(0)));

    Settle blocked           = settled(1);
    blocked.dimensionPending = true;
    auto const dimension     = state.prepare(3, blocked);
    EXPECT_EQ(dimension.state, TickState::Waiting);
    EXPECT_FALSE(dimension.seekRequest.has_value());
    EXPECT_EQ(state.targetTick(), 3);

    blocked.dimensionPending = false;
    blocked.injectionPending = true;
    EXPECT_EQ(state.prepare(3, blocked).state, TickState::Waiting);

    blocked.injectionPending      = false;
    blocked.readerBoundaryPending = true;
    EXPECT_EQ(state.prepare(3, blocked).state, TickState::Waiting);

    Settle exhausted           = settled(1);
    exhausted.readersExhausted = true;
    EXPECT_EQ(state.prepare(3, exhausted).state, TickState::Failed);

    auto const advancing = state.prepare(3, settled(1));
    EXPECT_EQ(advancing.state, TickState::Waiting);
    EXPECT_FALSE(advancing.seekRequest.has_value());
    EXPECT_FALSE(state.seekRequested());
}

TEST(ReplayExportTimelineStateTest, FinishInitializationRequiresLandedSettledTick) {
    ReplayExportTimelineState state;
    auto const                ready = settled(4);

    EXPECT_FALSE(state.finishInitialization(ready));

    EXPECT_TRUE(state.begin(4, settled()));
    EXPECT_FALSE(state.finishInitialization(settled(3)));

    Settle pending      = ready;
    pending.pendingSeek = 4;
    EXPECT_FALSE(state.finishInitialization(pending));

    pending.pendingSeek    = -1;
    pending.seekTargetTick = 4;
    EXPECT_FALSE(state.finishInitialization(pending));

    pending.seekTargetTick   = -1;
    pending.dimensionPending = true;
    EXPECT_FALSE(state.finishInitialization(pending));

    pending.dimensionPending = false;
    pending.injectionPending = true;
    EXPECT_FALSE(state.finishInitialization(pending));

    pending.injectionPending      = false;
    pending.readerBoundaryPending = true;
    EXPECT_FALSE(state.finishInitialization(pending));

    pending.readerBoundaryPending = false;
    pending.failed                = true;
    EXPECT_FALSE(state.finishInitialization(pending));

    EXPECT_TRUE(state.finishInitialization(ready));
    EXPECT_EQ(state.phase(), Phase::Continuous);
    EXPECT_FALSE(state.seekRequested());
    EXPECT_FALSE(state.forceSnapshot());
    EXPECT_FALSE(state.finishInitialization(ready));
}

TEST(ReplayExportTimelineStateTest, EndResetsTimelineShotAndViewpoint) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(5, settled()));
    state.setCameraViewpoint(viewpoint());
    EXPECT_TRUE(state.setCompatCamera(core::model::CameraKeyframeMode::ThirdPerson, std::string{"mob"}));

    state.end();
    EXPECT_EQ(state.phase(), Phase::Inactive);
    EXPECT_EQ(state.targetTick(), -1);
    EXPECT_FALSE(state.forceSnapshot());
    EXPECT_FALSE(state.seekRequested());
    EXPECT_FALSE(state.cameraViewpoint().has_value());
    EXPECT_EQ(state.shotMode(), core::model::CameraKeyframeMode::Interpolated);
    EXPECT_FALSE(state.shotSubject().has_value());

    EXPECT_TRUE(state.begin(1, settled()));
    EXPECT_EQ(state.phase(), Phase::Initializing);
}

TEST(ReplayExportTimelineStateTest, ClearSeekRequestedLeavesTheTimelineIntact) {
    ReplayExportTimelineState state;
    EXPECT_TRUE(state.begin(5, settled()));
    state.setCameraViewpoint(viewpoint());

    state.clearSeekRequested();
    EXPECT_FALSE(state.seekRequested());
    EXPECT_EQ(state.phase(), Phase::Initializing);
    EXPECT_EQ(state.targetTick(), 5);
    EXPECT_TRUE(state.forceSnapshot());
    ASSERT_TRUE(state.cameraViewpoint().has_value());
}

TEST(ReplayExportTimelineStateTest, ViewpointSanitizerDropsNonFiniteAndOutOfRangeFov) {
    ReplayExportTimelineState state;
    state.setCameraViewpoint(viewpoint());
    ASSERT_TRUE(state.cameraViewpoint().has_value());
    EXPECT_FLOAT_EQ(state.cameraViewpoint()->fov, 70.0f);

    auto broken = viewpoint();
    broken.yaw  = std::numeric_limits<float>::quiet_NaN();
    state.setCameraViewpoint(broken);
    EXPECT_FALSE(state.cameraViewpoint().has_value());

    state.setCameraViewpoint(viewpoint(1.0f));
    EXPECT_FALSE(state.cameraViewpoint().has_value());
    state.setCameraViewpoint(viewpoint(179.0f));
    EXPECT_FALSE(state.cameraViewpoint().has_value());

    state.setCameraViewpoint(viewpoint(1.5f));
    ASSERT_TRUE(state.cameraViewpoint().has_value());
    EXPECT_FLOAT_EQ(state.cameraViewpoint()->x, 1.0f);

    auto infinite = viewpoint();
    infinite.z    = std::numeric_limits<float>::infinity();
    state.setCameraViewpoint(infinite);
    EXPECT_FALSE(state.cameraViewpoint().has_value());

    state.setCameraViewpoint(std::nullopt);
    EXPECT_FALSE(state.cameraViewpoint().has_value());
}

TEST(ReplayExportTimelineStateTest, CompatCameraReportsChangeOnly) {
    ReplayExportTimelineState state;
    EXPECT_EQ(state.shotMode(), core::model::CameraKeyframeMode::Interpolated);
    EXPECT_FALSE(state.shotSubject().has_value());

    EXPECT_FALSE(state.setCompatCamera(core::model::CameraKeyframeMode::Interpolated, std::nullopt));

    EXPECT_TRUE(state.setCompatCamera(core::model::CameraKeyframeMode::FirstPerson, std::string{"hero"}));
    EXPECT_EQ(state.shotMode(), core::model::CameraKeyframeMode::FirstPerson);
    ASSERT_TRUE(state.shotSubject().has_value());
    EXPECT_EQ(*state.shotSubject(), "hero");

    EXPECT_FALSE(state.setCompatCamera(core::model::CameraKeyframeMode::FirstPerson, std::string{"hero"}));
    EXPECT_TRUE(state.setCompatCamera(core::model::CameraKeyframeMode::FirstPerson, std::nullopt));
    EXPECT_FALSE(state.shotSubject().has_value());
}

} // namespace
} // namespace playback::core::replay
