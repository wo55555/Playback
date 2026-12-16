#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportCoordinator.h"
#include "playback/exporting/ReplayExportDriver.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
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
    explicit FakeFrameExecutor(std::vector<std::string>& log) : events(log) {}

    [[nodiscard]] bool
    open(ExportSettings const&, state::editing::model::EditorStateExt const&, std::optional<std::string>) override {
        ++openCalls;
        if (!openResult) return false;
        opened = true;
        return true;
    }
    void close() override {
        ++closeCalls;
        if (opened) events.push_back("boundary closed");
        opened = false;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const&, OfflineRenderClockToken) override {
        return sampleResult;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken) override {
        ++warmupCalls;
        return warmupResult;
    }
    void                   completeWarmup() override { ++completeWarmupCalls; }
    void                   completeSample(visuals::FrameTicket const&) override { ++completeSampleCalls; }
    void                   pollCapture() override {}
    [[nodiscard]] uint32_t extraRenders() const override { return 0; }
    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override {
        OfflineRenderFrameExecutorStatus current = executorStatus;
        current.uiStable                         = true;
        return current;
    }
    [[nodiscard]] bool isUiStable() const override { return true; }
    bool               forceFinishDimensionLoading() const override { return false; }

    std::vector<std::string>&         events;
    bool                              openResult{true};
    bool                              opened{false};
    int                               openCalls{};
    int                               closeCalls{};
    OfflineRenderFrameExecutionResult sampleResult{OfflineRenderFrameExecutionResult::Executed};
    OfflineRenderFrameExecutionResult warmupResult{OfflineRenderFrameExecutionResult::Executed};
    int                               warmupCalls{};
    int                               completeWarmupCalls{};
    int                               completeSampleCalls{};
    OfflineRenderFrameExecutorStatus  executorStatus{};
};

class FakeFrameCapture final : public visuals::IExportFrameCapture {
public:
    [[nodiscard]] bool openExportCapture(uint32_t, uint32_t, std::optional<uint32_t>) override {
        ++openCalls;
        captureStatus.state = visuals::FrameTapState::Active;
        return openResult;
    }
    void closeExportCapture() override {
        ++closeCalls;
        captureStatus = {};
    }
    [[nodiscard]] bool armExportCapture(visuals::FrameTicket const& ticket) override {
        ++armCalls;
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
    void                                  pollFrameCapture() override {}

    bool                                openResult{true};
    int                                 openCalls{};
    int                                 closeCalls{};
    int                                 armCalls{};
    std::optional<visuals::FrameTicket> armedTicket;
    std::deque<visuals::CapturedFrame>  readyFrames;
    visuals::FrameTapStatus             captureStatus{};
};

class RecordingWriter final : public IFrameWriter {
public:
    [[nodiscard]] bool open(CompiledExportPlan const&) override {
        ++openCalls;
        if (!openResult) return false;
        status_.state = FrameWriterState::Running;
        return true;
    }
    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame) override {
        submitted.push_back(frame.ticket.frameIndex);
        ++status_.submittedFrames;
        return FrameWriterSubmitResult::Accepted;
    }
    [[nodiscard]] bool requestFinish() override {
        ++finishCalls;
        // The coordinator only reports Completed once the writer says so, which the next status() observes.
        status_.state = FrameWriterState::Completed;
        return true;
    }
    void requestCancel() override {
        ++cancelCalls;
        if (status_.state != FrameWriterState::Completed) status_.state = FrameWriterState::Cancelled;
    }
    void                            wait() override { ++waitCalls; }
    [[nodiscard]] FrameWriterStatus status() const override { return status_; }

    bool                  openResult{true};
    int                   openCalls{};
    int                   finishCalls{};
    int                   cancelCalls{};
    int                   waitCalls{};
    std::vector<uint64_t> submitted;
    FrameWriterStatus     status_{};
};

