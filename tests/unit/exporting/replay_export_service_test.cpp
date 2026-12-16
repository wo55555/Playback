#include "playback/core/replay/ReplayEngine.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/IOfflineRenderFrameExecutor.h"
#include "playback/exporting/OfflineRenderBoundary.h"
#include "playback/exporting/ReplayExportService.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"

#include "testing/fakes/fake_replay_backend.h"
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

class FakeFrameExecutor final : public IOfflineRenderFrameExecutor {
public:
    [[nodiscard]] bool
    open(ExportSettings const&, state::editing::model::EditorStateExt const&, std::optional<std::string>) override {
        ++openCalls;
        opened = openResult;
        return openResult;
    }
    void close() override {
        ++closeCalls;
        opened = false;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult
    executeSample(ExportFramePlan const&, OfflineRenderClockToken) override {
        return OfflineRenderFrameExecutionResult::Executed;
    }
    [[nodiscard]] OfflineRenderFrameExecutionResult executeWarmup(OfflineRenderClockToken) override {
        return OfflineRenderFrameExecutionResult::Executed;
    }
    void                                           completeWarmup() override {}
    void                                           completeSample(visuals::FrameTicket const&) override {}
    void                                           pollCapture() override {}
    [[nodiscard]] uint32_t                         extraRenders() const override { return 0; }
    [[nodiscard]] OfflineRenderFrameExecutorStatus status() const override {
        OfflineRenderFrameExecutorStatus current;
        current.uiStable = true;
        return current;
    }
    [[nodiscard]] bool isUiStable() const override { return true; }
    bool               forceFinishDimensionLoading() const override { return false; }

    bool openResult{true};
    bool opened{false};
    int  openCalls{};
    int  closeCalls{};
};

class FakeFrameCapture final : public visuals::IExportFrameCapture {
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
        captureStatus.armed          = false;
        captureStatus.bufferedFrames = static_cast<uint32_t>(readyFrames.size());
        return frame;
    }
    [[nodiscard]] visuals::FrameTapStatus exportCaptureStatus() const override { return captureStatus; }
    [[nodiscard]] bool                    canCaptureSubmittedScene() const override { return true; }
    void                                  pollFrameCapture() override {}

    std::optional<visuals::FrameTicket> armedTicket;
    std::deque<visuals::CapturedFrame>  readyFrames;
    visuals::FrameTapStatus             captureStatus{};
};

// In-memory writer. open() never touches a path, so a start cannot create the presets file.
class RecordingWriter final : public IFrameWriter {
public:
    [[nodiscard]] bool open(CompiledExportPlan const&) override {
        ++openCalls;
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
        status_.state = FrameWriterState::Completed;
        return true;
    }
    void                            requestCancel() override { ++cancelCalls; }
    void                            wait() override {}
    [[nodiscard]] FrameWriterStatus status() const override {
        auto current = status_;
        // status() is read again after requestCancel(). Until that read, Cancelling stays visible.
        if (cancelCalls > 0 && current.state != FrameWriterState::Completed) {
            current.state = FrameWriterState::Cancelled;
        }
        return current;
    }

    int                   openCalls{};
    int                   finishCalls{};
    int                   cancelCalls{};
    std::vector<uint64_t> submitted;
    FrameWriterStatus     status_{};
};

struct ServiceLog {
    int  writerBuilds{};
    int  boundaryBuilds{};
    int  exportBegins{};
    int  exportEnds{};
    int  clockHooks{};
    int  throttleCalls{};
    bool clockAvailable{true};
    bool clockInstalled{false};
    bool idleGuardInstalled{true};
    bool gameAudioAvailable{true};
    bool formatProbeResult{true};
    int  formatProbeCalls{};
    int  ticksBeforeClientUpdate{};
    int  ticksDuringGraphics{};
    int  ticks{};
};

