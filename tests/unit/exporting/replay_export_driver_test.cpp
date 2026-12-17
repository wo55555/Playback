#include "playback/core/exporting/ExportAudioLedger.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportCoordinator.h"
#include "playback/exporting/ExportNaming.h"
#include "playback/exporting/ReplayExportDriver.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/ReplayHudVisibility.h"

#include "testing/fakes/fake_replay_session.h"
#include "testing/test_framework.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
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
    enum class Output { Normal, Missing, Empty };

    [[nodiscard]] bool open(CompiledExportPlan const& plan) override {
        ++openCalls;
        if (!openResult) return false;
        outputPath    = plan.outputPath;
        sequence      = plan.settings.format == ExportFormat::PngSequence;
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
        if (!sequence && std::filesystem::exists(outputPath)) {
            // Finish was accepted, but publication lost the race to another file.
            status_.state = FrameWriterState::Faulted;
            status_.error = ExportError::OutputExists;
            return true;
        }
        if (output != Output::Missing) {
            auto const write = [this](std::filesystem::path const& path) {
                std::ofstream file(path, std::ios::binary);
                if (output == Output::Normal) file << "video";
                file.close();
                return file.good();
            };
            if (sequence) {
                std::filesystem::create_directories(outputPath);
                for (auto index : submitted) {
                    if (!write(outputPath / std::format("frame_{:06}.png", index))) return false;
                }
            } else if (!write(outputPath)) {
                return false;
            }
        }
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

    std::filesystem::path outputPath;
    Output                output{Output::Normal};
    bool                  sequence{};
    bool                  openResult{true};
    int                   openCalls{};
    int                   finishCalls{};
    int                   cancelCalls{};
    int                   waitCalls{};
    std::vector<uint64_t> submitted;
    FrameWriterStatus     status_{};
};

class DriverTempDir {
public:
    DriverTempDir() {
        auto const root  = std::filesystem::temp_directory_path();
        auto const stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned index = 0;; ++index) {
            dir = root / ("playback_export_driver_" + std::to_string(stamp) + "_" + std::to_string(index));
            if (std::filesystem::create_directory(dir)) break;
        }
    }
    DriverTempDir(DriverTempDir const&)            = delete;
    DriverTempDir& operator=(DriverTempDir const&) = delete;
    ~DriverTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    [[nodiscard]] std::filesystem::path const& path() const { return dir; }

private:
    std::filesystem::path dir;
};

enum class WavMismatch { None, Rate, Channels, Frames };

bool writeTestWav(std::filesystem::path const& path, CompiledExportPlan const& plan, WavMismatch mismatch) {
    auto const&                        fps = plan.settings.frameRate;
    core::exporting::ExportAudioLedger ledger;
    ledger.reset(fps.numerator, fps.denominator, plan.settings.audioStereo);
    auto const    expected = ledger.idealSamples(static_cast<int64_t>(plan.frameCount));
    auto const    frames   = static_cast<uint32_t>(expected) + (mismatch == WavMismatch::Frames ? 1u : 0u);
    auto const    rate     = mismatch == WavMismatch::Rate ? 8000u : 48000u;
    auto const    channels = plan.settings.audioStereo != (mismatch == WavMismatch::Channels) ? 2u : 1u;
    auto const    stride   = channels * 2u;
    auto const    bytes    = frames * stride;
    std::ofstream file(path, std::ios::binary);
    auto const    littleEndian = [&](uint32_t value, unsigned count) {
        for (unsigned i = 0; i < count; ++i) file.put(static_cast<char>((value >> (8 * i)) & 0xff));
    };
    file << "RIFF";
    littleEndian(36 + bytes, 4);
    file << "WAVEfmt ";
    littleEndian(16, 4);
    littleEndian(1, 2); // PCM
    littleEndian(channels, 2);
    littleEndian(rate, 4);
    littleEndian(rate * stride, 4);
    littleEndian(stride, 2);
    littleEndian(16, 2);
    file << "data";
    littleEndian(bytes, 4);
    file << std::string(bytes, '\0');
    file.close();
    return file.good();
}