struct PlatformLog {
    std::vector<std::string> events;
    bool                     hookResult{true};
    bool                     clockReady{true};
    bool                     writerOpenResult{true};
    std::vector<bool>     clockHooks;
    std::vector<bool>     ecoMode;
    int                   exportBegins{};
    int                   exportEnds{};
    int                   finalizeSidecars{};
    int                   muxCalls{};
    int                   mixCalls{};
    bool                  muxResult{true};
    bool                  mixResult{true};
    bool                      gameAudioAvailable{true};
    std::string               beginError;
    AudioExportCaptureOutcome outcome{false, {}, "No game audio captured"};
    int                       outcomeCalls{};
    std::filesystem::path     mixedGameAudio;
    bool                  clockInstalled{false};
    int                   throughputRecords{};
    uint64_t              lastWorkPixels{};
    double                lastWallSeconds{};
    int                   sizeRecords{};
    std::string           lastSizeKey;
    uint64_t              lastActualVideoBytes{};
    uint64_t              lastEstimatedMidpointBytes{};
};

struct DriverHarness {
    FakeReplaySession                     session;
    PlatformLog                           platform;
    RecordingWriter*                      writer{};
    FakeFrameExecutor*                    executor{};
    FakeFrameCapture                      capture;
    OfflineRenderBoundary*                boundary{};
    std::chrono::steady_clock::time_point clock{};
    uint64_t                              nextClockId{1};
    uint64_t                              nextTickId{1};
    int                                   tickAfter{0};
    int                                   boundaryBuilds{};
    bool                                  bindStatsPorts{true};
    ExportCoordinator                     coordinator;
    std::unique_ptr<ReplayExportDriver>   driver;

    DriverHarness() : coordinator(makeCoordinatorPorts()) {
        session.active         = true;
        session.readyForExport = true;
        ExportKeyframePorts keyframes;
        keyframes.session = &session;
        driver = std::make_unique<ReplayExportDriver>(coordinator, session, makePlatform(), std::move(keyframes));
    }

    ~DriverHarness() { (void)setExportActivityActive(false); }

    void attachRenderer() { driver->setRendererAvailable(true); }

    [[nodiscard]] ExportCoordinatorPorts makeCoordinatorPorts() {
        ExportCoordinatorPorts ports;
        ports.makeWriter = [this](ExportFormat) -> std::unique_ptr<IFrameWriter> {
            auto created = std::make_unique<RecordingWriter>();
            created->openResult = platform.writerOpenResult;
            writer       = created.get();
            return created;
        };
        ports.isFormatAvailable = [](ExportFormat) { return true; };
        return ports;
    }

    [[nodiscard]] ExportDriverPlatformPort makePlatform() {
        ExportDriverPlatformPort port;
        port.isIdleDetectionGuardInstalled = [] { return true; };
        port.isOfflineRenderClockInstalled = [this] { return platform.clockInstalled && platform.clockReady; };
        port.hookOfflineRenderClock        = [this](bool enable) {
            platform.clockHooks.push_back(enable);
            platform.events.push_back(enable ? "install" : "unhook");
            // Installation may have changed platform state before reporting failure.
            platform.clockInstalled = enable;
            return !enable || platform.hookResult;
        };
        port.setExportThrottlingDisabled = [this](bool disabled) {
            platform.events.push_back(disabled ? "disable throttling" : "restore throttling");
        };
        port.applyExportEcoMode          = [this](bool active) { platform.ecoMode.push_back(active); };
        port.isGameAudioCaptureAvailable = [this] { return platform.gameAudioAvailable; };
        port.exportBegin                 = [this](ExportSettings const&) {
            ++platform.exportBegins;
            if (!platform.beginError.empty()) return AudioExportBeginResult{false, platform.beginError};
            return AudioExportBeginResult{true, {}};
        };
        port.exportEnd       = [this] { ++platform.exportEnds; };
        port.finalizeSidecar = [this] { ++platform.finalizeSidecars; };
        port.sidecarPath     = [this] { return platform.outcome.sidecarPath; };
        port.captureOutcome  = [this] {
            ++platform.outcomeCalls;
            return platform.outcome;
        };
        port.muxAudioIntoVideo =
            [this](std::filesystem::path const&, std::filesystem::path const&, ExportContainer, AudioCodec, uint32_t) {
                ++platform.muxCalls;
                return platform.muxResult;
            };
        port.mixExternalAudioForExport = [this](
                                             CompiledExportPlan const&,
                                             std::vector<state::editing::model::AudioTrack> const&,
                                             std::filesystem::path const& gameAudio,
                                             std::filesystem::path const&
                                         ) {
            ++platform.mixCalls;
            platform.mixedGameAudio = gameAudio;
            return platform.mixResult;
        };
        if (bindStatsPorts) {
            port.recordExportThroughput = [this](uint64_t workPixels, double wallSeconds) {
                ++platform.throughputRecords;
                platform.lastWorkPixels  = workPixels;
                platform.lastWallSeconds = wallSeconds;
            };
            port.recordExportSize =
                [this](std::string const& key, uint64_t actualVideoBytes, uint64_t estimatedMidpointBytes) {
                    ++platform.sizeRecords;
                    platform.lastSizeKey                = key;
                    platform.lastActualVideoBytes       = actualVideoBytes;
                    platform.lastEstimatedMidpointBytes = estimatedMidpointBytes;
                };
        }
        port.takeOfflineReplayTickPacing = [] { return runtime::OfflineReplayTickPacing{}; };
        port.makeRenderBoundary          = [this](ports::IReplaySession& replay) {
            ++boundaryBuilds;
            return makeBoundary(replay);
        };
        return port;
    }

