#include "fakes/FakeGame.h"
#include "playback/core/replay/Replayer.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <string>

namespace playback::exporting {
namespace {

struct BoundaryFixture : testing::ReplayTestContext {
    testing::ScopedTempDir dir;
    core::replay::Replayer replay{ctx};
    OfflineRenderBoundary  boundary{ctx, replay};
    ExportFramePlan        frame{};

    void open() {
        game::fake::setSurfaceMetrics(ctx, {16, 16});
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Boundary", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int tick = 0; tick < 20; ++tick) writer.recordTick();
        auto const path = dir.child("boundary.playback");
        std::string error;
        ASSERT_TRUE(writer.finishAndSave(path, &error)) << error;
        ASSERT_TRUE(replay.start(path));
        testing::makeReadyReplayWorld(replay);
        while (game::fake::runNextTask(ctx)) {}
        for (int i = 0; i < 16 && !replay.isReadyForExport(); ++i) {
            testing::driveTick(replay);
            testing::driveUpdate(replay);
            while (game::fake::runNextTask(ctx)) {}
        }
        ASSERT_TRUE(replay.isReadyForExport());
        ExportSettings settings;
        settings.format       = ExportFormat::PngSequence;
        settings.container    = ExportContainer::PngSequence;
        settings.videoCodec   = ExportVideoCodec::Png;
        settings.endTick      = 20;
        settings.warmupFrames = 1;
        frame.replayTickDenominator = frame.clientTickDenominator = frame.ticket.ptsDenominator = 1;
        ASSERT_TRUE(boundary.open(2, settings, {})) << boundary.status().message;
    }

    OfflineRenderStepResult step() {
        while (game::fake::runNextTask(ctx)) {}
        testing::driveUpdate(replay);
        auto const now = game::system::steadyNowNs(ctx);
        game::TickSample tick{static_cast<uint64_t>(now / 16'000'000), 0.016, now,
                              game::client::sessionState(ctx).guard, game::fake::replayState(ctx).simulation.grantTick};
        if (boundary.beforeTick(tick, replay.appliedTick())) {
            replay.onTick(tick);
            boundary.afterTick(tick, replay.appliedTick());
        }
        return boundary.advance(frame);
    }

    void waitFor(OfflineRenderWaitReason reason) {
        for (int i = 0; i < 128 && boundary.lastWaitReason() != reason; ++i) {
            ASSERT_NE(step(), OfflineRenderStepResult::Failed) << boundary.status().message;
        }
        ASSERT_EQ(boundary.lastWaitReason(), reason);
    }

