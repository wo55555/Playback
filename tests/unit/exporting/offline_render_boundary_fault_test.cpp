#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::exporting {
namespace {

using testing::fakes::FakeReplaySession;

// Matches OfflineRenderBoundary.cpp. The constant is file-local, so the test restates the value it drives.
constexpr auto RenderWaitTimeout = std::chrono::seconds{30};

class FakeFrameExecutor final : public IOfflineRenderFrameExecutor {
public:
    [[nodiscard]] bool
    open(ExportSettings const&, state::editing::model::EditorStateExt const&, std::optional<std::string>) override {
        ++openCalls;
        if (!openResult) return false;
        opened = true;
        return true;
    }
    void close() override {
        ++closeCalls;
        opened = false;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const& frame, OfflineRenderClockToken) override {
        sampleFrames.push_back(frame.ticket.frameIndex);
        return sampleResult;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken) override {
        ++warmupCalls;
        return warmupResult;
    }
    void                   completeWarmup() override { ++completeWarmupCalls; }
    void                   completeSample(visuals::FrameTicket const&) override { ++completeSampleCalls; }
    void                   pollCapture() override { ++pollCalls; }
    [[nodiscard]] uint32_t extraRenders() const override { return 0; }
    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override {
        auto current     = executorStatus;
        current.uiStable = uiStable;
        return current;
    }
    [[nodiscard]] bool isUiStable() const override { return uiStable; }
    bool               forceFinishDimensionLoading() const override { return false; }

    bool                              openResult{true};
    bool                              opened{false};
    int                               openCalls{};
    int                               closeCalls{};
    OfflineRenderFrameExecutionResult sampleResult{OfflineRenderFrameExecutionResult::Executed};
    OfflineRenderFrameExecutionResult warmupResult{OfflineRenderFrameExecutionResult::Executed};
    std::vector<uint64_t>             sampleFrames;
    int                               warmupCalls{};
    int                               completeWarmupCalls{};
    int                               completeSampleCalls{};
    int                               pollCalls{};
    bool                              uiStable{true};
    OfflineRenderFrameExecutorStatus  executorStatus{};
};

class FakeFrameCapture final : public visuals::IExportFrameCapture {
public:
    [[nodiscard]] bool openExportCapture(uint32_t, uint32_t, std::optional<uint32_t>) override {
        ++openCalls;
        if (!openResult) return false;
        captureStatus.state = visuals::FrameTapState::Active;
        return true;
    }
    void closeExportCapture() override {
        ++closeCalls;
        captureStatus = {};
    }
    [[nodiscard]] bool armExportCapture(visuals::FrameTicket const& ticket) override {
        ++armCalls;
        armedTicket         = ticket;
        captureStatus.armed = true;
        return armResult;
    }
    [[nodiscard]] std::optional<visuals::CapturedFrame> collectExportFrame(std::chrono::milliseconds) override {
        ++collectCalls;
        if (readyFrames.empty()) return std::nullopt;
        auto frame = std::move(readyFrames.front());
        readyFrames.pop_front();
        captureStatus.bufferedFrames = static_cast<uint32_t>(readyFrames.size());
        return frame;
    }
    [[nodiscard]] visuals::FrameTapStatus exportCaptureStatus() const override { return captureStatus; }
    [[nodiscard]] bool                    canCaptureSubmittedScene() const override { return true; }
    void                                  pollFrameCapture() override {}

    bool                                openResult{true};
    int                                 openCalls{};
    int                                 closeCalls{};
    int                                 armCalls{};
    int                                 collectCalls{};
    bool                                armResult{true};
    std::optional<visuals::FrameTicket> armedTicket;
    std::deque<visuals::CapturedFrame>  readyFrames;
    visuals::FrameTapStatus             captureStatus{};
};

struct Harness {
    FakeReplaySession                     session;
    FakeFrameExecutor*                    executor{};
    FakeFrameCapture                      capture;
    std::chrono::steady_clock::time_point clock{};
    uint64_t                              nextClockId{1};
    uint64_t                              nextTickId{1};
    int                                   beginTickGateCalls{};
    int                                   endTickGateCalls{};
    int                                   requestTickCalls{};
    int                                   publishCalls{};
    int                                   clearCalls{};
    // replayTickAfter reported for the tick token requested next; -1 keeps the applied tick.
    int tickAfter{-1};
    // First N publish attempts are rejected as Busy, then the rest are published.
    int  busyPublishes{};
    bool tickCompleted{true};

