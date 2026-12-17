#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/SoftwareOfflineRender.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/models/EditorStateExt.h"

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

namespace playback::exporting {
namespace {

class CountingCapture final : public visuals::IExportFrameCapture {
public:
    [[nodiscard]] bool openExportCapture(uint32_t, uint32_t, std::optional<uint32_t>) override {
        captureStatus.state = visuals::FrameTapState::Active;
        return true;
    }
    void               closeExportCapture() override { captureStatus = {}; }
    [[nodiscard]] bool armExportCapture(visuals::FrameTicket const& ticket) override {
        armedTicket         = ticket;
        captureStatus.armed = true;
        return true;
    }
    [[nodiscard]] std::optional<visuals::CapturedFrame> collectExportFrame(std::chrono::milliseconds) override {
        if (readyFrames.empty()) return std::nullopt;
        auto frame = std::move(readyFrames.front());
        readyFrames.pop_front();
        captureStatus.bufferedFrames = static_cast<uint32_t>(readyFrames.size());
        return frame;
    }
    [[nodiscard]] visuals::FrameTapStatus exportCaptureStatus() const override { return captureStatus; }
    [[nodiscard]] bool                    canCaptureSubmittedScene() const override { return true; }
    void                                  pollFrameCapture() override { ++pollCount; }

    std::optional<visuals::FrameTicket> armedTicket;
    std::deque<visuals::CapturedFrame>  readyFrames;
    visuals::FrameTapStatus             captureStatus{};
    uint32_t                            pollCount{};
};

struct Counters {
    uint64_t                              updates{};
    uint64_t                              presented{};
    std::chrono::steady_clock::time_point clock{};
    CountingCapture                       capture;
    // The session whose applied tick the gate reports. A client update moves it, as the game tick does.
    testing::fakes::FakeReplaySession* session{};

    [[nodiscard]] SoftwareOfflineRenderSources
    sources(SoftwareOfflineRenderTimingMode mode = SoftwareOfflineRenderTimingMode::SoftwareCounters) {
        SoftwareOfflineRenderSources wired;
        wired.timingMode          = mode;
        wired.clientUpdateCount   = [this] { return updates; };
        wired.presentedFrameCount = [this] { return presented; };
        wired.now                 = [this] { return clock; };
        wired.sessionTick         = [this] { return session ? session->appliedTick : 0; };
        wired.capture             = &capture;
        return wired;
    }

    // One executed client update. The game tick advances the applied replay tick inside that update, so the fake does
    // the same before the gate is asked whether the request completed.
    void runClientUpdate() {
        ++updates;
        if (session && session->appliedTick < std::numeric_limits<int>::max()) ++session->appliedTick;
    }