    [[nodiscard]] std::unique_ptr<OfflineRenderBoundary> makeBoundary(ports::IReplaySession& replay) {
        auto owned = std::make_unique<FakeFrameExecutor>(platform.events);
        executor   = owned.get();
        clock      = std::chrono::steady_clock::time_point{};
        OfflineRenderPlatformPort port;
        port.isClockInstalled   = [] { return true; };
        port.now                = [this] { return clock; };
        port.publishClockSample = [this](OfflineRenderClockSample, OfflineRenderClockToken& token) {
            token.id = nextClockId++;
            return OfflineRenderClockPublishResult::Published;
        };
        port.clearClockSample = [](OfflineRenderClockToken) {};
        port.wasSampleApplied = [](OfflineRenderClockToken) { return true; };
        port.beginTickGate    = [] { return true; };
        port.endTickGate      = [] {};
        port.requestTick      = [this](runtime::OfflineReplayTickToken& token) {
            token.id = nextTickId++;
            return runtime::OfflineReplayTickRequestResult::Requested;
        };
        port.wasTickCompleted = [](runtime::OfflineReplayTickToken) { return true; };
        port.tickCompletion   = [this](runtime::OfflineReplayTickToken token) {
            runtime::OfflineReplayTickCompletion completion;
            completion.token              = token.id;
            completion.replayTickBefore   = session.appliedTick;
            completion.replayTickAfter    = tickAfter;
            completion.clientTickExecuted = true;
            return std::optional<runtime::OfflineReplayTickCompletion>{completion};
        };
        port.capture       = &capture;
        auto boundaryOwned = std::make_unique<OfflineRenderBoundary>(replay, std::move(port), std::move(owned));
        boundary           = boundaryOwned.get();
        return boundaryOwned;
    }
};

state::editing::model::EditorStateExt makeProject(int outTick = 40) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = outTick;
    state::editing::model::CameraEntity camera;
    camera.id   = "cam-1";
    camera.name = "Main";
    state::editing::model::Clip clip;
    clip.id            = "clip-1";
    clip.inTick        = 0;
    clip.outTick       = outTick;
    clip.exportEnabled = true;
    camera.clips.push_back(std::move(clip));
    project.cameras.push_back(std::move(camera));
    return project;
}

ExportSettings makeSettings() {
    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "driver";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {1, 1};
    settings.startTick       = 0;
    settings.endTick         = 0;
    settings.resolutionX     = 16;
    settings.resolutionY     = 16;
    settings.warmupFrames    = 1;
    settings.audio           = false;
    settings.externalAudio   = false;
    return settings;
}

// The adapter drives the export from tickExport(), which only calls tick().
void pumpUntil(DriverHarness& harness, ExportState, int limit = 24) {
    for (int step = 0; step < limit && harness.driver->isActive(); ++step) {
        if (harness.capture.captureStatus.armed && harness.capture.readyFrames.empty()) {
            visuals::CapturedFrame captured;
            captured.ticket = *harness.capture.armedTicket;
            captured.width  = 1;
            captured.height = 1;
            harness.capture.readyFrames.push_back(captured);
            harness.capture.captureStatus.bufferedFrames = 1;
            harness.capture.captureStatus.armed          = false;
        }
        harness.driver->tick();
    }
}

