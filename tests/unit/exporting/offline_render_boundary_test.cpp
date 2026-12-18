#include "fakes/FakeGame.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/OfflineRenderClockState.h"
#include "playback/exporting/OfflineRenderRetryPolicy.h"
#include "playback/exporting/OfflineRenderTimeState.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::exporting {
namespace {

ExportFramePlan makeFrame(uint64_t index, int64_t tick) {
    ExportFramePlan frame;
    frame.replayTickNumerator   = tick;
    frame.replayTickDenominator = 1;
    frame.clientTickNumerator   = tick;
    frame.clientTickDenominator = 1;
    frame.ticket.frameIndex     = index;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(index);
    frame.ticket.ptsDenominator = 1;
    return frame;
}

class OfflineRenderBoundaryTest : public ::testing::Test, public testing::ReplayTestContext {
protected:
    testing::ScopedTempDir dir;
    core::replay::Replayer replay{ctx};
    OfflineRenderBoundary  boundary{ctx, replay};
    ExportSettings         settings;

    void SetUp() override {
        game::fake::setSurfaceMetrics(ctx, {16, 16});
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Boundary", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int i = 0; i < 40; ++i) writer.recordTick();
        auto const path = dir.child("boundary.playback");
        ASSERT_TRUE(writer.finishAndSave(path));
        ASSERT_TRUE(replay.start(path));
        testing::makeReadyReplayWorld(replay);
        while (game::fake::runNextTask(ctx)) {}
        for (int i = 0; i < 16 && !replay.isReadyForExport(); ++i) {
            testing::driveTick(replay);
            testing::driveUpdate(replay);
            while (game::fake::runNextTask(ctx)) {}
        }
        ASSERT_TRUE(replay.isReadyForExport());
        settings.format       = ExportFormat::PngSequence;
        settings.container    = ExportContainer::PngSequence;
        settings.videoCodec   = ExportVideoCodec::Png;
        settings.endTick      = 40;
        settings.warmupFrames = 3;
    }

    void deliver(ExportFramePlan const& frame) {
        for (int i = 0; i < 256; ++i) {
            while (game::fake::runNextTask(ctx)) {}
            testing::driveUpdate(replay);
            auto const       now = game::system::steadyNowNs(ctx);
            game::TickSample tick{
                static_cast<uint64_t>(now / 16'000'000),
                0.016,
                now,
                game::client::sessionState(ctx).guard,
                game::fake::replayState(ctx).simulation.grantTick
            };
            if (boundary.beforeTick(tick, replay.appliedTick())) {
                replay.onTick(tick);
                boundary.afterTick(tick, replay.appliedTick());
            }
            ASSERT_NE(boundary.advance(frame), OfflineRenderStepResult::Failed) << boundary.status().message;
            if (boundary.lastWaitReason() != OfflineRenderWaitReason::CapturePending) continue;
            auto const captured = boundary.finishDownload();
            ASSERT_TRUE(captured.has_value()) << boundary.status().message;
            EXPECT_EQ(captured->ticket.frameIndex, frame.ticket.frameIndex);
            EXPECT_EQ(captured->ticket.ptsNumerator, frame.ticket.ptsNumerator);
            EXPECT_EQ(captured->ticket.ptsDenominator, frame.ticket.ptsDenominator);
            EXPECT_EQ(captured->pixels.size(), size_t{captured->width} * captured->height * 4);
            EXPECT_FALSE(boundary.beginDrain());
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::FrameSubmitted);
            return;
        }
        FAIL() << "Capture did not complete";
    }
};

