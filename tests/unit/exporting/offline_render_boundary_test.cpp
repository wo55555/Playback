#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/OfflineRenderClockState.h"
#include "playback/exporting/OfflineRenderRetryPolicy.h"
#include "playback/exporting/OfflineRenderTimeState.h"
#include "playback/exporting/SoftwareOfflineRender.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/editing/ClipOps.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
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
    [[nodiscard]] bool openExportCapture(uint32_t capacity, uint32_t downsample, std::optional<uint32_t>) override {
        ++openCalls;
        openDownsample = downsample;
        if (onOpen) onOpen();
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

    std::function<void()>               onOpen;
    bool                                openResult{true};
    int                                 openCalls{};
    int                                 closeCalls{};
    int                                 armCalls{};
    int                                 collectCalls{};
    int                                 pollCalls{};
    uint32_t                            openCapacity{};
    uint32_t                            openDownsample{};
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

    void build(
        ExportSettings const&                        settings,
        state::editing::model::EditorStateExt const& project,
        SoftwareOfflineRenderSources const*          sources = nullptr
    ) {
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
        if (sources) {
            auto const software       = makeSoftwareOfflineRenderPlatformPort(*sources);
            port.publishClockSample   = software.publishClockSample;
            port.clearClockSample     = software.clearClockSample;
            port.pushEntityVisibility = software.pushEntityVisibility;
        }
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

TEST(OfflineRenderBoundaryTest, OpenPassesSsaaDownsampleOnlyWhenRenderSizeChanged) {
    ExportSettings settings;
    settings.ssaa = 2;

    Harness unchanged;
    unchanged.build(settings, {});
    unchanged.executor->executorStatus.renderSizeChanged = false;

    EXPECT_TRUE(unchanged.boundary->open(4, settings, {}));
    EXPECT_EQ(unchanged.capture.openCalls, 1);
    EXPECT_EQ(unchanged.capture.openDownsample, 1u);

    Harness changed;
    changed.build(settings, {});
    changed.executor->executorStatus.renderSizeChanged = true;

    EXPECT_TRUE(changed.boundary->open(4, settings, {}));
    EXPECT_EQ(changed.capture.openCalls, 1);
    EXPECT_EQ(changed.capture.openDownsample, 2u);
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

struct SubjectHarness {
    bool                                  hidden{};
    bool                                  thirdPerson{};
    std::vector<int>                      revealsAtSeekCount;
    core::replay::EntityVisibilityState   visibility;
    ExportSettings                        settings;
    state::editing::model::EditorStateExt project;
    Harness                               harness;

    SubjectHarness() {
        settings.startTick    = 0;
        settings.endTick      = 40;
        settings.warmupFrames = 1;
        project.totalTicks    = 40;
        state::editing::model::CameraEntity camera;
        camera.id = "subject-camera";
        state::editing::model::Clip clip;
        clip.id      = "subject-clip";
        clip.inTick  = 0;
        clip.outTick = 40;
        camera.clips.push_back(clip);
        state::editing::model::CameraKeyframe key;
        key.mode = state::editing::model::CameraKeyframeMode::FirstPerson;
        camera.keysByTick.emplace(0, key);
        project.cameras.push_back(std::move(camera));
        state::editing::ClipOps::ensureDefaultScene(project, "Scene 1", "Clip 1");
        project.visibility.hideItemDrops = true;

        SoftwareOfflineRenderSources sources;
        sources.timingMode           = SoftwareOfflineRenderTimingMode::SoftwareCounters;
        sources.presentedFrameCount  = [] { return uint64_t{0}; };
        sources.pushEntityVisibility = [this](core::replay::EntityVisibilityState state) {
            visibility = std::move(state);
        };
        sources.setSubjectHidden = [this](bool value) {
            hidden = value;
            if (!value) revealsAtSeekCount.push_back(harness.session.cutSeekCalls);
        };
        sources.setSubjectThirdPerson = [this](bool value) { thirdPerson = value; };
        harness.build(settings, project, &sources);

        ExportKeyframePorts ports;
        ports.session                  = &harness.session;
        ports.setSubjectHidden         = sources.setSubjectHidden;
        ports.setSubjectThirdPerson    = sources.setSubjectThirdPerson;
        ports.sampleRecordedPlayerView = [](core::replay::ReplaySampleTime const&) {
            return keyframe::CameraRenderState{};
        };
        harness.boundary->setKeyframePorts(std::move(ports));
    }

    void submitFirstPersonFrame() {
        ASSERT_TRUE(harness.boundary->open(4, settings, project));
        deliver(harness, makeFrame(0, 0));
        ASSERT_TRUE(hidden);
        ASSERT_TRUE(visibility.hideItemDrops);
        revealsAtSeekCount.clear();
    }
};

TEST(OfflineRenderBoundaryTest, CutRevealsSubjectBeforeSeekAndKeepsCameraTimelineAndVisibility) {
    SubjectHarness subject;
    subject.submitFirstPersonFrame();
    auto&      harness  = subject.harness;
    auto const timeline = keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Export);
    ASSERT_NE(timeline, nullptr);
    auto cut                    = makeFrame(1, 15);
    cut.hardCut                 = true;
    harness.session.seekPending = true;
    ASSERT_EQ(harness.boundary->advance(cut), OfflineRenderStepResult::Waiting);
    EXPECT_EQ(harness.session.cutSeekCalls, 1);
    EXPECT_EQ(harness.session.lastCutSeekTick, 15);
    EXPECT_EQ(subject.revealsAtSeekCount, (std::vector<int>{0}));
    EXPECT_FALSE(subject.hidden);
    EXPECT_FALSE(subject.thirdPerson);
    EXPECT_TRUE(subject.visibility.hideItemDrops);
    EXPECT_EQ(keyframe::currentCameraTimeline(keyframe::CameraTimelineSource::Export), timeline);
    EXPECT_TRUE(keyframe::sampleCameraTimeline(keyframe::CameraTimelineSource::Export, {15, 1}).has_value());
}

TEST(OfflineRenderBoundaryTest, CancelAndCompletionClearOnlyExportSubjectPresentation) {
    for (bool cancel : {false, true}) {
        SubjectHarness subject;
        subject.submitFirstPersonFrame();
        if (cancel) subject.harness.boundary->cancel();
        else subject.harness.boundary->close();
        EXPECT_FALSE(subject.hidden);
        EXPECT_FALSE(subject.revealsAtSeekCount.empty());
        EXPECT_TRUE(subject.visibility.hideItemDrops);
        EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    }
}

TEST(OfflineRenderBoundaryTest, FailedOpenReleasesSubjectPresentationAndPreservesUnrelatedVisibility) {
    SubjectHarness subject;
    subject.visibility.hideItemDrops = true;
    subject.harness.capture.onOpen   = [&] {
        subject.revealsAtSeekCount.clear();
        subject.hidden      = true;
        subject.thirdPerson = true;
    };
    subject.harness.capture.openResult = false;
    EXPECT_FALSE(subject.harness.boundary->open(4, subject.settings, subject.project));
    EXPECT_EQ(subject.harness.capture.openCalls, 1);
    EXPECT_FALSE(subject.hidden);
    EXPECT_FALSE(subject.thirdPerson);
    EXPECT_FALSE(subject.revealsAtSeekCount.empty());
    EXPECT_TRUE(subject.visibility.hideItemDrops);
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
}

TEST(OfflineRenderBoundaryTest, OpenPublishesExportCameraTimelineAndCloseResetsIt) {
    Harness        harness;
    ExportSettings settings;
    settings.startTick = 0;
    settings.endTick   = 40;

    int  hiddenCalls      = 0;
    int  thirdPersonCalls = 0;
    bool lastHidden       = true;
    bool lastThirdPerson  = true;

    ExportKeyframePorts ports;
    ports.session          = &harness.session;
    ports.setSubjectHidden = [&](bool hidden) {
        ++hiddenCalls;
        lastHidden = hidden;
    };
    ports.setSubjectThirdPerson = [&](bool thirdPerson) {
        ++thirdPersonCalls;
        lastThirdPerson = thirdPerson;
    };
    harness.boundary->setKeyframePorts(std::move(ports));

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

    ASSERT_TRUE(harness.boundary->open(4, settings, project));
    EXPECT_TRUE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    auto const viewpoint = harness.session.exportCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 12.5f);
    EXPECT_FLOAT_EQ(viewpoint->y, 75.0f);
    EXPECT_FLOAT_EQ(viewpoint->z, -3.5f);
    EXPECT_FLOAT_EQ(viewpoint->yaw, 45.0f);
    EXPECT_FLOAT_EQ(viewpoint->pitch, -15.0f);
    EXPECT_FLOAT_EQ(viewpoint->roll, 5.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 55.0f);

    hiddenCalls      = 0;
    thirdPersonCalls = 0;
    lastHidden       = true;
    lastThirdPerson  = true;

    harness.boundary->close();
    EXPECT_FALSE(keyframe::hasCameraTimeline(keyframe::CameraTimelineSource::Export));
    EXPECT_GE(hiddenCalls, 1);
    EXPECT_FALSE(lastHidden);
    EXPECT_GE(thirdPersonCalls, 1);
    EXPECT_FALSE(lastThirdPerson);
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