    // One pass of the game loop: the client update runs, then the compositor presents. The boundary's tick gate waits
    // on the first and its clock sample is applied by the second, so a simulated frame has to do both, in that order.
    void runOneFrame() {
        runClientUpdate();
        ++presented;
    }
};

OfflineRenderClockSample sampleAt(int64_t tick) {
    OfflineRenderClockSample sample;
    sample.replayTime = core::replay::ReplaySampleTime{tick, 1};
    sample.clientTime = core::replay::ReplaySampleTime{tick, 1};
    sample.kind       = OfflineRenderClockKind::Capture;
    return sample;
}

ExportFramePlan frameAt(uint64_t index, int64_t tick) {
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

TEST(SoftwareOfflineRenderTest, PresentedCounterAloneOnlyMakesSoftwareClockAvailable) {
    SoftwareOfflineRenderSources sources;
    sources.presentedFrameCount = [] { return uint64_t{1}; };
    sources.timingMode          = SoftwareOfflineRenderTimingMode::NativeRequired;
    EXPECT_FALSE(makeSoftwareExportDriverPlatformPort(sources).isOfflineRenderClockAvailable());
    sources.isOfflineRenderClockInstalled = [] { return false; };
    sources.hookOfflineRenderClock        = [](bool) { return true; };
    EXPECT_FALSE(makeSoftwareExportDriverPlatformPort(sources).isOfflineRenderClockAvailable());
    sources.timingMode = SoftwareOfflineRenderTimingMode::SoftwareCounters;
    EXPECT_TRUE(makeSoftwareExportDriverPlatformPort(sources).isOfflineRenderClockAvailable());
}

TEST(SoftwareOfflineRenderTest, NativeRequiredRejectsMissingOrUnreadyClockDespiteCounters) {
    Counters counters;
    EXPECT_EQ(SoftwareOfflineRenderSources{}.timingMode, SoftwareOfflineRenderTimingMode::NativeRequired);
    for (bool bound : {false, true}) {
        auto sources = counters.sources(SoftwareOfflineRenderTimingMode::NativeRequired);
        if (bound) sources.isOfflineRenderClockInstalled = [] { return false; };
        auto const driver = makeSoftwareExportDriverPlatformPort(sources);
        auto const port   = makeSoftwareOfflineRenderPlatformPort(sources);
        counters.runOneFrame();
        EXPECT_FALSE(driver.isOfflineRenderClockInstalled());
        EXPECT_FALSE(port.isClockInstalled());
        OfflineRenderClockToken token;
        EXPECT_EQ(port.publishClockSample(sampleAt(1), token), OfflineRenderClockPublishResult::Unavailable);
        EXPECT_FALSE(token);
    }
}

TEST(SoftwareOfflineRenderTest, NativeRequiredRejectsMissingOrFailedClockHook) {
    Counters counters;
    auto     sources = counters.sources(SoftwareOfflineRenderTimingMode::NativeRequired);
    EXPECT_FALSE(makeSoftwareExportDriverPlatformPort(sources).hookOfflineRenderClock(true));
    bool requested{};
    sources.hookOfflineRenderClock = [&](bool enable) {
        requested = enable;
        return false;
    };
    EXPECT_FALSE(makeSoftwareExportDriverPlatformPort(sources).hookOfflineRenderClock(true));
    EXPECT_TRUE(requested);
}

TEST(SoftwareOfflineRenderTest, SoftwareCountersDriveClockAndTickWithoutNativeTiming) {
    Counters counters;
    auto     sources      = counters.sources(SoftwareOfflineRenderTimingMode::SoftwareCounters);
    sources.beginTickGate = [] { return false; };
    auto const port       = makeSoftwareOfflineRenderPlatformPort(sources);
    ASSERT_TRUE(port.isClockInstalled());
    ASSERT_TRUE(port.beginTickGate());
    runtime::OfflineReplayTickToken tick;
    OfflineRenderClockToken         sample;
    ASSERT_EQ(port.requestTick(tick), runtime::OfflineReplayTickRequestResult::Requested);
    ASSERT_EQ(port.publishClockSample(sampleAt(1), sample), OfflineRenderClockPublishResult::Published);
    EXPECT_FALSE(port.wasTickCompleted(tick));
    EXPECT_FALSE(port.wasSampleApplied(sample));
    counters.runOneFrame();
    EXPECT_TRUE(port.wasTickCompleted(tick));
    EXPECT_TRUE(port.wasSampleApplied(sample));
    port.clearClockSample(sample);
    port.endTickGate();
}

TEST(SoftwareOfflineRenderTest, TickGateUnavailableWithoutClientUpdates) {
    SoftwareOfflineRenderSources sources;
    sources.timingMode          = SoftwareOfflineRenderTimingMode::SoftwareCounters;
    sources.presentedFrameCount = [] { return uint64_t{0}; };
    auto const port             = makeSoftwareOfflineRenderPlatformPort(sources);

    EXPECT_FALSE(port.beginTickGate());
    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Unavailable);
    EXPECT_FALSE(token);
}

TEST(SoftwareOfflineRenderTest, TickGateCompletesOnlyAfterClientUpdateAdvances) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());

    EXPECT_TRUE(port.beginTickGate());
    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Requested);
    EXPECT_TRUE(token);
    EXPECT_FALSE(port.wasTickCompleted(token));
    EXPECT_FALSE(port.tickCompletion(token).has_value());

    ++counters.updates;

    EXPECT_TRUE(port.wasTickCompleted(token));
    auto const completion = port.tickCompletion(token);
    ASSERT_TRUE(completion.has_value());
    EXPECT_TRUE(completion->clientTickExecuted);
    // No session is bound, so both ends stay 0, the same as a tick that did not move.
    EXPECT_EQ(completion->replayTicksAdvanced(), 0);
    EXPECT_EQ(completion->replayTickBefore, 0);
    EXPECT_EQ(completion->replayTickAfter, 0);
}

TEST(SoftwareOfflineRenderTest, CompletionReportsSessionTickBeforeAndAfter) {
    Counters                          counters;
    testing::fakes::FakeReplaySession session;
    session.appliedTick = 4;
    counters.session    = &session;
    auto const port     = makeSoftwareOfflineRenderPlatformPort(counters.sources());

    EXPECT_TRUE(port.beginTickGate());
    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Requested);
    EXPECT_FALSE(port.wasTickCompleted(token));

    counters.runClientUpdate();

    auto const completion = port.tickCompletion(token);
    ASSERT_TRUE(completion.has_value());
    EXPECT_TRUE(completion->clientTickExecuted);
    EXPECT_EQ(completion->replayTickBefore, 4);
    EXPECT_EQ(completion->replayTickAfter, 5);
    EXPECT_EQ(completion->replayTicksAdvanced(), 1);
}

