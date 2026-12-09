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
    [[nodiscard]] uint32_t extraRenders() const override { return extraRenderCount; }
    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override { return executorStatus; }
    [[nodiscard]] bool                             isUiStable() const override { return uiStable; }
    bool                                           forceFinishDimensionLoading() const override { return false; }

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
    uint32_t                          extraRenderCount{0};
    bool                              uiStable{true};
    OfflineRenderFrameExecutorStatus  executorStatus{};
};

class FakeFrameCapture final : public visuals::IExportFrameCapture {
public:
    [[nodiscard]] bool openExportCapture(uint32_t capacity, uint32_t, std::optional<uint32_t>) override {
        ++openCalls;
        if (!openResult) return false;
        openCapacity        = capacity;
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
    void                                  pollFrameCapture() override { ++pollCalls; }

    bool                                openResult{true};
    int                                 openCalls{};
    int                                 closeCalls{};
    int                                 armCalls{};
    int                                 collectCalls{};
    int                                 pollCalls{};
    uint32_t                            openCapacity{};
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
    std::vector<uint64_t>                 publishedClockIds;
    std::vector<uint64_t>                 clearedClockIds;
    int                                   beginTickGateCalls{};
    int                                   endTickGateCalls{};
    int                                   requestTickCalls{};
    // replayTickAfter reported for the tick token requested next; -1 keeps the applied tick.
    int                                    tickAfter{-1};
    std::unique_ptr<OfflineRenderBoundary> boundary;

    explicit Harness(int endTick = 100) {
        session.appliedTick = 0;
        ExportSettings settings;
        settings.endTick      = endTick;
        settings.warmupFrames = 1;
        build(settings, {});
    }

    void build(ExportSettings const& settings, state::editing::model::EditorStateExt const& project) {
        auto owned                        = std::make_unique<FakeFrameExecutor>();
        executor                          = owned.get();
        executor->executorStatus.uiStable = true;
        clock                             = std::chrono::steady_clock::time_point{};
        OfflineRenderPlatformPort port;
        port.isClockInstalled   = [] { return true; };
        port.now                = [this] { return clock; };
        port.publishClockSample = [this](OfflineRenderClockSample, OfflineRenderClockToken& token) {
            token.id = nextClockId++;
            publishedClockIds.push_back(token.id);
            return OfflineRenderClockPublishResult::Published;
        };
        port.clearClockSample = [this](OfflineRenderClockToken token) { clearedClockIds.push_back(token.id); };
        port.wasSampleApplied = [](OfflineRenderClockToken) { return true; };
        port.beginTickGate    = [this] {
            ++beginTickGateCalls;
            return true;
        };
        port.endTickGate = [this] { ++endTickGateCalls; };
        port.requestTick = [this](runtime::OfflineReplayTickToken& token) {
            ++requestTickCalls;
            token.id = nextTickId++;
            return runtime::OfflineReplayTickRequestResult::Requested;
        };
        port.wasTickCompleted = [](runtime::OfflineReplayTickToken) { return true; };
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
        (void)project;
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

visuals::CapturedFrame makeCaptured(ExportFramePlan const& frame) {
    visuals::CapturedFrame captured;
    captured.ticket = frame.ticket;
    captured.width  = 1;
    captured.height = 1;
    return captured;
}

// Deliver the armed frame the way the capture does: it lands after the sample has executed, and the driver collects it
// before it advances the same ticket again.
void deliver(Harness& harness, ExportFramePlan const& frame) {
    // Warm-up and the tick handshake return Waiting too, so keep stepping until the capture is armed.
    auto const armedBefore = harness.capture.armCalls;
    for (int step = 0; step < 8 && harness.capture.armCalls == armedBefore; ++step) {
        ASSERT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    }
    ASSERT_GT(harness.capture.armCalls, armedBefore);
    ASSERT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::CapturePending);
    harness.capture.readyFrames.push_back(makeCaptured(frame));
    harness.capture.captureStatus.bufferedFrames = 1;
    auto const captured                          = harness.boundary->finishDownload();
    ASSERT_TRUE(captured.has_value());
    EXPECT_EQ(captured->ticket.frameIndex, frame.ticket.frameIndex);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::FrameSubmitted);
}

TEST(OfflineRenderBoundaryTest, OpenFailsWhenExecutorOpenFails) {
    Harness harness;
    harness.executor->openResult = false;

    EXPECT_FALSE(harness.boundary->open(4, ExportSettings{}, {}));

    EXPECT_EQ(harness.executor->openCalls, 1);
    EXPECT_EQ(harness.executor->closeCalls, 1);
    EXPECT_EQ(harness.capture.openCalls, 0);
    EXPECT_EQ(harness.session.beginTimelineCalls, 0);
    EXPECT_EQ(harness.boundary->status().state, OfflineRenderBoundaryState::Closed);
}

TEST(OfflineRenderBoundaryTest, OpenBeginsExportTimelineAndEndsItOnClose) {
    Harness        harness;
    ExportSettings settings;
    settings.endTick   = 40;
    settings.startTick = 0;

    EXPECT_TRUE(harness.boundary->open(4, settings, {}));

    EXPECT_EQ(harness.session.beginTimelineCalls, 1);
    EXPECT_EQ(harness.session.lastTimelineTick, 0);
    // open() closes first, so the timeline already ended once before it began.
    auto const endsAfterOpen    = harness.session.endTimelineCalls;
    auto const closesAfterOpen  = harness.executor->closeCalls;
    auto const captureAfterOpen = harness.capture.closeCalls;
    EXPECT_EQ(harness.capture.openCalls, 1);
    EXPECT_EQ(harness.capture.openCapacity, 4u);
    auto const opened = harness.boundary->status();
    EXPECT_EQ(opened.state, OfflineRenderBoundaryState::Ready);

    harness.boundary->close();

    // status() faults a closed capture, so the teardown is checked through the recorded calls.
    EXPECT_EQ(harness.session.endTimelineCalls, endsAfterOpen + 1);
    EXPECT_EQ(harness.executor->closeCalls, closesAfterOpen + 1);
    EXPECT_EQ(harness.capture.closeCalls, captureAfterOpen + 1);
}

TEST(OfflineRenderBoundaryTest, AdvancesThroughWarmupToFirstSample) {
    Harness        harness;
    ExportSettings settings;
    settings.endTick      = 20;
    settings.warmupFrames = 1;
    harness.build(settings, {});
    // The initialization tick must land on the frame's tick before the timeline finishes initializing.
    harness.tickAfter = 0;

    EXPECT_TRUE(harness.boundary->open(2, settings, {}));
    auto const frame = makeFrame(0, 0);

    // Opening the tick gate finishes initialization and publishes the first warm-up step in the same advance.
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::WarmupUi);
    EXPECT_EQ(harness.beginTickGateCalls, 1);
    EXPECT_EQ(harness.session.finishInitializationCalls, 1);
    EXPECT_EQ(harness.executor->warmupCalls, 1);