TEST(ReplayExportDriverTest, FailedInstallOrReadinessRollsBackBeforeThrottling) {
    for (bool installSucceeded : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        harness.platform.hookResult = installSucceeded;
        harness.platform.clockReady = !installSucceeded;
        EXPECT_FALSE(harness.driver->start(makeSettings(), makeProject()));
        EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
        EXPECT_FALSE(harness.platform.clockInstalled);
        EXPECT_EQ(harness.executor->openCalls, 0);
        EXPECT_EQ(harness.platform.events, (std::vector<std::string>{"install", "unhook"}));
        harness.driver.reset();
        EXPECT_EQ(harness.platform.events.size(), 2u);
    }
}

TEST(ReplayExportDriverTest, WriterOpenFailureRestoresThrottlingBeforeRemovingClock) {
    DriverHarness harness;
    harness.attachRenderer();
    harness.platform.writerOpenResult = false;
    EXPECT_FALSE(harness.driver->start(makeSettings(), makeProject()));
    EXPECT_EQ(harness.coordinator.status().error, ExportError::WriterUnavailable);
    EXPECT_EQ(harness.executor->openCalls, 0);
    EXPECT_EQ(
        harness.platform.events,
        (std::vector<std::string>{"install", "disable throttling", "restore throttling", "unhook"})
    );
    harness.driver.reset();
    EXPECT_EQ(harness.platform.events.size(), 4u);
}

void expectReleasedOnce(DriverHarness& harness) {
    std::vector<std::string> const
        expected{"install", "disable throttling", "boundary closed", "restore throttling", "unhook"};
    EXPECT_EQ(harness.platform.events, expected);
    if (harness.driver) {
        harness.driver->reset();
        harness.driver->reset();
        harness.driver.reset();
        EXPECT_EQ(harness.platform.events, expected);
    }
}

TEST(ReplayExportDriverTest, BoundaryOpenFailureClosesExecutorThenReleasesTimingOnce) {
    DriverHarness harness;
    harness.attachRenderer();
    harness.capture.openResult = false;
    EXPECT_FALSE(harness.driver->start(makeSettings(), makeProject()));
    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.capture.openCalls, 1);
    expectReleasedOnce(harness);
}

TEST(ReplayExportDriverTest, ActiveResetAndDestructionCloseBoundaryBeforeReleasingTimingOnce) {
    for (bool destroy : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        ASSERT_TRUE(harness.driver->start(makeSettings(), makeProject()));
        EXPECT_EQ(harness.platform.events, (std::vector<std::string>{"install", "disable throttling"}));
        if (destroy) harness.driver.reset();
        else harness.driver->reset();
        expectReleasedOnce(harness);
    }
}

TEST(ReplayExportDriverTest, PreinstalledClockSurvivesCancellationResetAndDestruction) {
    DriverHarness harness;
    harness.platform.clockInstalled = true;
    harness.attachRenderer();
    ASSERT_TRUE(harness.driver->start(makeSettings(), makeProject()));
    harness.driver->cancel();
    harness.driver->reset();
    harness.driver.reset();
    EXPECT_TRUE(harness.platform.clockInstalled);
    EXPECT_TRUE(harness.platform.clockHooks.empty());
    EXPECT_EQ(
        harness.platform.events,
        (std::vector<std::string>{"disable throttling", "boundary closed", "restore throttling"})
    );
}

TEST(ReplayExportDriverTest, StartFailsWhenSessionNotActive) {
    DriverHarness harness;
    harness.session.active = false;
    harness.attachRenderer();

    EXPECT_FALSE(harness.driver->start(makeSettings(), makeProject()));

    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
    EXPECT_EQ(harness.coordinator.status().error, ExportError::ReplayUnavailable);
    EXPECT_EQ(harness.platform.clockHooks, (std::vector<bool>{true, false}));
    EXPECT_EQ(harness.platform.exportBegins, 0);
    EXPECT_EQ(harness.session.setPausedCalls, 0);
}