TEST(SoftwareOfflineRenderTest, NullSessionTickReportsZero) {
    Counters counters;
    auto     wired    = counters.sources();
    wired.sessionTick = {};
    auto const port   = makeSoftwareOfflineRenderPlatformPort(std::move(wired));

    EXPECT_TRUE(port.beginTickGate());
    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Requested);
    ++counters.updates;

    auto const completion = port.tickCompletion(token);
    ASSERT_TRUE(completion.has_value());
    EXPECT_TRUE(completion->clientTickExecuted);
    EXPECT_EQ(completion->replayTickBefore, 0);
    EXPECT_EQ(completion->replayTickAfter, 0);
    EXPECT_EQ(completion->replayTicksAdvanced(), 0);
}

TEST(SoftwareOfflineRenderTest, CompletedTickDoesNotSatisfyTheNextRequest) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());
    EXPECT_TRUE(port.beginTickGate());

    runtime::OfflineReplayTickToken first;
    EXPECT_EQ(port.requestTick(first), runtime::OfflineReplayTickRequestResult::Requested);
    ++counters.updates;
    ASSERT_TRUE(port.wasTickCompleted(first));

    runtime::OfflineReplayTickToken second;
    EXPECT_EQ(port.requestTick(second), runtime::OfflineReplayTickRequestResult::Requested);
    EXPECT_FALSE(port.wasTickCompleted(second));
    EXPECT_FALSE(port.tickCompletion(second).has_value());
    ++counters.updates;
    auto const completion = port.tickCompletion(second);
    ASSERT_TRUE(completion.has_value());
    EXPECT_EQ(completion->replayTicksAdvanced(), 0);
    EXPECT_TRUE(completion->clientTickExecuted);
    EXPECT_NE(completion->token, first.id);
}

TEST(SoftwareOfflineRenderTest, TickRequestIsBusyUntilTheArmedTickCompletes) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());
    EXPECT_TRUE(port.beginTickGate());

    runtime::OfflineReplayTickToken first;
    EXPECT_EQ(port.requestTick(first), runtime::OfflineReplayTickRequestResult::Requested);
    runtime::OfflineReplayTickToken second;
    EXPECT_EQ(port.requestTick(second), runtime::OfflineReplayTickRequestResult::Busy);
    EXPECT_FALSE(second);

    ++counters.updates;
    EXPECT_TRUE(port.wasTickCompleted(first));
    EXPECT_EQ(port.requestTick(second), runtime::OfflineReplayTickRequestResult::Requested);
}

TEST(SoftwareOfflineRenderTest, TickGateRejectsRequestsOnceEnded) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());
    EXPECT_TRUE(port.beginTickGate());
    EXPECT_FALSE(port.beginTickGate());
    port.endTickGate();

    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Unavailable);
    EXPECT_TRUE(port.beginTickGate());
}

TEST(SoftwareOfflineRenderTest, SampleAppliedOnlyAfterPresentedFrameAdvances) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());

    OfflineRenderClockToken token;
    EXPECT_EQ(port.publishClockSample(sampleAt(3), token), OfflineRenderClockPublishResult::Published);
    EXPECT_TRUE(token);
    EXPECT_FALSE(port.wasSampleApplied(token));

    ++counters.presented;

    EXPECT_TRUE(port.wasSampleApplied(token));
    port.clearClockSample(token);
    EXPECT_FALSE(port.wasSampleApplied(token));
}

TEST(SoftwareOfflineRenderTest, ClockPublishRejectsASecondSampleUntilCleared) {
    Counters   counters;
    auto const port = makeSoftwareOfflineRenderPlatformPort(counters.sources());

    OfflineRenderClockToken first;
    EXPECT_EQ(port.publishClockSample(sampleAt(1), first), OfflineRenderClockPublishResult::Published);
    OfflineRenderClockToken second;
    EXPECT_EQ(port.publishClockSample(sampleAt(2), second), OfflineRenderClockPublishResult::Busy);
    EXPECT_FALSE(second);

    port.clearClockSample(first);
    EXPECT_EQ(port.publishClockSample(sampleAt(2), second), OfflineRenderClockPublishResult::Published);
}

TEST(SoftwareOfflineRenderTest, ClockUnavailableWithoutPresentedFrameCount) {
    SoftwareOfflineRenderSources sources;
    sources.timingMode = SoftwareOfflineRenderTimingMode::SoftwareCounters;
    auto const port    = makeSoftwareOfflineRenderPlatformPort(sources);
    EXPECT_FALSE(port.isClockInstalled());

    OfflineRenderClockToken token;
    EXPECT_EQ(port.publishClockSample(sampleAt(1), token), OfflineRenderClockPublishResult::Unavailable);
    EXPECT_FALSE(token);
}