TEST_F(OfflineRenderBoundaryTest, FailedBindingAndMissingCaptureLeaveReplayIdle) {
    auto before                        = replay.presentation();
    before.visibility.hiddenRuntimeIds = {71, 72};
    ASSERT_TRUE(game::isOk(replay.present(game::client::sessionState(ctx).guard, before)));
    game::fake::failNextCall(ctx, "beginOfflineRender", game::ErrorCode::Failed);
    EXPECT_FALSE(boundary.open(2, settings, {}));
    EXPECT_EQ(boundary.status().error, OfflineRenderBoundaryError::CaptureUnavailable);
    auto caps                   = game::client::capabilities(ctx);
    caps.frameCapture.available = false;
    game::fake::setCapabilities(ctx, caps);
    EXPECT_FALSE(boundary.open(2, settings, {}));
    EXPECT_EQ(boundary.status().error, OfflineRenderBoundaryError::CaptureUnavailable);
    EXPECT_FALSE(game::fake::exportEcoMode(ctx));
    EXPECT_EQ(replay.presentation().visibility.hiddenRuntimeIds, before.visibility.hiddenRuntimeIds);
    EXPECT_EQ(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
}

TEST_F(OfflineRenderBoundaryTest, SsaaRequiresExplicitSizeAndCapturesAtOutputResolution) {
    settings.ssaa = 2;
    EXPECT_FALSE(boundary.open(2, settings, {}));
    settings.resolutionX = 12;
    settings.resolutionY = 8;
    ASSERT_TRUE(boundary.open(2, settings, {}));
    deliver(makeFrame(0, 0));
    auto const captures = game::fake::actions(ctx).captures;
    ASSERT_EQ(captures.size(), 1u);
    EXPECT_EQ(captures.front().targetWidth, 12u);
    EXPECT_EQ(captures.front().targetHeight, 8u);
}

TEST_F(OfflineRenderBoundaryTest, WarmupPrecedesOrderedFramesAndDrain) {
    ASSERT_TRUE(boundary.open(2, settings, {}));
    EXPECT_NE(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
    EXPECT_EQ(boundary.status().warmupFramesRemaining, settings.warmupFrames);
    EXPECT_EQ(boundary.advance(makeFrame(0, 0)), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::ReplayPreparation);
    EXPECT_TRUE(game::fake::actions(ctx).captures.empty());
    for (int i = 0; i < 3; ++i) deliver(makeFrame(i, i));
    auto const actions = game::fake::actions(ctx);
    ASSERT_GE(actions.renders.size(), settings.warmupFrames);
    for (uint32_t i = 0; i < settings.warmupFrames; ++i) EXPECT_EQ(actions.renders[i].pass, game::RenderPass::Warmup);
    ASSERT_EQ(actions.captures.size(), 3u);
    for (size_t i = 0; i < actions.captures.size(); ++i) EXPECT_EQ(actions.captures[i].frameIndex, i);
    EXPECT_EQ(replay.appliedTick(), 2);
    ASSERT_TRUE(boundary.beginDrain());
    EXPECT_TRUE(boundary.isDrained());
    boundary.close();
    EXPECT_EQ(boundary.status().state, OfflineRenderBoundaryState::Closed);
    EXPECT_EQ(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
}

TEST_F(OfflineRenderBoundaryTest, TimelapseJumpSeeksAndCancelReleasesGate) {
    auto before                        = replay.presentation();
    before.visibility.hiddenRuntimeIds = {71, 72};
    ASSERT_TRUE(game::isOk(replay.present(game::client::sessionState(ctx).guard, before)));
    state::editing::model::EditorStateExt project;
    project.freezeTrack.present = project.freezeTrack.enabled = true;
    project.timelapseTrack.present = project.timelapseTrack.enabled = true;
    project.timelapseTrack.keysByTick.emplace(0, state::editing::model::TimelapseKeyframe{0});
    project.timelapseTrack.keysByTick.emplace(40, state::editing::model::TimelapseKeyframe{10});
    ASSERT_TRUE(boundary.open(2, settings, project));
    deliver(makeFrame(0, 0));
    EXPECT_EQ(boundary.advance(makeFrame(1, 6)), OfflineRenderStepResult::Waiting);
    EXPECT_TRUE(replay.isSeekPending());
    deliver(makeFrame(1, 6));
    EXPECT_EQ(replay.appliedTick(), 6);
    boundary.cancel();
    EXPECT_EQ(replay.presentation().visibility.hiddenRuntimeIds, before.visibility.hiddenRuntimeIds);
    EXPECT_EQ(replay.presentation().visibility.hideSubject, before.visibility.hideSubject);
    EXPECT_EQ(replay.presentation().camera.thirdPerson, before.camera.thirdPerson);
    EXPECT_EQ(boundary.status().state, OfflineRenderBoundaryState::Cancelled);
    EXPECT_FALSE(game::fake::replayState(ctx).simulation.gateClientTicks);
    EXPECT_FALSE(game::fake::exportEcoMode(ctx));
    EXPECT_EQ(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
}

TEST_F(OfflineRenderBoundaryTest, OpenPublishesExportCameraTimelineAndCloseResetsIt) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 40;
    state::editing::model::CameraEntity camera;
    camera.id   = "camera_1";
    camera.name = "Camera 1";
    state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.name    = "Clip 1";
    clip.inTick  = 0;
    clip.outTick = 40;
    camera.clips.push_back(clip);
    state::editing::model::CameraKeyframe key;
    key.mode     = state::editing::model::CameraKeyframeMode::Interpolated;
    key.position = {12.5f, 75.0f, -3.5f};
    key.yaw      = 45.0f;
    key.pitch    = -15.0f;
    key.roll     = 5.0f;
    key.fov      = 55.0f;
    camera.keysByTick.emplace(0, key);
    project.cameras.push_back(std::move(camera));
    state::editing::ClipOps::ensureDefaultScene(project, "Scene 1", "Clip 1");

    ASSERT_TRUE(boundary.open(4, settings, project));
    EXPECT_TRUE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    auto const viewpoint = replay.exportCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 12.5f);
    EXPECT_FLOAT_EQ(viewpoint->y, 75.0f);
    EXPECT_FLOAT_EQ(viewpoint->z, -3.5f);
    EXPECT_FLOAT_EQ(viewpoint->yaw, 45.0f);
    EXPECT_FLOAT_EQ(viewpoint->pitch, -15.0f);
    EXPECT_FLOAT_EQ(viewpoint->roll, 5.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 55.0f);

    deliver(makeFrame(0, 0));
    auto cut    = makeFrame(1, 15);
    cut.hardCut = true;
    EXPECT_EQ(boundary.advance(cut), OfflineRenderStepResult::Waiting);
    EXPECT_TRUE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    EXPECT_EQ(boundary.status().warmupFramesRemaining, settings.warmupFrames);
    boundary.close();
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
}

TEST(OfflineRenderRetryPolicyTest, LostSceneDelayDefaultsAdaptsClampsAndWrapsRing) {
    OfflineRenderRetryPolicy policy;
    EXPECT_EQ(policy.lostSceneRetryDelay(), OfflineRenderRetryPolicy::kMaxLostSceneRetryDelay);

    for (size_t i = 0; i + 1 < OfflineRenderRetryPolicy::kMinSceneLatencySamples; ++i) {
        policy.recordSceneLatency(std::chrono::milliseconds(100));
        EXPECT_EQ(policy.lostSceneRetryDelay(), OfflineRenderRetryPolicy::kMaxLostSceneRetryDelay);
    }

    // 8th sample activates adaptive delay: 100ms * 3 = 300ms.
    policy.recordSceneLatency(std::chrono::milliseconds(100));
    EXPECT_EQ(policy.lostSceneRetryDelay(), std::chrono::milliseconds(300));

    // Negative and tiny samples clamp to min delay once large samples age out; high samples clamp to max delay.
    policy.recordSceneLatency(std::chrono::milliseconds(900));
    EXPECT_EQ(policy.lostSceneRetryDelay(), OfflineRenderRetryPolicy::kMaxLostSceneRetryDelay);

    // Push 64 tiny/negative samples to wrap the entire ring buffer and evict the 900ms spike.
    for (size_t i = 0; i < OfflineRenderRetryPolicy::kSceneLatencyWindow; ++i) {
        policy.recordSceneLatency(i == 0 ? std::chrono::milliseconds(-50) : std::chrono::milliseconds(20));
    }
    EXPECT_EQ(policy.lostSceneRetryDelay(), OfflineRenderRetryPolicy::kMinLostSceneRetryDelay);

    // One moderate sample (150ms * 3 = 450ms) becomes the new window maximum.
    policy.recordSceneLatency(std::chrono::milliseconds(150));
    EXPECT_EQ(policy.lostSceneRetryDelay(), std::chrono::milliseconds(450));
}

TEST(OfflineRenderRetryPolicyTest, EvaluateAndRecordRetryEnforcesDelaysOverlaysAndCaps) {
    OfflineRenderRetryPolicy policy;
    for (size_t i = 0; i < OfflineRenderRetryPolicy::kMinSceneLatencySamples; ++i) {
        policy.recordSceneLatency(std::chrono::milliseconds(200));
    }
    // Adaptive lost delay is 200ms * 3 = 600ms.
    EXPECT_EQ(policy.lostSceneRetryDelay(), std::chrono::milliseconds(600));

    auto const                            t0             = std::chrono::steady_clock::time_point{};
    std::chrono::steady_clock::time_point retryStartedAt = {};
    uint32_t                              sceneRetries   = 0;

    // Early-submit delay: 249ms is not due, 250ms is due.
    auto const earlyTooSoon =
        policy.evaluateAndRecordRetry(t0 + std::chrono::milliseconds(249), t0, retryStartedAt, sceneRetries, true, 0);
    EXPECT_FALSE(earlyTooSoon.shouldRetry);
    EXPECT_EQ(sceneRetries, 0u);

    auto const earlyDue =
        policy.evaluateAndRecordRetry(t0 + std::chrono::milliseconds(250), t0, retryStartedAt, sceneRetries, true, 0);
    EXPECT_TRUE(earlyDue.shouldRetry);
    EXPECT_TRUE(earlyDue.early);
    EXPECT_EQ(earlyDue.attempt, 1u);
    EXPECT_EQ(earlyDue.waitedMs, 250);
    EXPECT_EQ(earlyDue.retryingMs, 0);
    EXPECT_EQ(sceneRetries, 1u);
    EXPECT_EQ(retryStartedAt, t0 + std::chrono::milliseconds(250));

    // Adaptive lost-scene delay: 599ms with < 3 overlays is not due, 600ms is due.
    auto const render2     = t0 + std::chrono::milliseconds(300);
    auto const lostTooSoon = policy.evaluateAndRecordRetry(
        render2 + std::chrono::milliseconds(599),
        render2,
        retryStartedAt,
        sceneRetries,
        false,
        OfflineRenderRetryPolicy::kLostSceneOverlaySubmits - 1
    );
    EXPECT_FALSE(lostTooSoon.shouldRetry);
    EXPECT_EQ(sceneRetries, 1u);

    auto const lostDue = policy.evaluateAndRecordRetry(
        render2 + std::chrono::milliseconds(600),
        render2,
        retryStartedAt,
        sceneRetries,
        false,
        0
    );
    EXPECT_TRUE(lostDue.shouldRetry);
    EXPECT_FALSE(lostDue.early);
    EXPECT_EQ(lostDue.attempt, 2u);
    EXPECT_EQ(lostDue.waitedMs, 600);
    EXPECT_EQ(lostDue.retryingMs, 650);
    EXPECT_EQ(sceneRetries, 2u);

    // Overlay submit threshold (>= 3) triggers immediately even at 1ms elapsed.
    auto const render3    = t0 + std::chrono::milliseconds(1000);
    auto const overlayDue = policy.evaluateAndRecordRetry(
        render3 + std::chrono::milliseconds(1),
        render3,
        retryStartedAt,
        sceneRetries,
        false,
        OfflineRenderRetryPolicy::kLostSceneOverlaySubmits
    );
    EXPECT_TRUE(overlayDue.shouldRetry);
    EXPECT_FALSE(overlayDue.early);
    EXPECT_EQ(overlayDue.attempt, 3u);
    EXPECT_EQ(overlayDue.waitedMs, 1);
    EXPECT_EQ(sceneRetries, 3u);

    // Duration cap (120s from retryStartedAt) blocks further retries.
    auto const durationCapped = policy.evaluateAndRecordRetry(
        retryStartedAt + OfflineRenderRetryPolicy::kMaxSceneRetryDuration,
        retryStartedAt + OfflineRenderRetryPolicy::kMaxSceneRetryDuration - std::chrono::milliseconds(10),
        retryStartedAt,
        sceneRetries,
        false,
        OfflineRenderRetryPolicy::kLostSceneOverlaySubmits
    );
    EXPECT_FALSE(durationCapped.shouldRetry);
    EXPECT_EQ(sceneRetries, 3u);

    // Retry count cap blocks further retries even within the duration window.
    uint32_t   maxRetries  = OfflineRenderRetryPolicy::kMaxMissedSceneRetries;
    auto const countCapped = policy.evaluateAndRecordRetry(
        retryStartedAt + std::chrono::milliseconds(1000),
        retryStartedAt,
        retryStartedAt,
        maxRetries,
        true,
        OfflineRenderRetryPolicy::kLostSceneOverlaySubmits
    );
    EXPECT_FALSE(countCapped.shouldRetry);
    EXPECT_EQ(maxRetries, OfflineRenderRetryPolicy::kMaxMissedSceneRetries);
}

TEST(OfflineRenderRetryPolicyTest, CompletedFrameStatsAndTakeSummaryAndReset) {
    OfflineRenderRetryPolicy policy;
    auto const               t0             = std::chrono::steady_clock::time_point{};
    auto                     retryStartedAt = t0;
    uint32_t                 sceneRetries   = 0;

    // Trigger one early retry and one lost retry.
    auto const d1 = policy.evaluateAndRecordRetry(
        t0 + OfflineRenderRetryPolicy::kMissedSceneRetryDelay,
        t0,
        retryStartedAt,
        sceneRetries,
        true,
        0
    );
    EXPECT_TRUE(d1.shouldRetry);
    auto const d2 = policy.evaluateAndRecordRetry(
        t0 + std::chrono::milliseconds(300),
        t0 + std::chrono::milliseconds(290),
        retryStartedAt,
        sceneRetries,
        false,
        OfflineRenderRetryPolicy::kLostSceneOverlaySubmits
    );
    EXPECT_TRUE(d2.shouldRetry);

    // Zero-retry completion is ignored.
    policy.noteCompletedFrameRetries(10, 0, std::chrono::milliseconds(50));
    policy.noteCompletedFrameRetries(11, 2, std::chrono::milliseconds(400));
    policy.noteCompletedFrameRetries(12, 5, std::chrono::milliseconds(1200));
    // Equal or lower retry count does not overwrite worst frame.
    policy.noteCompletedFrameRetries(13, 5, std::chrono::milliseconds(9000));
    policy.noteCompletedFrameRetries(14, 1, std::chrono::milliseconds(100));

    // Also fill latency samples so we can verify takeSummaryAndReset resets latency history too.
    for (size_t i = 0; i < OfflineRenderRetryPolicy::kMinSceneLatencySamples; ++i) {
        policy.recordSceneLatency(std::chrono::milliseconds(100));
    }
    EXPECT_EQ(policy.lostSceneRetryDelay(), std::chrono::milliseconds(300));

    auto const summary = policy.takeSummaryAndReset();
    EXPECT_EQ(summary.earlyRetries, 1u);
    EXPECT_EQ(summary.lostRetries, 1u);
    EXPECT_EQ(summary.framesRetried, 4u);
    EXPECT_EQ(summary.maxFrameRetries, 5u);
    EXPECT_EQ(summary.maxFrameRetriesFrame, 12u);
    EXPECT_EQ(summary.maxFrameRetrying, std::chrono::milliseconds(1200));

    // After reset, summary is zeroed and lostSceneRetryDelay returns default max.
    EXPECT_EQ(policy.lostSceneRetryDelay(), OfflineRenderRetryPolicy::kMaxLostSceneRetryDelay);
    auto const afterReset = policy.takeSummaryAndReset();
    EXPECT_EQ(afterReset.earlyRetries, 0u);
    EXPECT_EQ(afterReset.lostRetries, 0u);
    EXPECT_EQ(afterReset.framesRetried, 0u);
    EXPECT_EQ(afterReset.maxFrameRetries, 0u);
    EXPECT_EQ(afterReset.maxFrameRetriesFrame, 0u);
    EXPECT_EQ(afterReset.maxFrameRetrying, std::chrono::steady_clock::duration::zero());
}

TEST(OfflineRenderTimeStateTest, BeginEndLifecycleAndIdleNoOps) {
    OfflineRenderTimeState state;
    auto const             t0     = std::chrono::steady_clock::time_point{};
    int const              screen = 0;

    // Closed state is a no-op for all mutators and step queries.
    EXPECT_FALSE(state.isOpen());
    EXPECT_FALSE(state.end());
    EXPECT_FALSE(state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0).stepped);
    EXPECT_FALSE(state.advanceForNativeFrame(t0 + std::chrono::milliseconds(16)));
    EXPECT_FALSE(state.takeScreenStep(&screen).has_value());
    EXPECT_FALSE(state.takeRenderSceneStep().has_value());
    EXPECT_EQ(state.interfaceTime(), std::chrono::nanoseconds::zero());
    EXPECT_EQ(state.stats().advances, 0u);

    // begin opens once; repeated begin while open returns false.
    EXPECT_TRUE(state.begin(t0));
    EXPECT_TRUE(state.isOpen());
    EXPECT_FALSE(state.begin(t0 + std::chrono::milliseconds(5)));

    auto const step = state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(10));
    EXPECT_TRUE(step.stepped);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(50));
    EXPECT_EQ(state.stats().advances, 1u);

    // end closes session while preserving stats and interfaceTime for logging.
    EXPECT_TRUE(state.end());
    EXPECT_FALSE(state.isOpen());
    EXPECT_FALSE(state.end());
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(50));
    EXPECT_EQ(state.stats().advances, 1u);
    EXPECT_FALSE(state.takeRenderSceneStep().has_value());
    EXPECT_FALSE(state.takeScreenStep(&screen).has_value());

    // Next begin resets stats and interfaceTime.
    EXPECT_TRUE(state.begin(t0 + std::chrono::milliseconds(20)));
    EXPECT_EQ(state.interfaceTime(), std::chrono::nanoseconds::zero());
    EXPECT_EQ(state.stats().advances, 0u);
    EXPECT_FALSE(state.stats().captureSeen);
}