// Session the service drives. FakeReplaySession is final, so the call log lives beside a copy of its knobs.
class RecordingSession final : public ports::IReplaySession {
public:
    [[nodiscard]] ports::ReplaySessionCapabilities capabilities() const noexcept override { return {}; }
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }
    [[nodiscard]] bool                  start(std::filesystem::path const&) override { return false; }
    void                                requestStop() override {}
    [[nodiscard]] bool                  requestReloadCurrentReplay(int) override { return false; }
    [[nodiscard]] bool                  hasPendingReload() const noexcept override { return false; }
    [[nodiscard]] bool                  replayHasServerResourcePacks() const noexcept override { return false; }
    [[nodiscard]] bool loadedWithServerResourcePacksDisabled() const noexcept override { return false; }
    [[nodiscard]] bool                  isActive() const noexcept override { return active; }
    [[nodiscard]] bool                  hasJoinedReplayWorld() const noexcept override { return false; }
    [[nodiscard]] bool                  isReplayWorldReady() const override { return false; }
    [[nodiscard]] bool                  isReadyForExport() const override { return readyForExport; }
    [[nodiscard]] std::filesystem::path getReplayFilePath() const override { return {}; }
    [[nodiscard]] std::string           recordedGameVersion() const override { return {}; }
    [[nodiscard]] core::format::ReplayCompatibilityReport compatibilityReport() const override { return {}; }

    [[nodiscard]] bool isPaused() const override { return paused; }
    [[nodiscard]] bool setPaused(bool next) override {
        ++setPausedCalls;
        paused = next;
        return true;
    }
    [[nodiscard]] int              getCurrentTick() const override { return 0; }
    [[nodiscard]] int              getAppliedReplayTick() const override { return 0; }
    [[nodiscard]] int              getTotalTicks() const override { return 0; }
    [[nodiscard]] float            previewPartialTick() const noexcept override { return 0.0f; }
    [[nodiscard]] bool             isSeekPending() const noexcept override { return false; }
    void                           requestSeek(int) override {}
    [[nodiscard]] float            getPlaybackSpeed() const override { return 1.0f; }
    void                           adjustPlaybackSpeed(int) override {}
    void                           setPlaybackSpeed(float) override {}
    void                           setClipSpeedScale(float) noexcept override {}
    [[nodiscard]] std::vector<int> getDimensionTransitionTicks() const override { return {}; }

    void setPreviewFreezeTrack(state::editing::model::FreezeTrack const&) override {}
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getEntityRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<core::replay::ReplaySampleTime> getCameraRenderSampleTime() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<keyframe::CameraRenderState>
    sampleEntityAnchor(core::replay::ReplaySampleTime const&, std::string const&) const override {
        return std::nullopt;
    }
    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const&, state::editing::model::Vec3 const&) const override {
        return {};
    }
    void                                      setShotSubject(std::optional<std::string>) override {}
    [[nodiscard]] keyframe::CameraRenderState thirdPersonView(keyframe::CameraRenderState const& eye) const override {
        return eye;
    }
    void                                                   publishCompatSnapshot() const override {}
    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override { return std::nullopt; }
    [[nodiscard]] ports::OrbitCameraSnapshot               thirdPersonOrbitSnapshot() const override { return {}; }
    [[nodiscard]] std::string                              userReplaySubjectChoice() const override { return {}; }
    void                                                   setReplaySubjectChoice(std::string) override {}
    [[nodiscard]] bool isFollowingRecordedPlayer() const noexcept override { return false; }
    void               setFollowRecordedPlayer(bool) override {}
    [[nodiscard]] bool isFollowThirdPerson() const noexcept override { return false; }
    void               setFollowThirdPerson(bool) override {}
    void               adjustThirdPersonOrbit(float, float, float) override {}
    void               adjustFreeCamera(float, float, float, float, float) override {}
    void               resetThirdPersonOrbit() override {}
    void               requestParkObserver(keyframe::CameraRenderState const&) override {}
    void               requestTeleportToRecordedPlayer() override {}
    [[nodiscard]] std::optional<int64_t> resolveReplaySubjectRawId(std::string const&) const override {
        return std::nullopt;
    }
    [[nodiscard]] uint64_t entityBindingRevision() const override { return 0; }
    void                   setTimeOfDayOverride(std::optional<double>) noexcept override {}
    void                   setWeatherOverride(core::replay::ReplayWeatherMode) noexcept override {}
    void                   enforceReplayWorldTime(std::optional<float>) override {}
    void                   setSolidSky(bool, uint32_t) noexcept override {}
    void                   applyEntityVisibility(state::editing::model::SceneVisibility const&, uint64_t) override {}
    void                   clearEntityVisibility() override {}
    void                   invalidateEntityVisibility() noexcept override {}

    // Record front-end reentry separately from legitimate timeline calls.
    [[nodiscard]] bool         isExportAvailable() const override { return recordCall(); }
    [[nodiscard]] bool         isExportFormatAvailable(ExportFormat) const override { return recordCall(); }
    [[nodiscard]] bool         isExportActive() const override { return recordCall(); }
    [[nodiscard]] ExportStatus exportStatus() const override {
        recordCall();
        return {};
    }
    void setExportRendererAvailable(bool) override { recordCall(); }
    [[nodiscard]] bool
    startExport(ExportSettings, state::editing::model::EditorStateExt const&, std::optional<std::string>) override {
        return recordCall();
    }
    void               failExport(ExportError, std::string) override { recordCall(); }
    void               cancelExport() override { recordCall(); }
    [[nodiscard]] bool pauseExport() override { return recordCall(); }
    [[nodiscard]] bool resumeExport() override { return recordCall(); }
    void               resetExport() override { recordCall(); }
    void               tickExportBeforeClientUpdate() override { recordCall(); }
    void               tickExportDuringGraphics() override { recordCall(); }
    void               tickExport() override { recordCall(); }

    [[nodiscard]] std::optional<keyframe::CameraRenderState> currentCameraViewpoint() const noexcept override {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<keyframe::CameraRenderState> exportCameraViewpoint() const noexcept override {
        return std::nullopt;
    }
    void setExportCameraViewpoint(std::optional<keyframe::CameraRenderState>) noexcept override {}
    void updateExportObserver(keyframe::CameraRenderState const&) override {}
    void setExportCompatCamera(state::editing::model::CameraKeyframeMode, std::optional<std::string>) override {}
    [[nodiscard]] bool beginExportTimeline(int) override { return true; }
    [[nodiscard]] bool beginExportCutSeek(int, bool) override { return true; }
    void               endExportTimeline() override {}
    [[nodiscard]] ports::ReplayExportTickState prepareExportTick(int) override {
        return ports::ReplayExportTickState::Unavailable;
    }
    [[nodiscard]] bool  finishExportTimelineInitialization() override { return false; }
    [[nodiscard]] bool  isDimensionTransitionPending() const noexcept override { return false; }
    void                setPreviewClipMuted(bool) noexcept override {}
    [[nodiscard]] float previewAudioVolume() const noexcept override { return 1.0f; }
    [[nodiscard]] bool  isPreviewAudioMuted() const noexcept override { return false; }
    void                updateExternalAudioPreview(
                       state::editing::model::EditorStateExt const&,
                       long double,
                       bool,
                       bool,
                       bool,
                       float,
                       bool
                   ) override {}
    void stopExternalAudioPreview() override {}
    void saveLayoutPreferences() override {}

    [[nodiscard]] std::vector<ports::ReplayPlayerInfo> replayPlayers() const override { return {}; }
    [[nodiscard]] std::vector<ports::ReplayEntityInfo> replayEntities() const override { return {}; }

    bool active{false};
    bool readyForExport{false};
    bool paused{false};
    int  setPausedCalls{};

    mutable int exportFrontEndCalls{};

private:
    bool recordCall() const {
        ++exportFrontEndCalls;
        return false;
    }
};