TEST(SoftwareOfflineRenderTest, ExecutorReportsExecutedOnceTheSharedSampleIsApplied) {
    Counters   counters;
    auto const state    = makeSoftwareOfflineRenderState(counters.sources());
    auto const port     = makeSoftwareOfflineRenderPlatformPort(state);
    auto const executor = makeSoftwareFrameExecutor(state);

    ExportSettings settings;
    settings.resolutionX = 320;
    settings.resolutionY = 180;
    EXPECT_TRUE(executor->open(settings, {}, std::nullopt));
    auto const opened = executor->status();
    EXPECT_TRUE(opened.open);
    EXPECT_TRUE(opened.uiStable);
    EXPECT_TRUE(executor->isUiStable());
    EXPECT_EQ(executor->extraRenders(), 0u);
    EXPECT_EQ(opened.renderWidth, 320u);

    OfflineRenderClockToken token;
    EXPECT_EQ(port.publishClockSample(sampleAt(4), token), OfflineRenderClockPublishResult::Published);
    EXPECT_EQ(executor->executeWarmup(token), OfflineRenderFrameExecutionResult::Waiting);
    ++counters.presented;
    EXPECT_EQ(executor->executeWarmup(token), OfflineRenderFrameExecutionResult::Executed);
    executor->completeWarmup();

    EXPECT_EQ(executor->executeSample(frameAt(7, 4), token), OfflineRenderFrameExecutionResult::Executed);
    executor->completeSample(frameAt(7, 4).ticket);
    executor->close();
    EXPECT_FALSE(executor->status().open);
}

TEST(SoftwareOfflineRenderTest, ExecutorWaitsWhenThePortHasNotSeenAPresentedFrame) {
    Counters   counters;
    auto const state    = makeSoftwareOfflineRenderState(counters.sources());
    auto const port     = makeSoftwareOfflineRenderPlatformPort(state);
    auto const executor = makeSoftwareFrameExecutor(state);
    EXPECT_TRUE(executor->open({}, {}, std::nullopt));

    OfflineRenderClockToken token;
    EXPECT_EQ(port.publishClockSample(sampleAt(1), token), OfflineRenderClockPublishResult::Published);
    EXPECT_EQ(executor->executeSample(frameAt(1, 1), token), OfflineRenderFrameExecutionResult::Waiting);
    EXPECT_EQ(executor->executeSample(frameAt(1, 1), {}), OfflineRenderFrameExecutionResult::Failed);
}

TEST(SoftwareOfflineRenderTest, DriverFactoryReportsInstalledGuardsAndBuildsBoundary) {
    Counters   counters;
    auto const port = makeSoftwareExportDriverPlatformPort(counters.sources());

    ASSERT_TRUE(port.isIdleDetectionGuardInstalled);
    EXPECT_TRUE(port.isIdleDetectionGuardInstalled());
    ASSERT_TRUE(port.isOfflineRenderClockInstalled);
    EXPECT_TRUE(port.isOfflineRenderClockInstalled());
    ASSERT_TRUE(port.hookOfflineRenderClock);
    EXPECT_TRUE(port.hookOfflineRenderClock(true));
    EXPECT_TRUE(port.hookOfflineRenderClock(false));
    EXPECT_FALSE(port.applyExportEcoMode);
    EXPECT_FALSE(port.exportBegin);
    EXPECT_FALSE(port.finalizeSidecar);
    EXPECT_TRUE(port.muxAudioIntoVideo);
    EXPECT_TRUE(port.mixExternalAudioForExport);

    testing::fakes::FakeReplaySession session;
    ASSERT_TRUE(port.makeRenderBoundary);
    auto const boundary = port.makeRenderBoundary(session);
    ASSERT_NE(boundary, nullptr);

    ExportSettings settings;
    settings.endTick      = 2;
    settings.warmupFrames = 0;
    EXPECT_TRUE(boundary->open(2, settings, {}));
    EXPECT_EQ(boundary->status().state, OfflineRenderBoundaryState::Ready);
    boundary->close();
}

// The fake session starts at applied tick 0 and prepareExportTick returns Ready, so the first frame's target is
// already reached. warmupFrames 0 only zeroes the frame budget; warmupComplete() still needs three stable frames.
//   WarmupCpu    initialization finishes in the same advance and executeWarmup waits for its sample.
//   WarmupUi     the present applies that sample. One stable frame is not the three the boundary requires.
//   WarmupCpu    the next warm-up sample is published and waits for its own present.
//   WarmupUi     the second stable frame. The next present is the third, which ends warm-up.
// A later advance of the same frame then publishes the capture sample. The session tick does not move: it was already
// on the frame target.