TEST(OfflineRenderTimeStateTest, AdvanceWarmupCaptureAndSceneStepConsumption) {
    OfflineRenderTimeState state;
    auto const             t0 = std::chrono::steady_clock::time_point{};
    EXPECT_TRUE(state.begin(t0));

    // Before any render advance, takeRenderSceneStep returns nullopt.
    EXPECT_FALSE(state.takeRenderSceneStep().has_value());

    // Warmup with large delta (4 ticks = 0.2s): scene step is 0ns, interfaceTime advances 200ms, vibrant capped at
    // 0.1s.
    auto const warmupStep =
        state.advance(OfflineRenderClockKind::Warmup, 4.0f, true, t0 + std::chrono::milliseconds(10));
    EXPECT_TRUE(warmupStep.stepped);
    EXPECT_NEAR(warmupStep.seconds, 0.2, 1e-9);
    EXPECT_NEAR(warmupStep.vibrantSeconds, kVibrantMaxStepSeconds, 1e-9);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(200));

    auto const warmupScene = state.takeRenderSceneStep();
    ASSERT_TRUE(warmupScene.has_value());
    EXPECT_EQ(*warmupScene, std::chrono::nanoseconds::zero());
    state.finishRender();
    EXPECT_FALSE(state.takeRenderSceneStep().has_value());

    // Capture with 1 tick (0.05s): first takeRenderSceneStep consumes 50ms, second in same render gets 0ns.
    auto const captureStep =
        state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(20));
    EXPECT_TRUE(captureStep.stepped);
    EXPECT_NEAR(captureStep.seconds, 0.05, 1e-9);
    EXPECT_NEAR(captureStep.vibrantSeconds, 0.05, 1e-9);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(250));

    auto const firstTick = state.takeRenderSceneStep();
    ASSERT_TRUE(firstTick.has_value());
    EXPECT_EQ(*firstTick, std::chrono::milliseconds(50));

    auto const secondTick = state.takeRenderSceneStep();
    ASSERT_TRUE(secondTick.has_value());
    EXPECT_EQ(*secondTick, std::chrono::nanoseconds::zero());

    // finishRender clears the active render scene step.
    state.finishRender();
    EXPECT_FALSE(state.takeRenderSceneStep().has_value());

    // ExtraRender with zero delta does not step clocks or interfaceTime, yields 0ns scene step.
    auto const zeroStep =
        state.advance(OfflineRenderClockKind::ExtraRender, 0.0f, false, t0 + std::chrono::milliseconds(30));
    EXPECT_FALSE(zeroStep.stepped);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(250));
    auto const zeroScene = state.takeRenderSceneStep();
    ASSERT_TRUE(zeroScene.has_value());
    EXPECT_EQ(*zeroScene, std::chrono::nanoseconds::zero());
    state.finishRender();

    EXPECT_EQ(state.stats().advances, 2u);
    EXPECT_NEAR(state.stats().expectedSeconds, 0.25, 1e-9);
}