TEST(ReplayExportDriverTest, StartFailsWhenRendererUnavailable) {
    DriverHarness harness;
    harness.session.active         = true;
    harness.session.readyForExport = true;

    EXPECT_FALSE(harness.driver->isAvailable());
    EXPECT_FALSE(harness.driver->start(makeSettings(), makeProject()));

    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.boundaryBuilds, 0);
    EXPECT_EQ(harness.platform.clockHooks, (std::vector<bool>{true, false}));
    EXPECT_EQ(harness.platform.exportBegins, 0);
}

TEST(ReplayExportDriverTest, StartHooksClockAndEnablesEcoMode) {
    DriverHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.driver->isAvailable());

    EXPECT_TRUE(harness.driver->start(makeSettings(), makeProject()));

    EXPECT_TRUE(harness.driver->isActive());
    EXPECT_TRUE(isExportActivityActive());
    // The flag changes once on start, so Eco Mode is applied once. A later false is the catch path, which is a no-op
    // unless Eco Mode was suspended.
    EXPECT_EQ(harness.platform.ecoMode, (std::vector<bool>{true}));
    EXPECT_EQ(harness.platform.clockHooks, (std::vector<bool>{true}));
    EXPECT_EQ(harness.boundaryBuilds, 1);
    EXPECT_EQ(harness.session.setPausedCalls, 1);
    EXPECT_TRUE(harness.session.paused);
    EXPECT_EQ(harness.executor->openCalls, 1);
    EXPECT_EQ(harness.platform.exportBegins, 0);
}

// A2-R3-08: both audio startup failures occur after writer open but before replay mutation.
TEST(ReplayExportDriverTest, GameAudioStartupFailureCancelsWriterAndReleasesTimingWithoutTouchingReplay) {
    for (bool available : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        harness.platform.gameAudioAvailable = available;
        if (available) harness.platform.beginError = "audio device lost";
        harness.session.paused = false;
        auto settings          = makeSettings();
        settings.audio         = true;
        settings.hideHud       = true;

        EXPECT_FALSE(harness.driver->start(settings, makeProject()));
        auto const status = harness.coordinator.status();
        EXPECT_EQ(status.state, ExportState::Faulted);
        EXPECT_EQ(status.error, ExportError::CaptureUnavailable);
        if (available) EXPECT_EQ(status.message, harness.platform.beginError);
        ASSERT_NE(harness.writer, nullptr);
        EXPECT_EQ(harness.writer->cancelCalls, 1);
        EXPECT_EQ(harness.writer->status().state, FrameWriterState::Cancelled);
        EXPECT_FALSE(harness.platform.clockInstalled);
        EXPECT_EQ(harness.session.compatPublishes, 0);
        EXPECT_FALSE(visuals::isWholeHudHiddenNow());
        harness.driver->tick();
        EXPECT_FALSE(harness.driver->isActive());
        EXPECT_FALSE(isExportActivityActive());
        EXPECT_EQ(harness.executor->openCalls, 0);
        EXPECT_EQ(harness.session.setPausedCalls, 0);
        EXPECT_FALSE(harness.session.paused);
        EXPECT_FALSE(visuals::isWholeHudHiddenNow());
        EXPECT_TRUE(harness.platform.ecoMode.empty());
        harness.driver.reset();
        EXPECT_EQ(harness.platform.exportBegins, available ? 1 : 0);
        EXPECT_EQ(harness.platform.exportEnds, 0);
        EXPECT_EQ(harness.platform.finalizeSidecars, 0);
        EXPECT_EQ(harness.platform.outcomeCalls, 0);
        EXPECT_EQ(
            harness.platform.events,
            (std::vector<std::string>{"install", "disable throttling", "restore throttling", "unhook"})
        );
    }
}

TEST(ReplayExportDriverTest, CancelRestoresEcoModeAndClock) {
    DriverHarness harness;
    harness.attachRenderer();
    harness.session.paused = true;
    EXPECT_TRUE(harness.driver->start(makeSettings(), makeProject()));
    EXPECT_TRUE(isExportActivityActive());

    harness.driver->cancel();
    harness.driver->tick();

    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_FALSE(isExportActivityActive());
    // Cancel changes the flag once, so the restore is one false. The catch-path false only runs if cancel throws.
    EXPECT_EQ(harness.platform.ecoMode, (std::vector<bool>{true, false}));
    EXPECT_EQ(harness.platform.clockHooks, (std::vector<bool>{true, false}));
    EXPECT_EQ(harness.platform.exportEnds, 0);
    EXPECT_TRUE(harness.session.paused);
    EXPECT_GT(harness.executor->closeCalls, 0);
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Cancelled);
    expectReleasedOnce(harness);
}