TEST(SoftwareOfflineRenderTest, InitializationObservedWhenSessionReachesTargetTick) {
    Counters                          counters;
    testing::fakes::FakeReplaySession session;
    counters.session            = &session;
    auto const            state = makeSoftwareOfflineRenderState(counters.sources());
    OfflineRenderBoundary boundary(
        session,
        makeSoftwareOfflineRenderPlatformPort(state),
        makeSoftwareFrameExecutor(state)
    );

    ExportSettings settings;
    settings.endTick      = 4;
    settings.warmupFrames = 0;
    ASSERT_TRUE(boundary.open(2, settings, {}));

    auto const frame = frameAt(0, 0);
    ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(boundary.status().error, OfflineRenderBoundaryError::None);
    EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupCpu);
    EXPECT_EQ(session.appliedTick, 0);
    EXPECT_EQ(session.finishInitializationCalls, 1);

    ++counters.presented;
    ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
    ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupCpu);
    ++counters.presented;
    ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
    EXPECT_EQ(boundary.status().state, OfflineRenderBoundaryState::WarmingUp);
    boundary.close();
}

TEST(SoftwareOfflineRenderTest, BoundarySubmitsFramesOnceUpdatesAndPresentedFramesAdvance) {
    Counters                          counters;
    testing::fakes::FakeReplaySession session;
    counters.session            = &session;
    auto const            state = makeSoftwareOfflineRenderState(counters.sources());
    OfflineRenderBoundary boundary(
        session,
        makeSoftwareOfflineRenderPlatformPort(state),
        makeSoftwareFrameExecutor(state)
    );

    ExportSettings settings;
    settings.endTick      = 4;
    settings.warmupFrames = 0;
    ASSERT_TRUE(boundary.open(2, settings, {}));

    // The first frame pays for initialization and the three stable warm-up frames. The second starts ready.
    //   CpuSample         the capture sample is published; executeSample waits for the present that applies it.
    //   CapturePending    that present applies the sample, and the capture has not landed yet.
    //   CollectPending    the next present delivers the armed ticket; advance sees it buffered.
    //   finishDownload    collects that ticket and returns the boundary to Ready.
    //   FrameSubmitted    the following advance acknowledges the collected ticket, exactly once.
    int submissions{};
    for (uint64_t index = 0; index < 2; ++index) {
        auto const frame = frameAt(index, static_cast<int64_t>(index));
        if (index == 0) {
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupCpu);
            ++counters.presented;
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupCpu);
            ++counters.presented;
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::WarmupCpu);
            ++counters.presented;
            ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
            EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::ReplayPreparation);
        }

        ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
        EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::CpuSample);
        ++counters.presented;

        ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
        EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::CapturePending);
        EXPECT_TRUE(counters.capture.captureStatus.armed);
        EXPECT_EQ(counters.capture.armedTicket->frameIndex, index);

        // The present applies the capture sample and the capture lands in the same pass, as a presented scene does.
        counters.runOneFrame();
        visuals::CapturedFrame captured;
        captured.ticket = frame.ticket;
        captured.width  = 1;
        captured.height = 1;
        counters.capture.readyFrames.push_back(std::move(captured));
        counters.capture.captureStatus.bufferedFrames = 1;
        counters.capture.captureStatus.armed          = false;

        ASSERT_EQ(boundary.advance(frame), OfflineRenderStepResult::Waiting);
        EXPECT_EQ(boundary.lastWaitReason(), OfflineRenderWaitReason::CollectPending);
        auto const downloaded = boundary.finishDownload();
        ASSERT_TRUE(downloaded.has_value());
        EXPECT_EQ(downloaded->ticket.frameIndex, index);
        EXPECT_TRUE(counters.capture.readyFrames.empty());

        EXPECT_EQ(boundary.advance(frame), OfflineRenderStepResult::FrameSubmitted);
        ++submissions;
        EXPECT_EQ(boundary.status().error, OfflineRenderBoundaryError::None);
        EXPECT_EQ(boundary.status().state, OfflineRenderBoundaryState::Ready);
    }
    EXPECT_EQ(submissions, 2);
    boundary.close();
}

TEST(SoftwareOfflineRenderTest, ExecutorHonorsExtraRendersPollsCaptureAndDrivesRenderTimeLifecycle) {
    Counters counters;
    int      beginCalls{};
    int      endCalls{};
    std::vector<bool> throttling;

    auto sources                        = counters.sources();
    sources.beginRenderTime             = [&] { ++beginCalls; };
    sources.endRenderTime               = [&] { ++endCalls; };
    sources.setExportThrottlingDisabled = [&](bool disabled) { throttling.push_back(disabled); };
    auto const driver                   = makeSoftwareExportDriverPlatformPort(sources);
    ASSERT_TRUE(driver.setExportThrottlingDisabled);
    driver.setExportThrottlingDisabled(true);

    auto const state    = makeSoftwareOfflineRenderState(std::move(sources));
    auto       executor = makeSoftwareFrameExecutor(state);
    EXPECT_EQ(executor->extraRenders(), 0u);

    ExportSettings settings;
    settings.extraRenders = 3;
    ASSERT_TRUE(executor->open(settings, {}, {}));
    EXPECT_EQ(executor->extraRenders(), 3u);
    EXPECT_EQ(beginCalls, 1);
    EXPECT_EQ(endCalls, 0);
    EXPECT_EQ(throttling, (std::vector<bool>{true}));

    executor->pollCapture();
    executor->pollCapture();
    EXPECT_EQ(counters.capture.pollCount, 2u);

    executor->close();
    EXPECT_EQ(executor->extraRenders(), 0u);
    EXPECT_EQ(endCalls, 1);
    EXPECT_EQ(throttling, (std::vector<bool>{true}));

    // Repeated close() must not re-fire onExecutorClose().
    executor->close();
    EXPECT_EQ(endCalls, 1);
    executor.reset();
    EXPECT_EQ(throttling, (std::vector<bool>{true}));
    driver.setExportThrottlingDisabled(false);
    EXPECT_EQ(throttling, (std::vector<bool>{true, false}));
}