struct ServiceHarness {
    RecordingSession                     session;
    ServiceLog                           log;
    RecordingWriter*                     writer{};
    FakeFrameCapture                     capture;
    std::unique_ptr<ReplayExportService> service;

    ServiceHarness() : ServiceHarness(true, true) {}

    ServiceHarness(bool exportAvailable, bool formatProbeResult) {
        log.formatProbeResult  = formatProbeResult;
        session.active         = true;
        session.readyForExport = true;
        ExportKeyframePorts keyframes;
        keyframes.session = &session;
        service           = std::make_unique<ReplayExportService>(
            session,
            makeCoordinatorPorts(),
            makePlatform(),
            std::move(keyframes),
            makeOptions(exportAvailable)
        );
    }

    ~ServiceHarness() { (void)setExportActivityActive(false); }

    void attachRenderer() { service->setExportRendererAvailable(true); }

    [[nodiscard]] ReplayExportServiceOptions makeOptions(bool exportAvailable) {
        ReplayExportServiceOptions options;
        options.exportAvailable   = exportAvailable;
        options.isFormatAvailable = [this](ExportFormat const&) {
            ++log.formatProbeCalls;
            return log.formatProbeResult;
        };
        return options;
    }

    [[nodiscard]] ExportCoordinatorPorts makeCoordinatorPorts() {
        ExportCoordinatorPorts ports;
        ports.makeWriter = [this](ExportFormat) -> std::unique_ptr<IFrameWriter> {
            ++log.writerBuilds;
            auto created = std::make_unique<RecordingWriter>();
            writer       = created.get();
            return created;
        };
        // Deliberately reports every format, so a rejection can only come from the service probe.
        ports.isFormatAvailable = [](ExportFormat) { return true; };
        return ports;
    }