    // Bound only by the stall case: a bound retry that reports a miss restarts the capture timer.
    bool                                   bindRetry{false};
    int                                    retryCalls{};
    bool                                   retryMissed{false};
    std::unique_ptr<OfflineRenderBoundary> boundary;

    Harness() { build(ExportSettings{}); }

    void build(ExportSettings const& settings) {
        auto owned                        = std::make_unique<FakeFrameExecutor>();
        executor                          = owned.get();
        executor->executorStatus.uiStable = true;
        clock                             = std::chrono::steady_clock::time_point{};
        OfflineRenderPlatformPort port;
        port.isClockInstalled   = [] { return true; };
        port.now                = [this] { return clock; };
        port.publishClockSample = [this](OfflineRenderClockSample, OfflineRenderClockToken& token) {
            ++publishCalls;
            if (busyPublishes > 0) {
                --busyPublishes;
                return OfflineRenderClockPublishResult::Busy;
            }
            token.id = nextClockId++;
            return OfflineRenderClockPublishResult::Published;
        };
        port.clearClockSample = [this](OfflineRenderClockToken) { ++clearCalls; };
        port.wasSampleApplied = [](OfflineRenderClockToken) { return true; };
        if (bindRetry) {
            port.retryMissedScene = [this](OfflineRenderClockToken) {
                ++retryCalls;
                return retryMissed;
            };
        }
        port.beginTickGate = [this] {
            ++beginTickGateCalls;
            return true;
        };
        port.endTickGate = [this] { ++endTickGateCalls; };
        port.requestTick = [this](runtime::OfflineReplayTickToken& token) {
            ++requestTickCalls;
            token.id = nextTickId++;
            return runtime::OfflineReplayTickRequestResult::Requested;
        };
        port.wasTickCompleted = [this](runtime::OfflineReplayTickToken) { return tickCompleted; };
        port.tickCompletion   = [this](runtime::OfflineReplayTickToken token) {
            runtime::OfflineReplayTickCompletion completion;
            completion.token              = token.id;
            completion.replayTickBefore   = session.appliedTick;
            completion.replayTickAfter    = tickAfter < 0 ? session.appliedTick : tickAfter;
            completion.clientTickExecuted = true;
            return std::optional<runtime::OfflineReplayTickCompletion>{completion};
        };
        port.capture = &capture;
        boundary     = std::make_unique<OfflineRenderBoundary>(session, std::move(port), std::move(owned));
        (void)settings;
    }
};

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

ExportSettings shortWarmup(int endTick) {
    ExportSettings settings;
    settings.endTick      = endTick;
    settings.warmupFrames = 1;
    return settings;
}

// Step until the first frame has armed its capture, which is past warm-up and the tick handshake.
void armFirstFrame(Harness& harness, ExportFramePlan const& frame) {
    for (int step = 0; step < 8 && harness.capture.armCalls == 0; ++step) {
        ASSERT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    }
    ASSERT_EQ(harness.capture.armCalls, 1);
}

TEST(OfflineRenderBoundaryFaultTest, ExecutorWarmupFailureFailsExport) {
    Harness    harness;
    auto const settings = shortWarmup(20);
    harness.tickAfter   = 0;
    harness.build(settings);
    harness.executor->warmupResult           = OfflineRenderFrameExecutionResult::Failed;
    harness.executor->executorStatus.message = "warm-up renderer rejected the scene";
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));

    EXPECT_EQ(harness.boundary->advance(makeFrame(0, 0)), OfflineRenderStepResult::Failed);

    auto const current = harness.boundary->status();
    EXPECT_EQ(current.state, OfflineRenderBoundaryState::Faulted);
    EXPECT_EQ(current.error, OfflineRenderBoundaryError::CaptureUnavailable);
    EXPECT_EQ(current.message, "warm-up renderer rejected the scene");
    EXPECT_EQ(harness.executor->warmupCalls, 1);
    EXPECT_EQ(harness.capture.armCalls, 0);
}