struct PlatformLog {
    std::vector<std::string>                 events;
    bool                                     hookResult{true};
    bool                                     clockReady{true};
    bool                                     clockAvailable{true};
    int                                      throttleCalls{};
    bool                                     writerOpenResult{true};
    std::vector<bool>                        clockHooks;
    std::vector<bool>                        ecoMode;
    int                                      exportBegins{};
    int                                      exportEnds{};
    int                                      finalizeSidecars{};
    int                                      muxCalls{};
    int                                      mixCalls{};
    bool                                     muxResult{true};
    bool                                     mixResult{true};
    WavMismatch                              captureMismatch{};
    WavMismatch                              mixMismatch{};
    bool                                     gameAudioAvailable{true};
    std::string                              beginError;
    AudioExportCaptureOutcome                outcome{};
    std::optional<AudioExportCaptureOutcome> receiptOverride;
    std::vector<ExportState>                 audioStates;
    int                                      outcomeCalls{};
    std::filesystem::path                    mixedGameAudio;
    std::filesystem::path                    muxVideo;
    std::filesystem::path                    publicPathAtMux;
    bool                                     publishedBeforeMux{};
    bool                                     clockInstalled{false};
    int                                      throughputRecords{};
    uint64_t                                 lastWorkPixels{};
    double                                   lastWallSeconds{};
    int                                      sizeRecords{};
    std::string                              lastSizeKey;
    uint64_t                                 lastActualVideoBytes{};
    uint64_t                                 lastEstimatedMidpointBytes{};
};

struct DriverHarness {
    DriverTempDir                         outputDir;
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

    enum class MissingPort { None, Probe, Finalize, Outcome };

    explicit DriverHarness(MissingPort missing = MissingPort::None) : coordinator(makeCoordinatorPorts()) {
        session.active         = true;
        session.readyForExport = true;
        ExportKeyframePorts keyframes;
        keyframes.session = &session;
        auto port         = makePlatform();
        if (missing == MissingPort::Probe) port.isGameAudioCaptureAvailable = {};
        if (missing == MissingPort::Finalize) port.finalizeSidecar = {};
        if (missing == MissingPort::Outcome) port.captureOutcome = {};
        driver = std::make_unique<ReplayExportDriver>(coordinator, session, std::move(port), std::move(keyframes));
    }

    ~DriverHarness() { (void)setExportActivityActive(false); }

    void attachRenderer() { driver->setRendererAvailable(true); }

    [[nodiscard]] ExportSettings makeSettings() const;

    [[nodiscard]] ExportCoordinatorPorts makeCoordinatorPorts() {
        ExportCoordinatorPorts ports;
        ports.makeWriter = [this](ExportFormat) -> std::unique_ptr<IFrameWriter> {
            auto created        = std::make_unique<RecordingWriter>();
            created->openResult = platform.writerOpenResult;
            writer              = created.get();
            return created;
        };
        ports.isFormatAvailable = [](ExportFormat) { return true; };
        return ports;
    }