TEST(SoftwareOfflineRenderTest, PlatformPortForwardsVisualHooksAndRequiresNativeTickGate) {
    Counters counters;
    bool     cameraCalled{};
    bool     visibilityCalled{};
    bool     setSkyCalled{};
    bool     getSkyCalled{};
    bool     nativeBeginCalled{};
    bool     nativeEndCalled{};
    bool     nativeRequestCalled{};
    bool     nativeCompletedCalled{};
    bool     nativeCompletionCalled{};
    bool     nativeBeginResult = true;

    auto sources           = counters.sources(SoftwareOfflineRenderTimingMode::NativeRequired);
    sources.rendererCamera = [&]() -> std::optional<keyframe::CameraRenderState> {
        cameraCalled = true;
        return keyframe::CameraRenderState{};
    };
    sources.pushEntityVisibility = [&](core::replay::EntityVisibilityState) { visibilityCalled = true; };
    sources.setSolidSky          = [&](bool, uint32_t) { setSkyCalled = true; };
    sources.skyBeforeForce       = [&]() -> std::optional<std::pair<bool, uint32_t>> {
        getSkyCalled = true;
        return std::pair<bool, uint32_t>{true, 0x112233u};
    };
    sources.beginTickGate = [&] {
        nativeBeginCalled = true;
        return nativeBeginResult;
    };
    sources.endTickGate = [&] { nativeEndCalled = true; };
    sources.requestTick = [&](runtime::OfflineReplayTickToken& token) {
        nativeRequestCalled = true;
        token.id            = 77;
        return runtime::OfflineReplayTickRequestResult::Requested;
    };
    sources.wasTickCompleted = [&](runtime::OfflineReplayTickToken token) {
        nativeCompletedCalled = true;
        return token.id == 77;
    };
    sources.tickCompletion =
        [&](runtime::OfflineReplayTickToken token) -> std::optional<runtime::OfflineReplayTickCompletion> {
        nativeCompletionCalled = true;
        return runtime::OfflineReplayTickCompletion{token.id, 10, 11, true};
    };

    auto const port = makeSoftwareOfflineRenderPlatformPort(sources);
    ASSERT_TRUE(static_cast<bool>(port.rendererCamera));
    ASSERT_TRUE(static_cast<bool>(port.pushEntityVisibility));
    ASSERT_TRUE(static_cast<bool>(port.setSolidSky));
    ASSERT_TRUE(static_cast<bool>(port.skyBeforeForce));

    EXPECT_TRUE(port.rendererCamera().has_value());
    port.pushEntityVisibility({});
    port.setSolidSky(true, 0x445566u);
    EXPECT_TRUE(port.skyBeforeForce().has_value());
    EXPECT_TRUE(cameraCalled);
    EXPECT_TRUE(visibilityCalled);
    EXPECT_TRUE(setSkyCalled);
    EXPECT_TRUE(getSkyCalled);

    ASSERT_TRUE(port.beginTickGate());
    EXPECT_TRUE(nativeBeginCalled);
    runtime::OfflineReplayTickToken token;
    EXPECT_EQ(port.requestTick(token), runtime::OfflineReplayTickRequestResult::Requested);
    EXPECT_EQ(token.id, 77u);
    EXPECT_TRUE(nativeRequestCalled);
    EXPECT_TRUE(port.wasTickCompleted(token));
    EXPECT_TRUE(nativeCompletedCalled);
    auto const completion = port.tickCompletion(token);
    ASSERT_TRUE(completion.has_value());
    EXPECT_EQ(completion->token, 77u);
    EXPECT_TRUE(nativeCompletionCalled);
    port.endTickGate();
    EXPECT_TRUE(nativeEndCalled);

    nativeBeginResult   = false;
    nativeRequestCalled = false;
    EXPECT_FALSE(port.beginTickGate());
    runtime::OfflineReplayTickToken rejected;
    EXPECT_EQ(port.requestTick(rejected), runtime::OfflineReplayTickRequestResult::Unavailable);
    EXPECT_FALSE(rejected);
    EXPECT_FALSE(nativeRequestCalled);
    counters.runClientUpdate();
    EXPECT_FALSE(port.wasTickCompleted(rejected));
    EXPECT_FALSE(port.tickCompletion(rejected).has_value());
}