    [[nodiscard]] ExportDriverPlatformPort makePlatform() {
        ExportDriverPlatformPort port;
        port.isIdleDetectionGuardInstalled = [this] { return log.idleGuardInstalled; };
        port.isOfflineRenderClockAvailable = [this] { return log.clockAvailable; };
        port.setExportThrottlingDisabled   = [this](bool) { ++log.throttleCalls; };
        port.isOfflineRenderClockInstalled = [this] { return log.clockInstalled; };
        port.hookOfflineRenderClock        = [this](bool enable) {
            ++log.clockHooks;
            log.clockInstalled = enable;
            return true;
        };
        port.isGameAudioCaptureAvailable = [this] { return log.gameAudioAvailable; };
        port.exportBegin                 = [this](ExportSettings const&) {
            ++log.exportBegins;
            return AudioExportBeginResult{true, {}};
        };
        port.finalizeSidecar             = [] {};
        port.captureOutcome = [] { return AudioExportCaptureOutcome{false, {}, "No game audio captured"}; };
        port.exportEnd                   = [this] { ++log.exportEnds; };
        port.takeOfflineReplayTickPacing = [] { return runtime::OfflineReplayTickPacing{}; };
        port.makeRenderBoundary          = [this](ports::IReplaySession& replay) {
            ++log.boundaryBuilds;
            auto                      owned = std::make_unique<FakeFrameExecutor>();
            OfflineRenderPlatformPort renderPort;
            renderPort.isClockInstalled   = [] { return true; };
            renderPort.now                = [] { return std::chrono::steady_clock::time_point{}; };
            renderPort.publishClockSample = [](OfflineRenderClockSample, OfflineRenderClockToken& token) {
                token.id = 1;
                return OfflineRenderClockPublishResult::Published;
            };
            renderPort.clearClockSample = [](OfflineRenderClockToken) {};
            renderPort.wasSampleApplied = [](OfflineRenderClockToken) { return true; };
            renderPort.beginTickGate    = [] { return true; };
            renderPort.endTickGate      = [] {};
            renderPort.requestTick      = [](runtime::OfflineReplayTickToken& token) {
                token.id = 1;
                return runtime::OfflineReplayTickRequestResult::Requested;
            };
            renderPort.wasTickCompleted = [](runtime::OfflineReplayTickToken) { return true; };
            renderPort.tickCompletion   = [](runtime::OfflineReplayTickToken token) {
                runtime::OfflineReplayTickCompletion completion;
                completion.token              = token.id;
                completion.clientTickExecuted = true;
                return std::optional<runtime::OfflineReplayTickCompletion>{completion};
            };
            renderPort.capture = &capture;
            return std::make_unique<OfflineRenderBoundary>(replay, std::move(renderPort), std::move(owned));
        };
        return port;
    }
};

state::editing::model::EditorStateExt makeProject() {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 40;
    state::editing::model::CameraEntity camera;
    camera.id   = "cam-1";
    camera.name = "Main";
    state::editing::model::Clip clip;
    clip.id            = "clip-1";
    clip.inTick        = 0;
    clip.outTick       = 40;
    clip.exportEnabled = true;
    camera.clips.push_back(std::move(clip));
    project.cameras.push_back(std::move(camera));
    return project;
}