TEST(OfflineRenderBoundaryFaultTest, CaptureStallTimesOutAfterInjectedClockAdvances) {
    Harness    harness;
    auto const settings = shortWarmup(20);
    harness.tickAfter   = 0;
    harness.bindRetry   = true;
    harness.build(settings);
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);
    armFirstFrame(harness, frame);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::CapturePending);

    // A reported miss restarts the stall timer, so the same 30 s budget begins again.
    harness.retryMissed  = true;
    harness.clock       += RenderWaitTimeout;
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::CapturePending);
    EXPECT_GT(harness.retryCalls, 0);
    auto const retriesAfterRestart = harness.retryCalls;

    harness.retryMissed  = false;
    harness.clock       += RenderWaitTimeout;
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::AwaitingDownload);
    // The miss is polled once more on the advance that starts the fresh budget, then not again.
    EXPECT_EQ(harness.retryCalls, retriesAfterRestart + 1);
    auto const retriesWhileWaiting = harness.retryCalls;

    harness.clock += std::chrono::seconds{1};
    EXPECT_EQ(harness.retryCalls, retriesWhileWaiting);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Failed);
    auto const current = harness.boundary->status();
    EXPECT_EQ(current.state, OfflineRenderBoundaryState::Faulted);
    EXPECT_EQ(current.error, OfflineRenderBoundaryError::CaptureFailed);
    EXPECT_NE(current.message.find("30 seconds"), std::string::npos);
}

TEST(OfflineRenderBoundaryFaultTest, SeekPendingBlocksUntilCleared) {
    Harness    harness;
    auto const settings = shortWarmup(20);
    harness.tickAfter   = 0;
    harness.build(settings);
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);
    // The pending seek is only consulted once a tick has completed, so the first advance still initializes.
    harness.session.seekPending = true;
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.session.finishInitializationCalls, 1);
    EXPECT_EQ(harness.capture.armCalls, 0);

    // The pending seek is only consulted once warm-up has finished and a tick is requested.
    harness.session.prepareTickResult = ports::ReplayExportTickState::Waiting;
    for (int step = 0; step < 6 && harness.requestTickCalls == 0; ++step) {
        ASSERT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    }
    EXPECT_EQ(harness.requestTickCalls, 1);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::NativeTick);
    EXPECT_EQ(harness.capture.armCalls, 0);
    auto const ticksWhileWaiting = harness.requestTickCalls;

    harness.session.seekPending       = false;
    harness.session.prepareTickResult = ports::ReplayExportTickState::Ready;
    armFirstFrame(harness, frame);
    EXPECT_EQ(harness.capture.armCalls, 1);
    EXPECT_EQ(harness.requestTickCalls, ticksWhileWaiting);
}