    void expectFault(OfflineRenderBoundaryError expected, std::string const& message) {
        auto const status = boundary.status();
        EXPECT_EQ(status.state, OfflineRenderBoundaryState::Faulted);
        EXPECT_EQ(status.error, expected);
        EXPECT_EQ(status.message, message);
        EXPECT_FALSE(game::fake::exportEcoMode(ctx));
        EXPECT_FALSE(game::fake::replayState(ctx).simulation.gateClientTicks);
        EXPECT_EQ(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
    }
};

TEST(OfflineRenderBoundaryFaultTest, WarmupReceiptFailureClosesBeforeCapture) {
    BoundaryFixture f;
    f.open();
    game::fake::RenderInputs inputs;
    inputs.renderError = game::makeError(game::ErrorCode::Failed, {}, "renderSample", "warm-up rejected");
    game::fake::setRenderInputs(f.ctx, inputs);
    f.waitFor(OfflineRenderWaitReason::WarmupCpu);
    EXPECT_EQ(f.step(), OfflineRenderStepResult::Failed);
    f.expectFault(OfflineRenderBoundaryError::CaptureFailed, "warm-up rejected");
    EXPECT_TRUE(game::fake::actions(f.ctx).captures.empty());
}

TEST(OfflineRenderBoundaryFaultTest, BusyWarmupRetriesButUnappliedClockFaults) {
    BoundaryFixture f;
    f.open();
    game::fake::failNextCall(f.ctx, "renderSample", game::ErrorCode::Busy);
    game::fake::RenderInputs inputs;
    inputs.clockApplied = false;
    game::fake::setRenderInputs(f.ctx, inputs);
    f.waitFor(OfflineRenderWaitReason::WarmupCpu);
    EXPECT_TRUE(game::fake::actions(f.ctx).renders.empty());
    EXPECT_EQ(f.step(), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(game::fake::actions(f.ctx).renders.size(), 1u);
    EXPECT_EQ(f.step(), OfflineRenderStepResult::Failed);
    f.expectFault(OfflineRenderBoundaryError::ClockUnavailable, "Offline scene did not apply its clock");
}

TEST(OfflineRenderBoundaryFaultTest, UncollectedCaptureTimesOutOnlyAfterThirtySeconds) {
    BoundaryFixture f;
    f.open();
    f.waitFor(OfflineRenderWaitReason::CapturePending);
    ASSERT_EQ(game::fake::actions(f.ctx).captures.size(), 1u);
    auto const now = game::system::steadyNowNs(f.ctx);
    game::fake::setSteadyNowNs(f.ctx, now + 30'000'000'000LL);
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(f.boundary.status().state, OfflineRenderBoundaryState::AwaitingDownload);
    game::fake::setSteadyNowNs(f.ctx, now + 31'000'000'000LL);
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Failed);
    f.expectFault(OfflineRenderBoundaryError::CaptureFailed, "Export capture receipt timed out");
    EXPECT_FALSE(f.boundary.finishDownload().has_value());
}

TEST(OfflineRenderBoundaryFaultTest, FailedCaptureReceiptCannotSubmitFrame) {
    BoundaryFixture f;
    f.open();
    game::fake::RenderInputs inputs;
    inputs.captureError = game::makeError(game::ErrorCode::Failed, {}, "requestFrameCapture", "readback lost");
    game::fake::setRenderInputs(f.ctx, inputs);
    f.waitFor(OfflineRenderWaitReason::CapturePending);
    EXPECT_FALSE(f.boundary.finishDownload().has_value());
    f.expectFault(OfflineRenderBoundaryError::CaptureFailed, "readback lost");
}

TEST(OfflineRenderBoundaryFaultTest, SeekWaitsForTicksAndOnlyMatchingGrantAdvancesNextFrame) {
    BoundaryFixture f;
    f.open();
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(f.boundary.lastWaitReason(), OfflineRenderWaitReason::ReplayPreparation);
    EXPECT_TRUE(game::fake::actions(f.ctx).captures.empty());
    f.waitFor(OfflineRenderWaitReason::CapturePending);
    ASSERT_TRUE(f.boundary.finishDownload().has_value());
    ASSERT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::FrameSubmitted);
    f.frame.ticket.frameIndex = f.frame.ticket.ptsNumerator = 1;
    f.frame.replayTickNumerator = f.frame.clientTickNumerator = 1;
    f.waitFor(OfflineRenderWaitReason::NativeTick);
    auto const grant = game::fake::replayState(f.ctx).simulation.grantTick;
    ASSERT_TRUE(grant.has_value());
    game::TickSample stale{};
    stale.guard = game::client::sessionState(f.ctx).guard;
    stale.offlineTick = *grant + 1;
    EXPECT_FALSE(f.boundary.beforeTick(stale, f.replay.appliedTick()));
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(game::fake::actions(f.ctx).captures.size(), 1u);
    f.waitFor(OfflineRenderWaitReason::CapturePending);
    EXPECT_EQ(f.replay.appliedTick(), 1);
    EXPECT_EQ(game::fake::actions(f.ctx).captures.size(), 2u);
    ASSERT_TRUE(f.boundary.finishDownload().has_value());
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::FrameSubmitted);
}

TEST(OfflineRenderBoundaryFaultTest, ChangedDimensionReleasesGateAndWarmsNewSurface) {
    BoundaryFixture f;
    f.open();
    f.waitFor(OfflineRenderWaitReason::WarmupUi);
    ASSERT_TRUE(game::fake::replayState(f.ctx).simulation.gateClientTicks);
    auto world = game::client::sessionState(f.ctx);
    ++world.guard.dimensionId;
    world.worldReady = false;
    game::fake::setSessionState(f.ctx, world);
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(f.boundary.lastWaitReason(), OfflineRenderWaitReason::DimensionTransition);
    EXPECT_FALSE(game::fake::replayState(f.ctx).simulation.gateClientTicks);
    EXPECT_FALSE(game::fake::exportEcoMode(f.ctx));
    world.worldReady = true;
    game::fake::setSessionState(f.ctx, world);
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(f.boundary.lastWaitReason(), OfflineRenderWaitReason::UiStable);
    EXPECT_TRUE(game::fake::exportEcoMode(f.ctx));
    EXPECT_EQ(f.boundary.status().warmupStableFrames, 0u);
    EXPECT_TRUE(game::fake::actions(f.ctx).captures.empty());
    f.waitFor(OfflineRenderWaitReason::CapturePending);
    EXPECT_TRUE(game::fake::replayState(f.ctx).simulation.gateClientTicks);
    EXPECT_TRUE(f.boundary.finishDownload().has_value());
}

TEST(OfflineRenderBoundaryFaultTest, CancelDuringWarmupClosesPendingRenderAndTimelineOnce) {
    BoundaryFixture f;
    f.open();
    game::fake::RenderInputs inputs;
    inputs.autoComplete = false;
    game::fake::setRenderInputs(f.ctx, inputs);
    f.waitFor(OfflineRenderWaitReason::WarmupCpu);
    game::fake::clearTrace(f.ctx);
    f.boundary.cancel();
    f.boundary.cancel();
    EXPECT_EQ(f.boundary.status().state, OfflineRenderBoundaryState::Cancelled);
    EXPECT_EQ(f.replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
    EXPECT_FALSE(game::fake::replayState(f.ctx).simulation.gateClientTicks);
    EXPECT_FALSE(game::fake::completeNextRender(f.ctx));
    auto const trace = game::fake::traceSnapshot(f.ctx);
    EXPECT_EQ(std::count(trace.begin(), trace.end(), "endOfflineRender"), 1);
    EXPECT_EQ(f.boundary.advance(f.frame), OfflineRenderStepResult::Failed);
}

} // namespace
} // namespace playback::exporting