ExportSettings makeSettings(ExportContainer container = ExportContainer::PngSequence) {
    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "service";
    settings.container       = container;
    settings.videoCodec    = container == ExportContainer::PngSequence ? ExportVideoCodec::Png : ExportVideoCodec::H264;
    settings.encoder       = ExportEncoderBackend::Software;
    settings.frameRate     = {1, 1};
    settings.startTick     = 0;
    settings.endTick       = 0;
    settings.resolutionX   = 16;
    settings.resolutionY   = 16;
    settings.warmupFrames  = 0;
    settings.audio         = false;
    settings.externalAudio = false;
    return settings;
}

TEST(ReplayExportServiceTest, PureAvailabilityRejectsUnavailableClockBeforeDriverStart) {
    ServiceHarness harness;
    harness.attachRenderer();
    for (bool available : {true, true, false, false}) {
        harness.log.clockAvailable = available;
        EXPECT_EQ(harness.service->isExportAvailable(), available);
        EXPECT_EQ(harness.log.clockHooks, 0);
        EXPECT_EQ(harness.log.throttleCalls, 0);
    }
    EXPECT_FALSE(harness.service->startExport(makeSettings(), makeProject()));
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Faulted);
    EXPECT_EQ(harness.service->exportStatus().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.log.clockHooks, 0);
    EXPECT_EQ(harness.log.throttleCalls, 0);
    EXPECT_EQ(harness.log.writerBuilds, 0);
    EXPECT_EQ(harness.log.exportBegins, 0);
    EXPECT_EQ(harness.session.setPausedCalls, 0);
}

// A2-R3-08: the service rejects unavailable game audio before the driver starts work.
TEST(ReplayExportServiceTest, RequestedGameAudioUnavailableReportsCaptureUnavailable) {
    ServiceHarness harness;
    harness.attachRenderer();
    harness.log.gameAudioAvailable = false;
    auto settings                  = makeSettings();
    settings.audio                 = true;

    EXPECT_FALSE(harness.service->startExport(settings, makeProject()));
    auto const status = harness.service->exportStatus();
    EXPECT_EQ(status.state, ExportState::Faulted);
    EXPECT_EQ(status.error, ExportError::CaptureUnavailable);
    EXPECT_FALSE(status.message.empty());
    EXPECT_FALSE(harness.service->isExportActive());
    EXPECT_EQ(harness.log.exportBegins, 0);
    EXPECT_EQ(harness.log.exportEnds, 0);
    EXPECT_EQ(harness.log.writerBuilds, 0);
    EXPECT_EQ(harness.log.clockHooks, 0);
    EXPECT_EQ(harness.session.setPausedCalls, 0);
}

TEST(ReplayExportServiceTest, FixedTimelapseBypassesUnavailableGameAudio) {
    ServiceHarness harness;
    harness.attachRenderer();
    harness.log.gameAudioAvailable = false;
    auto settings                  = makeSettings();
    settings.audio                 = true;
    settings.timelapse             = true;
    ASSERT_TRUE(harness.service->startExport(settings, makeProject()));
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Running);
    EXPECT_EQ(harness.log.exportBegins, 0);
}

TEST(ReplayExportServiceTest, StartRejectedWhenFormatUnavailable) {
    ServiceHarness harness(true, false);
    harness.attachRenderer();

    EXPECT_FALSE(harness.service->isExportFormatAvailable(ExportFormat::Mp4Video));
    EXPECT_FALSE(harness.service->startExport(makeSettings(ExportContainer::Mp4), makeProject()));

    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Idle);
    EXPECT_EQ(harness.log.writerBuilds, 0);
    EXPECT_EQ(harness.log.clockHooks, 0);
    EXPECT_EQ(harness.session.setPausedCalls, 0);
    EXPECT_GT(harness.log.formatProbeCalls, 0);
}

TEST(ReplayExportServiceTest, PngSequenceStaysAvailableWithoutProbe) {
    ServiceHarness harness(true, false);

    EXPECT_TRUE(harness.service->isExportFormatAvailable(ExportFormat::PngSequence));
    EXPECT_EQ(harness.log.formatProbeCalls, 0);
}