TEST(ReplayExportDriverTest, CancelEndsArmedGameAudioOnceWithoutFinalizing) {
    DriverHarness harness;
    harness.attachRenderer();
    auto settings  = makeSettings();
    settings.audio = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    harness.driver->cancel();
    harness.driver->tick();
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Cancelled);
    expectReleasedOnce(harness);
    EXPECT_EQ(harness.platform.exportBegins, 1);
    EXPECT_EQ(harness.platform.exportEnds, 1);
    EXPECT_EQ(harness.platform.finalizeSidecars, 0);
    EXPECT_EQ(harness.platform.outcomeCalls, 0);
}

TEST(ReplayExportDriverTest, FinishWithoutAudioSkipsMux) {
    DriverHarness harness;
    harness.attachRenderer();
    auto settings          = makeSettings();
    settings.audio         = false;
    settings.externalAudio = false;
    EXPECT_TRUE(harness.driver->start(settings, makeProject()));

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_FALSE(isExportActivityActive());
    EXPECT_EQ(harness.platform.exportBegins, 0);
    EXPECT_EQ(harness.platform.finalizeSidecars, 0);
    EXPECT_EQ(harness.platform.outcomeCalls, 0);
    EXPECT_EQ(harness.platform.muxCalls, 0);
    EXPECT_EQ(harness.platform.mixCalls, 0);
    EXPECT_EQ(harness.platform.exportEnds, 0);
    ASSERT_NE(harness.writer, nullptr);
    EXPECT_EQ(harness.writer->finishCalls, 1);
    EXPECT_FALSE(harness.writer->submitted.empty());
    expectReleasedOnce(harness);
}

state::editing::model::EditorStateExt makeProjectWithExternalAudio() {
    auto                              project = makeProject();
    state::editing::model::AudioTrack track;
    track.id      = "audio-1";
    track.enabled = true;
    state::editing::model::AudioClip clip;
    clip.id       = "clip-audio";
    clip.filePath = "theme.wav";
    clip.volume   = 1.0f;
    track.clips.push_back(std::move(clip));
    project.audioTracks.push_back(std::move(track));
    return project;
}

TEST(ReplayExportDriverTest, InvalidGameAudioFailsBeforeExternalMixCanConcealIt) {
    AudioExportCaptureOutcome const outcomes[] = {
        {false, {},                             "capture interrupted"     },
        {true,  "missing-a2-r3-08/sidecar.wav", {}                        },
        {true,  {},                             {}                        },
        {false, {},                             "empty game audio sidecar"},
    };
    for (auto const& outcome : outcomes) {
        for (bool external : {false, true}) {
            DriverHarness harness;
            harness.attachRenderer();
            harness.session.paused   = false;
            harness.platform.outcome = outcome;
            auto settings            = makeSettings();
            settings.audio           = true;
            settings.externalAudio   = external;
            ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
            pumpUntil(harness, ExportState::Faulted);

            auto const status = harness.coordinator.status();
            EXPECT_EQ(status.state, ExportState::Faulted);
            EXPECT_EQ(status.error, ExportError::CaptureUnavailable);
            if (!outcome.errorMessage.empty()) EXPECT_EQ(status.message, outcome.errorMessage);
            EXPECT_FALSE(harness.driver->isActive());
            EXPECT_FALSE(isExportActivityActive());
            EXPECT_FALSE(harness.session.paused);
            EXPECT_EQ(harness.platform.mixCalls, 0);
            EXPECT_EQ(harness.platform.muxCalls, 0);
            expectReleasedOnce(harness);
            EXPECT_EQ(harness.platform.exportBegins, 1);
            EXPECT_EQ(harness.platform.exportEnds, 1);
            EXPECT_EQ(harness.platform.finalizeSidecars, 1);
            EXPECT_EQ(harness.platform.outcomeCalls, 1);
        }
    }
}