TEST(SoftwareOfflineRenderTest, PublishAndClearDriveExportCameraContextAndRenderTimeHooks) {
    Counters               counters;
    bool                   advanceCalled{};
    OfflineRenderClockKind advancedKind{OfflineRenderClockKind::KeepAlive};
    float                  advancedDelta{};
    bool                   advancedFirst{};
    int                    finishCalls{};

    auto sources              = counters.sources();
    sources.advanceRenderTime = [&](OfflineRenderClockKind kind, float delta, bool first) {
        advanceCalled = true;
        advancedKind  = kind;
        advancedDelta = delta;
        advancedFirst = first;
    };
    sources.finishRenderTime = [&] { ++finishCalls; };

    auto const port = makeSoftwareOfflineRenderPlatformPort(sources);
    keyframe::clearCameraTimelineRenderContext(keyframe::CameraTimelineSource::Export);

    OfflineRenderClockSample sample = sampleAt(5);
    sample.deltaTicks               = 0.5f;
    sample.frameIndex               = 42;
    OfflineRenderClockToken token;
    ASSERT_EQ(port.publishClockSample(sample, token), OfflineRenderClockPublishResult::Published);

    auto const context = keyframe::currentCameraTimelineRenderContext();
    ASSERT_NE(context, nullptr);
    EXPECT_EQ(context->source, keyframe::CameraTimelineSource::Export);
    EXPECT_EQ(context->renderToken, token.id);
    EXPECT_EQ(context->frameIndex, 42u);
    EXPECT_TRUE(advanceCalled);
    EXPECT_EQ(advancedKind, OfflineRenderClockKind::Capture);
    EXPECT_FLOAT_EQ(advancedDelta, 0.5f);
    EXPECT_TRUE(advancedFirst);

    port.clearClockSample(token);
    EXPECT_EQ(keyframe::currentCameraTimelineRenderContext(), nullptr);
    EXPECT_EQ(finishCalls, 1);
}

TEST(SoftwareOfflineRenderTest, PublishTransitionsFromFirstPersonToThirdPersonToMissingSubject) {
    Counters          counters;
    std::vector<bool> hiddenCalls;
    std::vector<bool> thirdPersonCalls;

    auto sources                  = counters.sources();
    sources.setSubjectHidden      = [&](bool hidden) { hiddenCalls.push_back(hidden); };
    sources.setSubjectThirdPerson = [&](bool thirdPerson) { thirdPersonCalls.push_back(thirdPerson); };

    auto const port = makeSoftwareOfflineRenderPlatformPort(sources);

    state::editing::model::EditorStateExt project;
    project.totalTicks = 20;
    state::editing::model::CameraEntity camera;
    camera.id   = "camera_1";
    camera.name = "Camera 1";
    state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.name    = "Clip 1";
    clip.inTick  = 0;
    clip.outTick = 6;
    camera.clips.push_back(clip);

    state::editing::model::CameraKeyframe fpKey;
    fpKey.mode = state::editing::model::CameraKeyframeMode::FirstPerson;
    camera.keysByTick.emplace(0, fpKey);

    state::editing::model::CameraKeyframe tpKey;
    tpKey.mode = state::editing::model::CameraKeyframeMode::ThirdPerson;
    camera.keysByTick.emplace(4, tpKey);
    project.cameras.push_back(std::move(camera));

    auto timeline = std::make_shared<keyframe::CameraTimelineEvaluator>(
        std::move(project),
        std::nullopt,
        false,
        std::vector<int>{},
        [](core::replay::ReplaySampleTime const&,
           std::string const&,
           bool) -> std::optional<keyframe::CameraRenderState> { return keyframe::CameraRenderState{}; }
    );
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Export, timeline);

    OfflineRenderClockToken token;
    ASSERT_EQ(port.publishClockSample(sampleAt(2), token), OfflineRenderClockPublishResult::Published);
    port.clearClockSample(token);

    ASSERT_EQ(port.publishClockSample(sampleAt(5), token), OfflineRenderClockPublishResult::Published);
    port.clearClockSample(token);

    ASSERT_EQ(port.publishClockSample(sampleAt(10), token), OfflineRenderClockPublishResult::Published);
    port.clearClockSample(token);

    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Export, timeline);
    EXPECT_EQ(hiddenCalls, (std::vector<bool>{true, false, false}));
    EXPECT_EQ(thirdPersonCalls, (std::vector<bool>{false, true, false}));
}