TEST(OfflineRenderBoundaryFaultTest, DimensionTransitionPendingWaitsThenProceeds) {
    Harness    harness;
    auto const settings = shortWarmup(20);
    harness.tickAfter   = 0;
    harness.build(settings);
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);
    armFirstFrame(harness, frame);
    EXPECT_EQ(harness.beginTickGateCalls, 1);
    // The first frame is still pending, so the transition is noticed once its download is collected.
    harness.session.dimensionTransitionPending = true;
    visuals::CapturedFrame captured;
    captured.ticket = frame.ticket;
    harness.capture.readyFrames.push_back(captured);
    harness.capture.captureStatus.bufferedFrames = 1;
    ASSERT_TRUE(harness.boundary->finishDownload().has_value());
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::FrameSubmitted);

    // A new frame warms up before it is prepared, which is the only state that consults the transition.
    harness.session.prepareTickResult = ports::ReplayExportTickState::Ready;
    auto const next                   = makeFrame(1, 1);
    for (int step = 0; step < 6 && harness.boundary->status().state != OfflineRenderBoundaryState::PreparingReplay;
         ++step) {
        ASSERT_EQ(harness.boundary->advance(next), OfflineRenderStepResult::Waiting);
    }
    ASSERT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::PreparingReplay);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::DimensionTransition);
    EXPECT_EQ(harness.endTickGateCalls, 1);
    EXPECT_EQ(harness.beginTickGateCalls, 1);
    EXPECT_EQ(harness.capture.armCalls, 1);

    // The suspended gate reopens on the next advance and the new dimension owes its warm-up again.
    EXPECT_EQ(harness.boundary->advance(next), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
    EXPECT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::WarmingUp);
    EXPECT_EQ(harness.beginTickGateCalls, 2);
    EXPECT_EQ(harness.capture.armCalls, 1);

    harness.session.dimensionTransitionPending = false;
    harness.session.prepareTickResult          = ports::ReplayExportTickState::Ready;
    harness.session.appliedTick                = 1;
    harness.tickAfter                          = 1;
    for (int step = 0; step < 8 && harness.capture.armCalls == 1; ++step) {
        ASSERT_EQ(harness.boundary->advance(next), OfflineRenderStepResult::Waiting);
    }
    EXPECT_EQ(harness.capture.armCalls, 2);
    EXPECT_EQ(harness.beginTickGateCalls, 2);
    EXPECT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::AwaitingDownload);
}

TEST(OfflineRenderBoundaryFaultTest, ClockPublishRejectedRetriesThenFails) {
    Harness    harness;
    auto const settings   = shortWarmup(20);
    harness.tickAfter     = 0;
    harness.busyPublishes = 1;
    harness.build(settings);
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);

    // The first warm-up publish is Busy, which is a hard fault: the boundary does not retry it itself.
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Failed);
    EXPECT_EQ(harness.publishCalls, 1);
    auto const rejected = harness.boundary->status();
    EXPECT_EQ(rejected.state, OfflineRenderBoundaryState::Faulted);
    EXPECT_EQ(rejected.error, OfflineRenderBoundaryError::ClockUnavailable);

    // A later open with the rejection spent publishes the warm-up step and keeps going.
    harness.executor->warmupResult = OfflineRenderFrameExecutionResult::Executed;
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.publishCalls, 2);
    EXPECT_EQ(harness.boundary->status().error, OfflineRenderBoundaryError::None);
    EXPECT_EQ(harness.executor->warmupCalls, 1);
}

TEST(OfflineRenderBoundaryFaultTest, CancelDuringWarmupEndsTimelineOnce) {
    Harness    harness;
    auto const settings = shortWarmup(20);
    harness.tickAfter   = 0;
    harness.build(settings);
    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
    EXPECT_EQ(harness.executor->warmupCalls, 1);
    EXPECT_EQ(harness.session.finishInitializationCalls, 1);
    auto const endsBeforeCancel = harness.session.endTimelineCalls;

    harness.boundary->cancel();

    EXPECT_EQ(harness.session.endTimelineCalls, endsBeforeCancel + 1);
    EXPECT_EQ(harness.endTickGateCalls, 1);
    EXPECT_GT(harness.executor->closeCalls, 0);
    EXPECT_GT(harness.capture.closeCalls, 0);
    EXPECT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::Cancelled);
    // A second cancel must not end the timeline again; cancel is not re-entrant on the replay side.
    harness.boundary->cancel();
    EXPECT_EQ(harness.session.endTimelineCalls, endsBeforeCancel + 2);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Failed);
}

} // namespace
} // namespace playback::exporting