TEST(OfflineRenderTimeStateTest, ScreenStepDeltaTrackingAndNativeFrames) {
    OfflineRenderTimeState state;
    auto const             t0      = std::chrono::steady_clock::time_point{};
    int const              screenA = 1;
    int const              screenB = 2;
    EXPECT_TRUE(state.begin(t0));

    // Advance 50ms, first render of screenA sees 0ns (emplaced at current interfaceTime).
    EXPECT_TRUE(state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(10)).stepped);
    auto const a0 = state.takeScreenStep(&screenA);
    ASSERT_TRUE(a0.has_value());
    EXPECT_EQ(*a0, std::chrono::nanoseconds::zero());

    // Advance another 100ms (2 ticks); screenA sees 100ms delta, screenB first render sees 0ns.
    EXPECT_TRUE(state.advance(OfflineRenderClockKind::Capture, 2.0f, true, t0 + std::chrono::milliseconds(20)).stepped);
    auto const a1 = state.takeScreenStep(&screenA);
    auto const b0 = state.takeScreenStep(&screenB);
    ASSERT_TRUE(a1.has_value());
    ASSERT_TRUE(b0.has_value());
    EXPECT_EQ(*a1, std::chrono::milliseconds(100));
    EXPECT_EQ(*b0, std::chrono::nanoseconds::zero());

    // Native frame adds real elapsed time since lastFrameAt (t0 + 20ms -> t0 + 55ms = 35ms).
    EXPECT_TRUE(state.advanceForNativeFrame(t0 + std::chrono::milliseconds(55)));
    EXPECT_EQ(state.stats().nativeFrames, 1u);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(185));

    // Non-monotonic timestamp clamps elapsed to 0ns.
    EXPECT_TRUE(state.advanceForNativeFrame(t0 + std::chrono::milliseconds(40)));
    EXPECT_EQ(state.stats().nativeFrames, 2u);
    EXPECT_EQ(state.interfaceTime(), std::chrono::milliseconds(185));

    // Both screens now observe the 35ms native frame delta independently.
    auto const a2 = state.takeScreenStep(&screenA);
    auto const b1 = state.takeScreenStep(&screenB);
    ASSERT_TRUE(a2.has_value());
    ASSERT_TRUE(b1.has_value());
    EXPECT_EQ(*a2, std::chrono::milliseconds(35));
    EXPECT_EQ(*b1, std::chrono::milliseconds(35));
    EXPECT_EQ(state.stats().screenRenders, 5u);
}