TEST(ReplayExportServiceTest, StartSucceedsAndStatusRuns) {
    ServiceHarness harness;
    harness.attachRenderer();

    EXPECT_TRUE(harness.service->isExportAvailable());
    EXPECT_TRUE(harness.service->startExport(makeSettings(), makeProject()));

    EXPECT_TRUE(harness.service->isExportActive());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Running);
    EXPECT_EQ(harness.log.writerBuilds, 1);
    EXPECT_EQ(harness.log.boundaryBuilds, 1);
    EXPECT_EQ(harness.session.setPausedCalls, 1);
    EXPECT_TRUE(harness.session.paused);
    ASSERT_NE(harness.writer, nullptr);
    EXPECT_EQ(harness.writer->openCalls, 1);
}

TEST(ReplayExportServiceTest, StartRejectedWhenExportUnavailable) {
    ServiceHarness harness(false, true);
    harness.attachRenderer();

    EXPECT_FALSE(harness.service->isExportAvailable());
    EXPECT_FALSE(harness.service->startExport(makeSettings(), makeProject()));

    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Faulted);
    EXPECT_EQ(harness.service->exportStatus().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.log.writerBuilds, 0);
    EXPECT_EQ(harness.log.clockHooks, 0);
}

TEST(ReplayExportServiceTest, PauseResumeAndCancel) {
    ServiceHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.service->startExport(makeSettings(), makeProject()));

    EXPECT_TRUE(harness.service->pauseExport());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Paused);
    EXPECT_FALSE(harness.service->pauseExport());

    EXPECT_TRUE(harness.service->resumeExport());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Running);

    harness.service->cancelExport();
    harness.service->tickExport();

    EXPECT_FALSE(harness.service->isExportActive());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Cancelled);
    ASSERT_NE(harness.writer, nullptr);
    EXPECT_EQ(harness.writer->cancelCalls, 1);
}

TEST(ReplayExportServiceTest, ResetClearsStatus) {
    ServiceHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.service->startExport(makeSettings(), makeProject()));
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Running);

    harness.service->resetExport();

    EXPECT_FALSE(harness.service->isExportActive());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Idle);
    EXPECT_EQ(harness.service->exportStatus().error, ExportError::None);
}

TEST(ReplayExportServiceTest, FailExportReportsFault) {
    ServiceHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.service->startExport(makeSettings(), makeProject()));

    harness.service->failExport(ExportError::CaptureFailed, "renderer lost");

    // fail() cancels the writer before it returns, and the first status() read then publishes the pending fault.
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Faulted);
    harness.service->tickExport();
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Faulted);
    EXPECT_EQ(harness.service->exportStatus().error, ExportError::CaptureFailed);
}

TEST(ReplayExportServiceTest, RendererUnavailableKeepsExportUnavailable) {
    ServiceHarness harness;

    EXPECT_FALSE(harness.service->isExportAvailable());
    EXPECT_EQ(harness.log.boundaryBuilds, 0);

    harness.attachRenderer();

    EXPECT_TRUE(harness.service->isExportAvailable());
    EXPECT_EQ(harness.log.boundaryBuilds, 1);
}

TEST(ReplayExportServiceTest, TickMethodsReachTheDriverInOrder) {
    ServiceHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.service->startExport(makeSettings(), makeProject()));
    EXPECT_TRUE(harness.service->pauseExport());

    // Each tick method reaches the same driver, and a paused export stays paused across all three.
    harness.service->tickExportBeforeClientUpdate();
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Paused);
    harness.service->tickExportDuringGraphics();
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Paused);
    harness.service->tickExport();
    EXPECT_TRUE(harness.service->isExportActive());
    EXPECT_EQ(harness.service->exportStatus().state, ExportState::Paused);
}