    // The budget is spent but the scene still owes its stable frames, so the same frame is rendered again.
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.executor->warmupCalls, 2);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::WarmupUi);

    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.executor->warmupCalls, 3);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::ReplayPreparation);

    deliver(harness, frame);
    EXPECT_EQ(harness.executor->sampleFrames, std::vector<uint64_t>{0});
    EXPECT_EQ(harness.capture.armCalls, 1);
    EXPECT_EQ(harness.executor->completeSampleCalls, 1);
}

TEST(OfflineRenderBoundaryTest, CapturesFramesInOrderAndReportsProgress) {
    Harness        harness;
    ExportSettings settings;
    settings.endTick      = 20;
    settings.warmupFrames = 1;
    harness.build(settings, {});
    harness.tickAfter = 0;
    EXPECT_TRUE(harness.boundary->open(4, settings, {}));

    for (uint64_t index = 0; index < 3; ++index) {
        auto const frame            = makeFrame(index, static_cast<int64_t>(index));
        harness.session.appliedTick = static_cast<int>(index);
        harness.tickAfter           = static_cast<int>(index);
        deliver(harness, frame);
    }
    auto const progress = harness.boundary->status();
    EXPECT_EQ(progress.state, OfflineRenderBoundaryState::Ready);
    EXPECT_EQ(progress.error, OfflineRenderBoundaryError::None);

    EXPECT_EQ(harness.executor->sampleFrames, (std::vector<uint64_t>{0, 1, 2}));
    EXPECT_EQ(harness.executor->completeSampleCalls, 3);
    EXPECT_EQ(harness.capture.armCalls, 3);
    EXPECT_EQ(harness.publishedClockIds.size(), harness.clearedClockIds.size());
}