    [[nodiscard]] ExportDriverPlatformPort makePlatform() {
        ExportDriverPlatformPort port;
        port.isIdleDetectionGuardInstalled = [] { return true; };
        port.isOfflineRenderClockAvailable = [this] { return platform.clockAvailable; };
        port.isOfflineRenderClockInstalled = [this] { return platform.clockInstalled && platform.clockReady; };
        port.hookOfflineRenderClock        = [this](bool enable) {
            platform.clockHooks.push_back(enable);
            platform.events.push_back(enable ? "install" : "unhook");
            // Installation may have changed platform state before reporting failure.
            platform.clockInstalled = enable;
            return !enable || platform.hookResult;
        };
        port.setExportThrottlingDisabled = [this](bool disabled) {
            ++platform.throttleCalls;
            platform.events.push_back(disabled ? "disable throttling" : "restore throttling");
        };
        port.applyExportEcoMode          = [this](bool active) { platform.ecoMode.push_back(active); };
        port.isGameAudioCaptureAvailable = [this] { return platform.gameAudioAvailable; };
        port.exportBegin                 = [this](ExportSettings const& settings) {
            ++platform.exportBegins;
            if (!platform.beginError.empty()) return AudioExportBeginResult{false, platform.beginError};
            auto const path = settings.outputDirectory / utf8Path(audioCaptureFileName(settings));
            auto const plan = coordinator.plan();
            if (!plan || !writeTestWav(path, *plan, platform.captureMismatch)) {
                return AudioExportBeginResult{false, "Cannot write test WAV"};
            }
            platform.outcome = {true, path, {}};
            return AudioExportBeginResult{true, {}};
        };
        port.exportEnd       = [this] { ++platform.exportEnds; };
        port.finalizeSidecar = [this] {
            platform.audioStates.push_back(coordinator.status().state);
            ++platform.finalizeSidecars;
        };
        port.sidecarPath    = [this] { return platform.outcome.sidecarPath; };
        port.captureOutcome = [this] {
            platform.audioStates.push_back(coordinator.status().state);
            ++platform.outcomeCalls;
            return platform.receiptOverride.value_or(platform.outcome);
        };
        port.muxAudioIntoVideo = [this](
                                     std::filesystem::path const& video,
                                     std::filesystem::path const&,
                                     ExportContainer,
                                     AudioCodec,
                                     uint32_t
                                 ) {
            platform.audioStates.push_back(coordinator.status().state);
            ++platform.muxCalls;
            platform.muxVideo           = video;
            platform.publicPathAtMux    = coordinator.status().outputPath;
            platform.publishedBeforeMux = std::filesystem::exists(platform.publicPathAtMux);
            if (!platform.muxResult) return false;
            std::ofstream file(video, std::ios::binary | std::ios::app);
            file << "+audio";
            file.close();
            return file.good();
        };
        port.mixExternalAudioForExport = [this](
                                             CompiledExportPlan const& plan,
                                             std::vector<state::editing::model::AudioTrack> const&,
                                             std::filesystem::path const& gameAudio,
                                             std::filesystem::path const& output
                                         ) {
            platform.audioStates.push_back(coordinator.status().state);
            ++platform.mixCalls;
            platform.mixedGameAudio = gameAudio;
            return platform.mixResult && writeTestWav(output, plan, platform.mixMismatch);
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

ExportSettings DriverHarness::makeSettings() const {
    ExportSettings settings;
    settings.outputDirectory = outputDir.path();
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
void pumpUntil(DriverHarness& harness, ExportState expected, int limit = 24) {
    auto const publicPath = harness.coordinator.status().outputPath;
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
        EXPECT_EQ(harness.coordinator.status().outputPath, publicPath);
        if (expected == ExportState::Finalizing && harness.coordinator.status().state == expected) return;
        if (expected == ExportState::Faulted) EXPECT_NE(harness.coordinator.status().state, ExportState::Completed);
    }
}

TEST(ReplayExportDriverTest, AvailabilityProbesNeverHookOrThrottle) {
    DriverHarness harness;
    harness.attachRenderer();
    for (bool available : {true, true, false, false}) {
        harness.platform.clockAvailable = available;
        EXPECT_EQ(harness.driver->isAvailable(), available);
        EXPECT_TRUE(harness.platform.clockHooks.empty());
        EXPECT_EQ(harness.platform.throttleCalls, 0);
    }
}

TEST(ReplayExportDriverTest, FailedInstallOrReadinessRollsBackBeforeThrottling) {
    for (bool installSucceeded : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        harness.platform.hookResult = installSucceeded;
        harness.platform.clockReady = !installSucceeded;
        EXPECT_FALSE(harness.driver->start(harness.makeSettings(), makeProject()));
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
    EXPECT_FALSE(harness.driver->start(harness.makeSettings(), makeProject()));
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
    EXPECT_FALSE(harness.driver->start(harness.makeSettings(), makeProject()));
    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.capture.openCalls, 1);
    expectReleasedOnce(harness);
}

TEST(ReplayExportDriverTest, ActiveResetAndDestructionCloseBoundaryBeforeReleasingTimingOnce) {
    for (bool destroy : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        ASSERT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));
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
    ASSERT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));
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

    EXPECT_FALSE(harness.driver->start(harness.makeSettings(), makeProject()));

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
    EXPECT_FALSE(harness.driver->start(harness.makeSettings(), makeProject()));

    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
    EXPECT_EQ(harness.boundaryBuilds, 0);
    EXPECT_EQ(harness.platform.clockHooks, (std::vector<bool>{true, false}));
    EXPECT_EQ(harness.platform.exportBegins, 0);
}