TEST(ReplayExportServiceTest, ServiceDoesNotReenterSessionExport) {
    ServiceHarness harness;
    harness.attachRenderer();

    EXPECT_TRUE(harness.service->isExportAvailable());
    harness.service->setExportRendererAvailable(false);
    // The renderer was taken down, so start is rejected and the later controls have no active export to drive.
    EXPECT_FALSE(harness.service->startExport(makeSettings(), makeProject()));
    EXPECT_FALSE(harness.service->pauseExport());
    EXPECT_FALSE(harness.service->resumeExport());
    harness.service->cancelExport();
    harness.service->resetExport();
    harness.service->tickExportBeforeClientUpdate();
    harness.service->tickExportDuringGraphics();
    harness.service->tickExport();

    // The service drives the session's timeline, never its export front end, so a session that is itself the engine
    // cannot recurse through these calls.
    EXPECT_EQ(harness.session.exportFrontEndCalls, 0);
}

} // namespace
} // namespace playback::exporting

namespace playback::core::replay {
namespace {

// Only the pure-virtual backend methods. The export front end never reaches the world, so the rest stay defaulted.
class FrontEndBackend final : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }
    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override { return false; }
    void               leaveReplayWorld() override {}
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return {}; }
    void                                  applyConfigurationPacket(uint16_t, std::string_view) override {}
    void                                  applyGamePacket(uint16_t, std::string_view) override {}
};

TEST(ReplayEngineExportFrontEndTest, WithoutServiceStaysInert) {
    FrontEndBackend backend;
    ReplayEngine    engine(backend);

    EXPECT_FALSE(engine.isExportAvailable());
    EXPECT_FALSE(engine.isExportFormatAvailable(exporting::ExportFormat::PngSequence));
    EXPECT_FALSE(engine.isExportActive());
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Idle);
    EXPECT_FALSE(engine.startExport({}, {}));
    EXPECT_FALSE(engine.pauseExport());
    EXPECT_FALSE(engine.resumeExport());
    engine.cancelExport();
    engine.resetExport();
    engine.setExportRendererAvailable(true);
    engine.tickExportBeforeClientUpdate();
    engine.tickExportDuringGraphics();
    engine.tickExport();
    engine.failExport(exporting::ExportError::CaptureFailed, "ignored");

    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Idle);
    EXPECT_EQ(engine.exportStatus().error, exporting::ExportError::None);
}

TEST(ReplayEngineExportFrontEndTest, AttachedServiceForwards) {
    FrontEndBackend                     backend;
    ReplayEngine                        engine(backend);
    playback::exporting::ServiceHarness harness;
    engine.attachExportService(harness.service.get());
    harness.attachRenderer();

    EXPECT_TRUE(engine.isExportAvailable());
    EXPECT_TRUE(engine.isExportFormatAvailable(exporting::ExportFormat::PngSequence));
    EXPECT_TRUE(engine.startExport(playback::exporting::makeSettings(), playback::exporting::makeProject()));
    EXPECT_TRUE(engine.isExportActive());
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Running);

    EXPECT_TRUE(engine.pauseExport());
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Paused);
    EXPECT_TRUE(engine.resumeExport());
    engine.cancelExport();
    engine.tickExport();
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Cancelled);

    engine.resetExport();
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Idle);

    engine.attachExportService(nullptr);
    EXPECT_FALSE(engine.isExportAvailable());
    EXPECT_FALSE(engine.startExport(playback::exporting::makeSettings(), playback::exporting::makeProject()));
}

TEST(ReplayEngineExportFrontEndTest, TickForwardingOrder) {
    FrontEndBackend                     backend;
    ReplayEngine                        engine(backend);
    playback::exporting::ServiceHarness harness;
    engine.attachExportService(harness.service.get());
    harness.attachRenderer();
    EXPECT_TRUE(engine.startExport(playback::exporting::makeSettings(), playback::exporting::makeProject()));
    EXPECT_TRUE(engine.pauseExport());

    // The engine reaches the service in the same order the host calls it, and each call lands on the driver: a
    // paused export is still paused after all three, which only the driver's tick observes.
    engine.tickExportBeforeClientUpdate();
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Paused);
    engine.tickExportDuringGraphics();
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Paused);
    engine.tickExport();

    EXPECT_TRUE(engine.isExportActive());
    EXPECT_EQ(engine.exportStatus().state, exporting::ExportState::Paused);
    EXPECT_EQ(harness.session.exportFrontEndCalls, 0);
}

} // namespace
} // namespace playback::core::replay