TEST(ReplayExportDriverTest, ExternalAudioMixesWithoutCaptureWhenGameAudioDisabledOrStrippedByTimelapse) {
    for (bool fixedTimelapse : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        harness.platform.gameAudioAvailable = false;
        auto settings                       = makeSettings();
        settings.audio                      = fixedTimelapse;
        settings.timelapse                  = fixedTimelapse;
        // Cover the 40-tick clip in one timelapse frame: the fake replay only completes seeks at tick zero.
        settings.timelapseIntervalMs = 2000;
        settings.externalAudio       = true;
        ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
        auto const plan = harness.coordinator.plan();
        ASSERT_TRUE(plan);
        EXPECT_EQ(plan->settings.timelapse, fixedTimelapse);
        EXPECT_FALSE(plan->settings.audio);
        EXPECT_TRUE(plan->settings.externalAudio);
        pumpUntil(harness, ExportState::Completed);

        EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
        EXPECT_EQ(harness.platform.exportBegins, 0);
        EXPECT_EQ(harness.platform.finalizeSidecars, 0);
        EXPECT_EQ(harness.platform.outcomeCalls, 0);
        EXPECT_EQ(harness.platform.mixCalls, 1);
        EXPECT_TRUE(harness.platform.mixedGameAudio.empty());
        EXPECT_EQ(harness.platform.muxCalls, 0);
        EXPECT_EQ(harness.platform.exportEnds, 0);
    }
}

TEST(ReplayExportDriverTest, DriverRestoresPausedStateAfterExport) {
    DriverHarness harness;
    harness.attachRenderer();
    harness.session.paused = false;
    EXPECT_TRUE(harness.driver->start(makeSettings(), makeProject()));
    EXPECT_TRUE(harness.session.paused);
    EXPECT_EQ(harness.session.setPausedCalls, 1);

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_FALSE(harness.session.paused);
    EXPECT_EQ(harness.session.setPausedCalls, 2);
    EXPECT_GT(harness.session.compatPublishes, 0);
    EXPECT_FALSE(visuals::isWholeHudHiddenNow());
}

TEST(ReplayExportDriverTest, DriverReportsThroughputThroughPortOnCompletion) {
    DriverHarness harness;
    harness.attachRenderer();
    // The default probe only knows the PNG encoder, so a GIF plan is rejected before start. The compiler asks the
    // detected probe, which has to name the software GIF encoder.
    auto const detected = []() -> std::optional<EncoderCapabilities> {
        EncoderCapabilities caps;
        caps.encoders.insert("gif");
        return caps;
    };
    auto const fallback = []() -> EncoderCapabilities {
        EncoderCapabilities caps;
        caps.encoders.insert("gif");
        return caps;
    };
    setEncoderDetectionProbes(detected, fallback);
    struct ProbeReset {
        ~ProbeReset() { setEncoderDetectionProbes(nullptr, nullptr); }
    } const probeReset;
    // GIF is one file and muxes no audio, so completion records the size before any sidecar is written.
    auto settings       = makeSettings();
    settings.container  = ExportContainer::Gif;
    settings.videoCodec = ExportVideoCodec::Gif;
    settings.audio      = false;
    EXPECT_TRUE(harness.driver->start(settings, makeProject()));

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_EQ(harness.platform.throughputRecords, 1);
    EXPECT_GT(harness.platform.lastWorkPixels, 0u);
    EXPECT_GE(harness.platform.lastWallSeconds, 0.0);
    // The output path is not a regular file in the in-memory fake, so the size record is skipped.
    EXPECT_EQ(harness.platform.sizeRecords, 0);
}

TEST(ReplayExportDriverTest, DriverSkipsStatsWhenPortsAreNull) {
    DriverHarness harness;
    harness.bindStatsPorts = false;
    ExportKeyframePorts keyframes;
    keyframes.session = &harness.session;
    harness.driver    = std::make_unique<ReplayExportDriver>(
        harness.coordinator,
        harness.session,
        harness.makePlatform(),
        std::move(keyframes)
    );
    harness.attachRenderer();
    EXPECT_TRUE(harness.driver->start(makeSettings(), makeProject()));

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_EQ(harness.platform.throughputRecords, 0);
    EXPECT_EQ(harness.platform.sizeRecords, 0);
}

} // namespace
} // namespace playback::exporting