TEST(OfflineRenderTimeStateTest, CaptureGapAndExtraPerCaptureStats) {
    OfflineRenderTimeState state;
    auto const             t0 = std::chrono::steady_clock::time_point{};
    EXPECT_TRUE(state.begin(t0));

    // Warmup before first capture does not count toward capture gaps.
    (void)state.advance(OfflineRenderClockKind::Warmup, 1.0f, true, t0 + std::chrono::milliseconds(1));
    EXPECT_FALSE(state.stats().captureSeen);
    EXPECT_EQ(state.stats().captureGaps, 0u);

    // First capture starts tracking.
    (void)state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(2));
    EXPECT_TRUE(state.stats().captureSeen);
    EXPECT_EQ(state.stats().captureGaps, 0u);
    EXPECT_EQ(state.stats().sinceCapture, 0u);

    // 3 non-first-capture renders (1 retry capture + 1 extra + 1 keepalive) before second capture.
    (void)state.advance(OfflineRenderClockKind::Capture, 0.0f, false, t0 + std::chrono::milliseconds(3));
    (void)state.advance(OfflineRenderClockKind::ExtraRender, 0.0f, true, t0 + std::chrono::milliseconds(4));
    (void)state.advance(OfflineRenderClockKind::KeepAlive, 0.0f, false, t0 + std::chrono::milliseconds(5));
    EXPECT_EQ(state.stats().sinceCapture, 3u);

    // Second capture records gap of 3.
    (void)state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(6));
    EXPECT_EQ(state.stats().captureGaps, 1u);
    EXPECT_EQ(state.stats().extraPerCaptureMin, 3u);
    EXPECT_EQ(state.stats().extraPerCaptureMax, 3u);

    // 1 extra render before third capture -> min becomes 1, max stays 3.
    (void)state.advance(OfflineRenderClockKind::ExtraRender, 0.0f, true, t0 + std::chrono::milliseconds(7));
    (void)state.advance(OfflineRenderClockKind::Capture, 1.0f, true, t0 + std::chrono::milliseconds(8));
    EXPECT_EQ(state.stats().captureGaps, 2u);
    EXPECT_EQ(state.stats().extraPerCaptureMin, 1u);
    EXPECT_EQ(state.stats().extraPerCaptureMax, 3u);

    auto const captureIdx = static_cast<size_t>(OfflineRenderClockKind::Capture);
    auto const extraIdx   = static_cast<size_t>(OfflineRenderClockKind::ExtraRender);
    auto const keepIdx    = static_cast<size_t>(OfflineRenderClockKind::KeepAlive);
    auto const warmupIdx  = static_cast<size_t>(OfflineRenderClockKind::Warmup);
    EXPECT_EQ(state.stats().tokens[captureIdx], 3u);
    EXPECT_EQ(state.stats().renders[captureIdx], 4u);
    EXPECT_EQ(state.stats().tokens[extraIdx], 2u);
    EXPECT_EQ(state.stats().renders[extraIdx], 2u);
    EXPECT_EQ(state.stats().renders[keepIdx], 1u);
    EXPECT_EQ(state.stats().tokens[warmupIdx], 1u);
    EXPECT_EQ(state.stats().renders[warmupIdx], 1u);
}