TEST(OfflineRenderBoundaryTest, CancelClosesExecutorAndEndsTimeline) {
    Harness harness;
    EXPECT_TRUE(harness.boundary->open(2, ExportSettings{}, {}));
    auto const frame = makeFrame(0, 0);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.beginTickGateCalls, 1);
    auto const endsBeforeCancel = harness.session.endTimelineCalls;

    harness.boundary->cancel();

    EXPECT_EQ(harness.session.endTimelineCalls, endsBeforeCancel + 1);
    EXPECT_EQ(harness.endTickGateCalls, 1);
    EXPECT_GT(harness.executor->closeCalls, 0);
    EXPECT_GT(harness.capture.closeCalls, 0);
    EXPECT_EQ(harness.boundary->advance(frame), OfflineRenderStepResult::Failed);
}

TEST(OfflineRenderBoundaryTest, NullCaptureFailsLikeMissingCapture) {
    FakeReplaySession         session;
    auto                      executor = std::make_unique<FakeFrameExecutor>();
    OfflineRenderPlatformPort port;
    port.isClockInstalled = [] { return true; };
    port.now              = [] { return std::chrono::steady_clock::time_point{}; };
    OfflineRenderBoundary boundary(session, std::move(port), std::move(executor));

    EXPECT_FALSE(boundary.open(2, ExportSettings{}, {}));
    // open rolls the failure back to Closed; a later status read still reports the capture as missing.
    EXPECT_EQ(boundary.status().capture.state, visuals::FrameTapState::Faulted);
    EXPECT_EQ(boundary.status().error, OfflineRenderBoundaryError::CaptureFailed);
}

TEST(OfflineRenderBoundaryTest, WaitReasonReportsSeekPending) {
    Harness harness;
    harness.tickAfter = 0;
    EXPECT_TRUE(harness.boundary->open(2, ExportSettings{}, {}));
    // A pending seek keeps the initialization tick from counting, so the boundary asks for another one.
    harness.session.seekPending = true;

    // The first advance consumes the pending seek and still finishes initialization, so nothing is captured yet.
    EXPECT_EQ(harness.boundary->advance(makeFrame(0, 0)), OfflineRenderStepResult::Waiting);

    EXPECT_EQ(harness.session.finishInitializationCalls, 1);
    EXPECT_EQ(harness.requestTickCalls, 0);
    EXPECT_EQ(harness.boundary->lastWaitReason(), OfflineRenderWaitReason::WarmupBudget);
    EXPECT_EQ(harness.capture.armCalls, 0);
    EXPECT_EQ(harness.executor->sampleFrames.size(), 0u);
}

TEST(OfflineRenderBoundaryTest, FreezeAndTimelapseKeyframesAreSkippedOrApplied) {
    Harness        harness;
    ExportSettings settings;
    settings.endTick      = 40;
    settings.warmupFrames = 1;
    state::editing::model::EditorStateExt project;
    project.freezeTrack.present    = true;
    project.freezeTrack.enabled    = true;
    project.timelapseTrack.present = true;
    project.timelapseTrack.enabled = true;
    project.timelapseTrack.keysByTick.emplace(0, state::editing::model::TimelapseKeyframe{0});
    project.timelapseTrack.keysByTick.emplace(40, state::editing::model::TimelapseKeyframe{10});
    harness.build(settings, project);
    harness.tickAfter = 0;
    EXPECT_TRUE(harness.boundary->open(2, settings, project));
    // Timelapse is on, but the frozen start still begins the timeline at the start tick.
    EXPECT_EQ(harness.session.lastTimelineTick, 0);

    auto const first = makeFrame(0, 0);
    deliver(harness, first);

    auto jumped                 = makeFrame(1, 6);
    jumped.hardCut              = false;
    harness.session.appliedTick = 0;
    harness.tickAfter           = 0;
    EXPECT_EQ(harness.boundary->advance(jumped), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.session.cutSeekCalls, 1);
    EXPECT_EQ(harness.session.lastCutSeekTick, 6);
    EXPECT_FALSE(harness.session.lastCutSeekForced);
}

} // namespace
} // namespace playback::exporting