TEST(ReplayExportDriverTest, StartHooksClockAndEnablesEcoMode) {
    DriverHarness harness;
    harness.attachRenderer();
    EXPECT_TRUE(harness.driver->isAvailable());

    EXPECT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));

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
        auto settings          = harness.makeSettings();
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
    EXPECT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));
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
    auto settings  = harness.makeSettings();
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

TEST(ReplayExportDriverTest, PublishedSidecarReleasesScratchNameBeforeCleanup) {
    DriverHarness harness;
    harness.attachRenderer();
    auto settings  = harness.makeSettings();
    settings.audio = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    auto const scratch  = harness.platform.outcome.sidecarPath;
    auto       sidecar  = harness.coordinator.status().outputPath;
    sidecar            += ".audio.wav";
    ASSERT_NE(scratch, sidecar);
    auto const wavBytes = std::filesystem::file_size(scratch);

    // Reuse the name synchronously between publication and the driver's first scratch cleanup.
    struct ReuseScratchName {
        ReuseScratchName() {
            ports::setRenameNoReplaceHook(
                [](std::filesystem::path const& src, std::filesystem::path const& dst, std::error_code& ec) noexcept {
                    std::filesystem::rename(src, dst, ec);
                    if (ec) return false;
                    std::ofstream(src, std::ios::binary) << "foreign";
                    return true;
                }
            );
        }
        ~ReuseScratchName() { ports::setRenameNoReplaceHook(nullptr); }
    };
    {
        ReuseScratchName reuse;
        pumpUntil(harness, ExportState::Completed);
    }
    ASSERT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_EQ(std::filesystem::file_size(sidecar), wavBytes);
    harness.driver->reset();
    std::ifstream file(scratch, std::ios::binary);
    std::string   contents;
    std::getline(file, contents, '\0');
    EXPECT_EQ(contents, "foreign");
}