TEST(OfflineRenderClockStateTest, PublishBusyRejectionAndCaptureArmGating) {
    OfflineRenderClockState state;
    auto const              t0 = std::chrono::steady_clock::time_point{};

    OfflineRenderClockSample sample{};
    sample.replayTime = core::replay::ReplaySampleTime{10, 1};
    sample.clientTime = core::replay::ReplaySampleTime{10, 1};
    sample.deltaTicks = 1.0f;
    sample.wholeTicks = 1;
    sample.frameIndex = 7;
    sample.kind       = OfflineRenderClockKind::Capture;

    OfflineRenderClockToken token1{};
    EXPECT_EQ(state.publish(sample, nullptr, 100u, false, t0, token1), OfflineRenderClockPublishResult::Published);
    EXPECT_TRUE(static_cast<bool>(token1));
    EXPECT_NE(token1.id, 0u);

    // Publishing while active returns Busy and clears outToken.
    OfflineRenderClockToken busyToken{999u};
    EXPECT_EQ(state.publish(sample, nullptr, 101u, false, t0, busyToken), OfflineRenderClockPublishResult::Busy);
    EXPECT_FALSE(static_cast<bool>(busyToken));
    EXPECT_EQ(busyToken.id, 0u);

    // Capture sample cannot be acquired until armed.
    EXPECT_FALSE(state.acquireForRender().has_value());
    EXPECT_FALSE(state.markCaptureArmed(OfflineRenderClockToken{token1.id + 1}));
    EXPECT_TRUE(state.markCaptureArmed(token1));

    auto const acquired = state.acquireForRender();
    ASSERT_TRUE(acquired.has_value());
    EXPECT_EQ(acquired->token.id, token1.id);
    EXPECT_NE(acquired->renderSerial, 0u);
    EXPECT_TRUE(acquired->firstRender);
    EXPECT_FLOAT_EQ(acquired->sample.deltaTicks, 1.0f);
    EXPECT_EQ(acquired->sample.wholeTicks, 1);

    // Complete the capture render; a capture-carrying sample renders only once until retried or cleared.
    auto const completedGen =
        state.completeRender(acquired->token, acquired->renderSerial, true, t0 + std::chrono::milliseconds(5));
    ASSERT_TRUE(completedGen.has_value());
    EXPECT_EQ(*completedGen, 100u);
    EXPECT_FALSE(state.acquireForRender().has_value());
}