TEST(SoftwareOfflineRenderTest, ExecutorConfiguresSupersampledRenderSizeAndRestoresOnCloseAndDtor) {
    uint32_t configuredW{};
    uint32_t configuredH{};
    int      configureCalls{};
    int      restoreCalls{};

    SoftwareOfflineRenderSources sources;
    sources.configureRenderSize = [&](uint32_t width, uint32_t height) {
        ++configureCalls;
        configuredW = width;
        configuredH = height;
        return true;
    };
    sources.restoreRenderSize = [&] { ++restoreCalls; };

    ExportSettings settings;
    settings.resolutionX = 1280;
    settings.resolutionY = 720;
    settings.ssaa        = 2;
    state::editing::model::EditorStateExt project;

    {
        auto executor = makeSoftwareFrameExecutor(sources);
        ASSERT_TRUE(executor->open(settings, project));
        EXPECT_EQ(configureCalls, 1);
        EXPECT_EQ(configuredW, 2560u);
        EXPECT_EQ(configuredH, 1440u);

        auto const st = executor->status();
        EXPECT_TRUE(st.open);
        EXPECT_TRUE(st.renderSizeChanged);
        EXPECT_EQ(st.renderWidth, 2560u);
        EXPECT_EQ(st.renderHeight, 1440u);

        executor->close();
        EXPECT_EQ(restoreCalls, 1);
        EXPECT_FALSE(executor->status().renderSizeChanged);
        EXPECT_EQ(executor->status().renderWidth, 0u);
        EXPECT_EQ(executor->status().renderHeight, 0u);
    }
    EXPECT_EQ(restoreCalls, 1);

    {
        auto executor = makeSoftwareFrameExecutor(sources);
        ASSERT_TRUE(executor->open(settings, project));
    }
    EXPECT_EQ(restoreCalls, 2);
}

TEST(SoftwareOfflineRenderTest, ExecutorOpenFailsWhenConfigureRenderSizeReturnsFalse) {
    int restoreCalls{};

    SoftwareOfflineRenderSources sources;
    sources.configureRenderSize = [](uint32_t, uint32_t) { return false; };
    sources.restoreRenderSize   = [&] { ++restoreCalls; };

    auto           executor = makeSoftwareFrameExecutor(sources);
    ExportSettings settings;
    settings.resolutionX = 1280;
    settings.resolutionY = 720;
    settings.ssaa        = 2;
    state::editing::model::EditorStateExt project;

    EXPECT_FALSE(executor->open(settings, project));
    auto const st = executor->status();
    EXPECT_FALSE(st.open);
    EXPECT_FALSE(st.renderSizeChanged);
    EXPECT_FALSE(st.message.empty());
    EXPECT_EQ(restoreCalls, 0);
}

TEST(SoftwareOfflineRenderTest, ExecutorOpenFailsWhenSupersampledResolutionExceedsMax) {
    int configureCalls{};

    SoftwareOfflineRenderSources sources;
    sources.configureRenderSize = [&](uint32_t, uint32_t) {
        ++configureCalls;
        return true;
    };

    auto           executor = makeSoftwareFrameExecutor(sources);
    ExportSettings settings;
    settings.resolutionX = MaxExportResolution;
    settings.resolutionY = 1080;
    settings.ssaa        = 2;
    state::editing::model::EditorStateExt project;

    EXPECT_FALSE(executor->open(settings, project));
    auto const st = executor->status();
    EXPECT_FALSE(st.open);
    EXPECT_FALSE(st.renderSizeChanged);
    EXPECT_FALSE(st.message.empty());
    EXPECT_EQ(configureCalls, 0);
}

TEST(SoftwareOfflineRenderTest, ExecutorOpenSkipsConfigureRenderSizeForZeroResolution) {
    int configureCalls{};
    int restoreCalls{};

    SoftwareOfflineRenderSources sources;
    sources.configureRenderSize = [&](uint32_t, uint32_t) {
        ++configureCalls;
        return true;
    };
    sources.restoreRenderSize = [&] { ++restoreCalls; };

    auto           executor = makeSoftwareFrameExecutor(sources);
    ExportSettings settings;
    settings.resolutionX = 0;
    settings.resolutionY = 0;
    settings.ssaa        = 2;
    state::editing::model::EditorStateExt project;

    ASSERT_TRUE(executor->open(settings, project));
    auto const st = executor->status();
    EXPECT_TRUE(st.open);
    EXPECT_FALSE(st.renderSizeChanged);
    EXPECT_EQ(st.renderWidth, 0u);
    EXPECT_EQ(st.renderHeight, 0u);
    EXPECT_EQ(configureCalls, 0);

    executor->close();
    EXPECT_EQ(restoreCalls, 0);
}

} // namespace
} // namespace playback::exporting