TEST(ReplayExportDriverTest, FinishWithoutAudioSkipsMux) {
    DriverHarness harness;
    harness.attachRenderer();
    auto settings          = harness.makeSettings();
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

TEST(ReplayExportDriverTest, MissingGameAudioPortsRejectCaptureBeforeBegin) {
    using Missing = DriverHarness::MissingPort;
    for (auto missing : {Missing::Probe, Missing::Finalize, Missing::Outcome}) {
        DriverHarness harness(missing);
        harness.attachRenderer();
        auto settings  = harness.makeSettings();
        settings.audio = true;
        EXPECT_FALSE(harness.driver->isGameAudioCaptureAvailable());
        EXPECT_FALSE(harness.driver->start(settings, makeProject()));
        EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
        EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
        EXPECT_EQ(harness.platform.exportBegins, 0);
    }
}

TEST(ReplayExportDriverTest, InvalidGameAudioFailsBeforeExternalMixCanConcealIt) {
    DriverTempDir                   dir;
    auto const                      unrelated  = dir.path() / "unrelated.wav";
    AudioExportCaptureOutcome const outcomes[] = {
        {true,  unrelated,                      {}                        },
        {false, {},                             "capture interrupted"     },
        {true,  "missing-a2-r3-08/sidecar.wav", {}                        },
        {true,  {},                             {}                        },
        {false, {},                             "empty game audio sidecar"},
    };
    for (auto const& outcome : outcomes) {
        for (bool external : {false, true}) {
            DriverHarness harness;
            harness.attachRenderer();
            harness.session.paused           = false;
            harness.platform.receiptOverride = outcome;
            auto settings                    = harness.makeSettings();
            settings.audio                   = true;
            settings.externalAudio           = external;
            ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
            if (outcome.sidecarPath == unrelated) {
                ASSERT_TRUE(
                    std::filesystem::copy_file(
                        harness.platform.outcome.sidecarPath,
                        unrelated,
                        std::filesystem::copy_options::overwrite_existing
                    )
                );
            }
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

TEST(ReplayExportDriverTest, MatchingReceiptWithoutReadableWavFaultsBeforeMix) {
    DriverHarness harness;
    harness.attachRenderer();
    auto settings          = harness.makeSettings();
    settings.audio         = true;
    settings.externalAudio = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
    std::ofstream(harness.platform.outcome.sidecarPath, std::ios::binary) << "not a WAV";
    pumpUntil(harness, ExportState::Faulted);
    EXPECT_EQ(harness.platform.outcomeCalls, 1);
    EXPECT_EQ(harness.platform.mixCalls, 0);
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
}

TEST(ReplayExportDriverTest, CapturedAndMixedWavMustMatchRateChannelsAndSampleFrames) {
    for (auto mismatch : {WavMismatch::Rate, WavMismatch::Channels, WavMismatch::Frames}) {
        for (bool mixed : {false, true}) {
            DriverHarness harness;
            harness.attachRenderer();
            if (mixed) harness.platform.mixMismatch = mismatch;
            else harness.platform.captureMismatch = mismatch;
            auto settings          = harness.makeSettings();
            settings.audio         = true;
            settings.audioStereo   = mixed;
            settings.externalAudio = true;
            ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
            pumpUntil(harness, ExportState::Faulted);
            auto const status = harness.coordinator.status();
            EXPECT_EQ(status.state, ExportState::Faulted);
            EXPECT_EQ(status.error, ExportError::CaptureUnavailable);
            EXPECT_TRUE(status.message.starts_with(mixed ? "Invalid mixed audio WAV:" : "Invalid game audio WAV:"));
            EXPECT_EQ(harness.platform.mixCalls, mixed ? 1 : 0);
            EXPECT_EQ(harness.platform.muxCalls, 0);
        }
    }
}

struct SoftwareH264Probe {
    static EncoderCapabilities software() {
        EncoderCapabilities caps;
        caps.encoders.insert("libx264");
        return caps;
    }
    SoftwareH264Probe() {
        setEncoderDetectionProbes([]() -> std::optional<EncoderCapabilities> { return software(); }, software);
    }
    ~SoftwareH264Probe() { setEncoderDetectionProbes(nullptr, nullptr); }
};

TEST(ReplayExportDriverTest, MissingOrEmptyWriterOutputFailsBeforeMux) {
    SoftwareH264Probe const probe;
    for (auto output : {RecordingWriter::Output::Missing, RecordingWriter::Output::Empty}) {
        DriverHarness harness;
        harness.attachRenderer();
        auto settings          = harness.makeSettings();
        settings.container     = ExportContainer::Mp4;
        settings.videoCodec    = ExportVideoCodec::H264;
        settings.externalAudio = true;
        ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
        ASSERT_NE(harness.writer, nullptr);
        harness.writer->output = output;
        auto const stage       = harness.writer->outputPath.parent_path();
        pumpUntil(harness, ExportState::Faulted);
        EXPECT_EQ(harness.writer->finishCalls, 1);
        EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
        EXPECT_EQ(harness.coordinator.status().error, ExportError::WriteFailed);
        EXPECT_EQ(harness.platform.mixCalls, 0);
        EXPECT_EQ(harness.platform.muxCalls, 0);
        EXPECT_FALSE(std::filesystem::exists(harness.coordinator.status().outputPath));
        EXPECT_FALSE(std::filesystem::exists(stage));
    }
}

TEST(ReplayExportDriverTest, CancelAfterWriterPublicationRetainsReceiptAndRemovesStagedVideo) {
    SoftwareH264Probe const probe;
    DriverHarness           harness;
    harness.attachRenderer();
    auto settings       = harness.makeSettings();
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    settings.audio      = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    ASSERT_NE(harness.writer, nullptr);
    auto const staged = harness.writer->outputPath;
    ASSERT_EQ(staged.parent_path().parent_path(), settings.outputDirectory);
    pumpUntil(harness, ExportState::Finalizing);
    ASSERT_EQ(harness.coordinator.status().state, ExportState::Finalizing);
    ASSERT_TRUE(harness.coordinator.isWriterReadyForCompletionAck());
    ASSERT_TRUE(harness.coordinator.hasWriterPublishedOutput());
    ASSERT_TRUE(std::filesystem::is_regular_file(staged));

    harness.driver->cancel();
    pumpUntil(harness, ExportState::Cancelled);
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Cancelled);
    EXPECT_FALSE(harness.coordinator.isWriterReadyForCompletionAck());
    EXPECT_TRUE(harness.coordinator.hasWriterPublishedOutput());
    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_EQ(harness.platform.muxCalls, 0);
    EXPECT_FALSE(std::filesystem::exists(harness.coordinator.status().outputPath));
    EXPECT_FALSE(std::filesystem::exists(staged.parent_path()));
}

TEST(ReplayExportDriverTest, WriterPublicationCollisionPreservesForeignStagedVideo) {
    SoftwareH264Probe const probe;
    DriverHarness           harness;
    harness.attachRenderer();
    auto settings       = harness.makeSettings();
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    settings.audio      = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    ASSERT_NE(harness.writer, nullptr);
    auto const staged = harness.writer->outputPath;
    ASSERT_EQ(staged.filename(), std::filesystem::path("video.mp4"));
    ASSERT_EQ(staged.parent_path().parent_path(), settings.outputDirectory);
    std::ofstream(staged, std::ios::binary) << "foreign";
    ASSERT_EQ(std::filesystem::file_size(staged), 7u);

    pumpUntil(harness, ExportState::Faulted);
    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_EQ(harness.writer->finishCalls, 1);
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
    EXPECT_EQ(harness.coordinator.status().error, ExportError::OutputExists);
    EXPECT_FALSE(harness.coordinator.hasWriterPublishedOutput());
    EXPECT_EQ(harness.platform.muxCalls, 0);
    EXPECT_FALSE(std::filesystem::exists(harness.coordinator.status().outputPath));
    harness.driver->reset();
    std::ifstream file(staged, std::ios::binary);
    std::string   contents;
    std::getline(file, contents, '\0');
    EXPECT_EQ(contents, "foreign");
}

TEST(ReplayExportDriverTest, CancelFinishesWithForeignVideoPartStillInStage) {
    SoftwareH264Probe const probe;
    DriverHarness           harness;
    harness.attachRenderer();
    auto settings       = harness.makeSettings();
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    settings.audio      = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    ASSERT_NE(harness.writer, nullptr);
    auto const stage = harness.writer->outputPath.parent_path();
    ASSERT_EQ(stage.parent_path(), settings.outputDirectory);
    auto const part = stage / "video.part.foreign.mp4";
    std::ofstream(part, std::ios::binary) << "unrelated";
    ASSERT_EQ(std::filesystem::file_size(part), 9u);

    harness.driver->cancel();
    pumpUntil(harness, ExportState::Cancelled, 4);
    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_FALSE(isExportActivityActive());
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Cancelled);
    EXPECT_FALSE(std::filesystem::exists(harness.coordinator.status().outputPath));
    std::ifstream file(part, std::ios::binary);
    std::string   contents;
    std::getline(file, contents, '\0');
    EXPECT_EQ(contents, "unrelated");
}

TEST(ReplayExportDriverTest, AudioPublicationPreservesFileCreatedDuringExport) {
    SoftwareH264Probe const probe;
    DriverHarness           harness;
    harness.attachRenderer();
    auto settings       = harness.makeSettings();
    settings.container  = ExportContainer::Mp4;
    settings.videoCodec = ExportVideoCodec::H264;
    settings.audio      = true;
    ASSERT_TRUE(harness.driver->start(settings, makeProject()));
    auto const finalPath = settings.outputDirectory / "driver.mp4";
    ASSERT_EQ(harness.coordinator.status().outputPath, finalPath);
    ASSERT_NE(harness.writer, nullptr);
    auto const staged = harness.writer->outputPath;
    ASSERT_NE(staged.parent_path(), settings.outputDirectory);
    ASSERT_FALSE(std::filesystem::exists(finalPath));
    std::ofstream(finalPath, std::ios::binary) << "external";
    ASSERT_EQ(std::filesystem::file_size(finalPath), 8u);
    pumpUntil(harness, ExportState::Faulted);
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Faulted);
    EXPECT_EQ(harness.coordinator.status().error, ExportError::WriteFailed);
    EXPECT_EQ(harness.coordinator.status().outputPath, finalPath);
    EXPECT_EQ(harness.platform.muxVideo, staged);
    EXPECT_EQ(harness.platform.publicPathAtMux, finalPath);
    EXPECT_FALSE(std::filesystem::exists(staged.parent_path()));
    std::ifstream file(finalPath, std::ios::binary);
    std::string   contents;
    std::getline(file, contents, '\0');
    EXPECT_EQ(contents, "external");
    EXPECT_EQ(std::filesystem::file_size(finalPath), 8u);
}

TEST(ReplayExportDriverTest, AudioStaysFinalizingUntilRequiredMixAndMuxSucceed) {
    SoftwareH264Probe const probe;

    enum class Failure { None, Mix, Mux };
    for (bool game : {false, true}) {
        for (bool external : {false, true}) {
            if (!game && !external) continue;
            for (auto failure : {Failure::None, Failure::Mix, Failure::Mux}) {
                if (!external && failure == Failure::Mix) continue;
                DriverHarness harness;
                harness.attachRenderer();
                harness.platform.mixResult = failure != Failure::Mix;
                harness.platform.muxResult = failure != Failure::Mux;
                auto settings              = harness.makeSettings();
                settings.container         = ExportContainer::Mp4;
                settings.videoCodec        = ExportVideoCodec::H264;
                settings.audio             = game;
                settings.audioStereo       = external;
                settings.externalAudio     = external;
                ASSERT_TRUE(harness.driver->start(settings, makeProjectWithExternalAudio()));
                auto const finalPath = settings.outputDirectory / "driver.mp4";
                ASSERT_EQ(harness.coordinator.status().outputPath, finalPath);
                ASSERT_NE(harness.writer, nullptr);
                auto const staged = harness.writer->outputPath;
                ASSERT_EQ(staged.parent_path().parent_path(), settings.outputDirectory);
                ASSERT_TRUE(std::filesystem::is_directory(staged.parent_path()));
                EXPECT_FALSE(std::filesystem::exists(finalPath));
                auto const expected = failure == Failure::None ? ExportState::Completed : ExportState::Faulted;
                pumpUntil(harness, expected);
                EXPECT_EQ(harness.platform.outcomeCalls, game ? 1 : 0);
                EXPECT_EQ(harness.platform.mixCalls, external ? 1 : 0);
                EXPECT_EQ(harness.platform.muxCalls, failure == Failure::Mix ? 0 : 1);
                if (failure != Failure::Mix) {
                    EXPECT_EQ(harness.platform.muxVideo, staged);
                    EXPECT_EQ(harness.platform.publicPathAtMux, finalPath);
                    EXPECT_FALSE(harness.platform.publishedBeforeMux);
                }
                EXPECT_EQ(harness.coordinator.status().outputPath, finalPath);
                EXPECT_FALSE(std::filesystem::exists(staged.parent_path()));
                for (auto state : harness.platform.audioStates) EXPECT_EQ(state, ExportState::Finalizing);
                EXPECT_EQ(harness.coordinator.status().state, expected);
                if (failure != Failure::None) {
                    EXPECT_EQ(harness.coordinator.status().error, ExportError::CaptureUnavailable);
                    EXPECT_FALSE(std::filesystem::exists(finalPath));
                } else {
                    std::ifstream file(finalPath, std::ios::binary);
                    std::string   contents;
                    std::getline(file, contents, '\0');
                    EXPECT_EQ(contents, "video+audio");
                }
            }
        }
    }
}

TEST(ReplayExportDriverTest, ExternalAudioMixesWithoutCaptureWhenGameAudioDisabledOrStrippedByTimelapse) {
    for (bool fixedTimelapse : {false, true}) {
        DriverHarness harness;
        harness.attachRenderer();
        harness.platform.gameAudioAvailable = false;
        auto settings                       = harness.makeSettings();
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
    EXPECT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));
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
    auto settings       = harness.makeSettings();
    settings.container  = ExportContainer::Gif;
    settings.videoCodec = ExportVideoCodec::Gif;
    settings.audio      = false;
    EXPECT_TRUE(harness.driver->start(settings, makeProject()));

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_EQ(harness.platform.throughputRecords, 1);
    EXPECT_GT(harness.platform.lastWorkPixels, 0u);
    EXPECT_GE(harness.platform.lastWallSeconds, 0.0);
    EXPECT_EQ(harness.platform.sizeRecords, 1);
    EXPECT_EQ(harness.platform.lastActualVideoBytes, 5u);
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
    EXPECT_TRUE(harness.driver->start(harness.makeSettings(), makeProject()));

    pumpUntil(harness, ExportState::Completed);

    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    EXPECT_EQ(harness.platform.throughputRecords, 0);
    EXPECT_EQ(harness.platform.sizeRecords, 0);
}

} // namespace
} // namespace playback::exporting