TEST(OfflineRenderClockStateTest, AcquireSubsequentRendersKeepAliveAndForgetLastRender) {
    OfflineRenderClockState state;
    auto const              t0 = std::chrono::steady_clock::time_point{};

    OfflineRenderClockSample warmup{};
    warmup.replayTime = core::replay::ReplaySampleTime{5, 1};
    warmup.clientTime = core::replay::ReplaySampleTime{5, 1};
    warmup.deltaTicks = 1.5f;
    warmup.wholeTicks = 2;
    warmup.frameIndex = 3;
    warmup.kind       = OfflineRenderClockKind::Warmup;

    // Warmup has captureGeneration == 0 so it does not require capture arming and repeats until cleared.
    OfflineRenderClockToken token{};
    EXPECT_EQ(state.publish(warmup, nullptr, 0u, false, t0, token), OfflineRenderClockPublishResult::Published);
    EXPECT_FALSE(state.markCaptureArmed(token));

    auto const first = state.acquireForRender();
    ASSERT_TRUE(first.has_value());
    EXPECT_TRUE(first->firstRender);
    EXPECT_FLOAT_EQ(first->sample.deltaTicks, 1.5f);
    EXPECT_EQ(first->sample.wholeTicks, 2);
    EXPECT_FALSE(
        state.completeRender(first->token, first->renderSerial, true, t0 + std::chrono::milliseconds(1)).has_value()
    );

    // Subsequent render of the same step zeroes deltaTicks/wholeTicks and sets firstRender = false.
    auto const second = state.acquireForRender();
    ASSERT_TRUE(second.has_value());
    EXPECT_FALSE(second->firstRender);
    EXPECT_NE(second->renderSerial, first->renderSerial);
    EXPECT_FLOAT_EQ(second->sample.deltaTicks, 0.0f);
    EXPECT_EQ(second->sample.wholeTicks, 0);

    // KeepAlive redraw reuses last render with kind=KeepAlive, renderSerial=0, deltaTicks=0, wholeTicks=0.
    auto const redraw = state.acquireRedrawOfLastRender();
    ASSERT_TRUE(redraw.has_value());
    EXPECT_EQ(redraw->token.id, token.id);
    EXPECT_EQ(redraw->sample.kind, OfflineRenderClockKind::KeepAlive);
    EXPECT_EQ(redraw->renderSerial, 0u);
    EXPECT_FALSE(redraw->firstRender);
    EXPECT_FLOAT_EQ(redraw->sample.deltaTicks, 0.0f);
    EXPECT_EQ(redraw->sample.wholeTicks, 0);

    state.forgetLastRender();
    EXPECT_FALSE(state.acquireRedrawOfLastRender().has_value());
}

TEST(OfflineRenderClockStateTest, RenderProgressAndCheckAppliedCameraFailureLatch) {
    OfflineRenderClockState state;
    auto const              t0 = std::chrono::steady_clock::time_point{};

    auto appliedFlag   = std::make_shared<std::atomic_bool>(false);
    auto cameraContext = std::make_shared<keyframe::CameraTimelineRenderContext>(keyframe::CameraTimelineRenderContext{
        core::replay::ReplaySampleTime{12, 1},
        keyframe::CameraTimelineSource::Export,
        0u,
        std::nullopt,
        appliedFlag,
        42u,
    });

    OfflineRenderClockSample sample{};
    sample.replayTime = core::replay::ReplaySampleTime{12, 1};
    sample.clientTime = core::replay::ReplaySampleTime{12, 1};
    sample.frameIndex = 42u;
    sample.kind       = OfflineRenderClockKind::Capture;

    OfflineRenderClockToken token{};
    ASSERT_EQ(state.publish(sample, cameraContext, 200u, true, t0, token), OfflineRenderClockPublishResult::Published);
    ASSERT_TRUE(state.markCaptureArmed(token));
    auto const acquired = state.acquireForRender();
    ASSERT_TRUE(acquired.has_value());

    // Mismatched serials are ignored.
    EXPECT_FALSE(state.recordGameRenderStart(token, acquired->renderSerial + 1, 1u));
    EXPECT_FALSE(state.markRenderReady(token, acquired->renderSerial + 1, true));
    EXPECT_TRUE(state.recordGameRenderStart(token, acquired->renderSerial, 1u));

    bool     shouldLogFailure{false};
    uint64_t failureFrame{0};
    // Not ready or returned yet -> false without logging failure.
    EXPECT_FALSE(state.checkApplied(token, shouldLogFailure, failureFrame));
    EXPECT_FALSE(shouldLogFailure);

    EXPECT_TRUE(state.markRenderReady(token, acquired->renderSerial, true));
    EXPECT_FALSE(state.checkApplied(token, shouldLogFailure, failureFrame));
    EXPECT_FALSE(shouldLogFailure);

    ASSERT_TRUE(
        state.completeRender(token, acquired->renderSerial, true, t0 + std::chrono::milliseconds(10)).has_value()
    );

    // Camera required but appliedFlag is false -> first check latches failure log, second check suppresses duplicate.
    EXPECT_FALSE(state.checkApplied(token, shouldLogFailure, failureFrame));
    EXPECT_TRUE(shouldLogFailure);
    EXPECT_EQ(failureFrame, 42u);

    EXPECT_FALSE(state.checkApplied(token, shouldLogFailure, failureFrame));
    EXPECT_FALSE(shouldLogFailure);
    EXPECT_EQ(failureFrame, 0u);

    // Setting appliedFlag true causes checkApplied to succeed.
    appliedFlag->store(true, std::memory_order_release);
    EXPECT_TRUE(state.checkApplied(token, shouldLogFailure, failureFrame));
    EXPECT_FALSE(shouldLogFailure);
}

TEST(OfflineRenderClockStateTest, RetryRotationClearAndResetCleanup) {
    OfflineRenderClockState state;
    auto const              t0 = std::chrono::steady_clock::time_point{};

    auto appliedFlag   = std::make_shared<std::atomic_bool>(true);
    auto cameraContext = std::make_shared<keyframe::CameraTimelineRenderContext>(keyframe::CameraTimelineRenderContext{
        core::replay::ReplaySampleTime{20, 1},
        keyframe::CameraTimelineSource::Export,
        0u,
        std::nullopt,
        appliedFlag,
        99u,
    });

    OfflineRenderClockSample sample{};
    sample.replayTime = core::replay::ReplaySampleTime{20, 1};
    sample.clientTime = core::replay::ReplaySampleTime{20, 1};
    sample.deltaTicks = 1.0f;
    sample.wholeTicks = 1;
    sample.frameIndex = 99u;
    sample.kind       = OfflineRenderClockKind::Capture;

    OfflineRenderClockToken token{};
    ASSERT_EQ(state.publish(sample, cameraContext, 300u, true, t0, token), OfflineRenderClockPublishResult::Published);
    ASSERT_TRUE(state.markCaptureArmed(token));
    auto const first = state.acquireForRender();
    ASSERT_TRUE(first.has_value());
    ASSERT_TRUE(state.markRenderReady(token, first->renderSerial, true));
    ASSERT_EQ(state.completeRender(token, first->renderSerial, true, t0 + std::chrono::milliseconds(10)), 300u);

    // Not due yet (early=true requires 250ms or 3 overlays).
    uint64_t nextGen  = 301u;
    auto     notReady = state.evaluateAndBeginRetry(token, t0 + std::chrono::milliseconds(100), true, true, 0u, [&] {
        return nextGen++;
    });
    EXPECT_FALSE(notReady.retry.shouldRetry);
    EXPECT_EQ(nextGen, 301u);

    // Trigger retry after 300ms: rotates capture generation, resets appliedFlag, and allows re-acquire.
    auto retryDecision = state.evaluateAndBeginRetry(token, t0 + std::chrono::milliseconds(310), true, true, 1u, [&] {
        return nextGen++;
    });
    EXPECT_TRUE(retryDecision.retry.shouldRetry);
    EXPECT_TRUE(retryDecision.retry.early);
    EXPECT_EQ(retryDecision.retry.attempt, 1u);
    EXPECT_EQ(retryDecision.newCaptureGeneration, 301u);
    EXPECT_EQ(retryDecision.frameIndex, 99u);
    EXPECT_EQ(retryDecision.overlaysAfterPermit, 1u);
    EXPECT_FALSE(appliedFlag->load(std::memory_order_acquire));

    auto const second = state.acquireForRender();
    ASSERT_TRUE(second.has_value());
    EXPECT_FALSE(second->firstRender);
    EXPECT_FLOAT_EQ(second->sample.deltaTicks, 0.0f);
    EXPECT_EQ(second->sample.wholeTicks, 0);
    ASSERT_EQ(state.completeRender(token, second->renderSerial, true, t0 + std::chrono::milliseconds(320)), 301u);

    // Clear returns cameraContext and latest captureGeneration, and records retry stats.
    auto const cleared = state.clear(token, t0 + std::chrono::milliseconds(360), t0 + std::chrono::milliseconds(335));
    EXPECT_TRUE(cleared.existed);
    EXPECT_EQ(cleared.cameraContext.get(), cameraContext.get());
    EXPECT_EQ(cleared.captureGeneration, 301u);

    auto const summary = state.takeRetrySummaryAndReset();
    EXPECT_EQ(summary.framesRetried, 1u);
    EXPECT_EQ(summary.earlyRetries, 1u);
    EXPECT_EQ(summary.maxFrameRetries, 1u);
    EXPECT_EQ(summary.maxFrameRetriesFrame, 99u);

    // Publish another sample and verify reset clears both active and last-rendered sample.
    OfflineRenderClockToken token2{};
    ASSERT_EQ(
        state.publish(sample, cameraContext, 400u, false, t0 + std::chrono::milliseconds(400), token2),
        OfflineRenderClockPublishResult::Published
    );
    EXPECT_TRUE(state.acquireRedrawOfLastRender().has_value());
    auto const resetResult = state.reset();
    EXPECT_TRUE(resetResult.existed);
    EXPECT_EQ(resetResult.cameraContext.get(), cameraContext.get());
    EXPECT_EQ(resetResult.captureGeneration, 400u);
    EXPECT_FALSE(state.acquireRedrawOfLastRender().has_value());
    EXPECT_FALSE(state.acquireForRender().has_value());
}

} // namespace
} // namespace playback::exporting
