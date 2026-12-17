#include "playback/exporting/ExportCoordinator.h"
#include "playback/exporting/ExportPlanCompiler.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/FrameCaptureTypes.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

struct WriterCall {
    enum class Kind : uint8_t { Open, TrySubmit, RequestFinish, RequestCancel, Wait };

    Kind                    kind{};
    uint64_t                frameIndex{};
    bool                    openResult{true};
    FrameWriterSubmitResult submitResult{FrameWriterSubmitResult::Closed};
};

class FakeFrameWriter final : public IFrameWriter {
public:
    explicit FakeFrameWriter(std::vector<WriterCall>* calls, FrameWriterStatus* status, bool* openResult)
    : mCalls(calls),
      mStatus(status),
      mOpenResult(openResult) {}

    [[nodiscard]] bool open(CompiledExportPlan const&) override {
        record(WriterCall::Kind::Open);
        mStatus->state = *mOpenResult ? FrameWriterState::Running : FrameWriterState::Faulted;
        return *mOpenResult;
    }

    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame) override {
        record(WriterCall::Kind::TrySubmit, frame.ticket.frameIndex);
        if (mNextSubmit == FrameWriterSubmitResult::Accepted) ++mStatus->submittedFrames;
        return mNextSubmit;
    }

    [[nodiscard]] bool requestFinish() override {
        record(WriterCall::Kind::RequestFinish);
        mStatus->state = FrameWriterState::Completed;
        return true;
    }

    void requestCancel() override {
        record(WriterCall::Kind::RequestCancel);
        if (mStatus->state != FrameWriterState::Completed) mStatus->state = FrameWriterState::Cancelled;
    }

    void wait() override { record(WriterCall::Kind::Wait); }

    [[nodiscard]] FrameWriterStatus status() const override { return *mStatus; }

    void setNextSubmit(FrameWriterSubmitResult result) { mNextSubmit = result; }

private:
    void record(WriterCall::Kind kind, uint64_t frameIndex = 0) {
        mCalls->push_back(
            WriterCall{
                .kind         = kind,
                .frameIndex   = frameIndex,
                .openResult   = *mOpenResult,
                .submitResult = mNextSubmit,
            }
        );
    }

    std::vector<WriterCall>* mCalls;
    FrameWriterStatus*       mStatus;
    bool*                    mOpenResult;
    FrameWriterSubmitResult  mNextSubmit{FrameWriterSubmitResult::Accepted};
};

struct CoordinatorHarness {
    std::vector<WriterCall> calls;
    FrameWriterStatus       writerStatus;
    bool                    openSucceeds{true};
    bool                    factoryReturnsNull{false};
    std::optional<bool>     probedAvailability;
    int                     factoryCalls{};
    int                     probeCalls{};
    int                     acceptedCalls{};
    uint64_t                lastAcceptedFrame{};
    bool                    lastHardCut{};
    bool                    lastMuteAudio{};
    FakeFrameWriter*        writer{};

    [[nodiscard]] ExportCoordinatorPorts ports() {
        ExportCoordinatorPorts injected;
        injected.makeWriter = [this](ExportFormat) -> std::unique_ptr<IFrameWriter> {
            ++factoryCalls;
            if (factoryReturnsNull) return nullptr;
            auto created = std::make_unique<FakeFrameWriter>(&calls, &writerStatus, &openSucceeds);
            writer       = created.get();
            return created;
        };
        injected.isFormatAvailable = [this](ExportFormat) {
            ++probeCalls;
            return probedAvailability.value_or(false);
        };
        injected.onFrameAccepted = [this](uint64_t frameIndex, bool hardCut, bool muteAudio) {
            ++acceptedCalls;
            lastAcceptedFrame = frameIndex;
            lastHardCut       = hardCut;
            lastMuteAudio     = muteAudio;
        };
        return injected;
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

ExportSettings makeSettings() {
    ExportSettings settings;
    settings.outputDirectory = "exports";
    settings.outputName      = "coordinator";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {30, 1};
    settings.resolutionX     = 1280;
    settings.resolutionY     = 720;
    settings.audio           = false;
    settings.externalAudio   = false;
    return settings;
}

visuals::CapturedFrame frameForPlan(CompiledExportPlan const& plan, uint64_t frameIndex) {
    auto const             expected = plan.frame(frameIndex);
    visuals::CapturedFrame frame;
    frame.ticket   = expected->ticket;
    frame.width    = 2;
    frame.height   = 2;
    frame.rowPitch = 8;
    return frame;
}

int countCalls(std::vector<WriterCall> const& calls, WriterCall::Kind kind) {
    int count = 0;
    for (auto const& call : calls) {
        if (call.kind == kind) ++count;
    }
    return count;
}

TEST(ExportCoordinatorTest, StartFailsWithWriterUnavailableWhenFactoryIsNull) {
    CoordinatorHarness harness;
    harness.factoryReturnsNull = true;
    ExportCoordinator coordinator(harness.ports());

    EXPECT_FALSE(coordinator.start(makeSettings(), makeProject()));

    auto const current = coordinator.status();
    EXPECT_EQ(current.state, ExportState::Faulted);
    EXPECT_EQ(current.error, ExportError::WriterUnavailable);
    EXPECT_FALSE(coordinator.plan().has_value());
    EXPECT_EQ(harness.factoryCalls, 1);
}

TEST(ExportCoordinatorTest, StartSucceedsAndReportsPlan) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    auto const         settings = makeSettings();
    auto const         project  = makeProject();

    EXPECT_TRUE(coordinator.start(settings, project));

    auto const compiled = ExportPlanCompiler::compile(settings, project);
    ASSERT_TRUE(static_cast<bool>(compiled));
    auto const current = coordinator.status();
    EXPECT_EQ(current.state, ExportState::Running);
    EXPECT_EQ(current.format, ExportFormat::PngSequence);
    EXPECT_EQ(current.totalFrames, compiled.plan->frameCount);
    ASSERT_TRUE(coordinator.plan().has_value());
    EXPECT_EQ(coordinator.plan()->frameCount, compiled.plan->frameCount);
    EXPECT_EQ(coordinator.plan()->outputPath, findAvailableExportPath(compiled.plan->outputPath));
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::Open), 1);
}

TEST(ExportCoordinatorTest, PngSequenceFormatIsAlwaysAvailable) {
    CoordinatorHarness harness;
    harness.probedAvailability = false;
    ExportCoordinator const coordinator(harness.ports());

    EXPECT_TRUE(coordinator.isFormatAvailable(ExportFormat::PngSequence));
    EXPECT_EQ(harness.probeCalls, 0);
}

TEST(ExportCoordinatorTest, OtherFormatsUseInjectedProbeAndNullProbeReportsUnavailable) {
    CoordinatorHarness available;
    available.probedAvailability = true;
    ExportCoordinator const probed(available.ports());
    EXPECT_TRUE(probed.isFormatAvailable(ExportFormat::Mp4Video));
    EXPECT_EQ(available.probeCalls, 1);

    ExportCoordinatorPorts  ports;
    ExportCoordinator const unprobed(std::move(ports));
    EXPECT_FALSE(unprobed.isFormatAvailable(ExportFormat::Mp4Video));
}

TEST(ExportCoordinatorTest, TrySubmitForwardsFrameAndInvokesFrameAcceptedHook) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    EXPECT_TRUE(coordinator.start(makeSettings(), makeProject()));
    auto const plan  = coordinator.plan();
    auto       frame = frameForPlan(*plan, 0);

    EXPECT_EQ(coordinator.trySubmit(frame), FrameWriterSubmitResult::Accepted);

    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::TrySubmit), 1);
    EXPECT_EQ(harness.calls.back().frameIndex, frame.ticket.frameIndex);
    EXPECT_EQ(harness.acceptedCalls, 1);
    EXPECT_EQ(harness.lastAcceptedFrame, frame.ticket.frameIndex);
    EXPECT_FALSE(harness.lastHardCut);
    EXPECT_FALSE(harness.lastMuteAudio);
    EXPECT_EQ(coordinator.status().submittedFrames, 1u);
}

TEST(ExportCoordinatorTest, TrySubmitSkipsNullHook) {
    ExportCoordinatorPorts ports;
    ports.makeWriter = [](ExportFormat) -> std::unique_ptr<IFrameWriter> {
        struct NullHookWriter final : IFrameWriter {
            bool open(CompiledExportPlan const&) override {
                current.state = FrameWriterState::Running;
                return true;
            }
            FrameWriterSubmitResult trySubmit(visuals::CapturedFrame&) override {
                ++current.submittedFrames;
                return FrameWriterSubmitResult::Accepted;
            }
            bool              requestFinish() override { return true; }
            void              requestCancel() override {}
            void              wait() override {}
            FrameWriterStatus status() const override { return current; }
            FrameWriterStatus current;
        };
        return std::make_unique<NullHookWriter>();
    };
    ExportCoordinator coordinator(std::move(ports));
    EXPECT_TRUE(coordinator.start(makeSettings(), makeProject()));
    auto frame = frameForPlan(*coordinator.plan(), 0);

    EXPECT_EQ(coordinator.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    EXPECT_EQ(coordinator.status().submittedFrames, 1u);
}

TEST(ExportCoordinatorTest, PauseAndResumeOnlyFlipState) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    EXPECT_TRUE(coordinator.start(makeSettings(), makeProject()));
    auto const callsBeforePause = harness.calls.size();

    EXPECT_TRUE(coordinator.pause());
    EXPECT_EQ(coordinator.status().state, ExportState::Paused);
    EXPECT_FALSE(coordinator.pause());
    EXPECT_EQ(harness.calls.size(), callsBeforePause);

    EXPECT_TRUE(coordinator.resume());
    EXPECT_EQ(coordinator.status().state, ExportState::Running);
    EXPECT_FALSE(coordinator.resume());
    EXPECT_EQ(harness.calls.size(), callsBeforePause);
}

bool finishAllFrames(ExportCoordinator& coordinator, bool audio = false) {
    auto settings  = makeSettings();
    settings.audio = audio;
    if (!coordinator.start(settings, makeProject())) return false;
    auto const plan = coordinator.plan();
    if (!plan) return false;
    for (uint64_t index = 0; index < plan->frameCount; ++index) {
        auto frame = frameForPlan(*plan, index);
        if (coordinator.trySubmit(frame) != FrameWriterSubmitResult::Accepted) return false;
    }
    return coordinator.finish();
}

TEST(ExportCoordinatorTest, FinishRequestsWriterFinalization) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    ASSERT_TRUE(finishAllFrames(coordinator, true));
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::RequestFinish), 1);
    EXPECT_EQ(coordinator.status().state, ExportState::Finalizing);
    ASSERT_TRUE(coordinator.isWriterReadyForCompletionAck());
    EXPECT_EQ(coordinator.status().state, ExportState::Finalizing);
    ASSERT_TRUE(coordinator.acknowledgeCompletion());
    EXPECT_EQ(coordinator.status().state, ExportState::Completed);
}

TEST(ExportCoordinatorTest, SilentStandaloneCompletionNeedsNoAcknowledgement) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    ASSERT_TRUE(finishAllFrames(coordinator));
    EXPECT_FALSE(coordinator.isWriterReadyForCompletionAck());
    auto const receipt = coordinator.status();
    EXPECT_EQ(receipt.state, ExportState::Completed);
    EXPECT_FALSE(coordinator.acknowledgeCompletion(1234u));
    EXPECT_EQ(coordinator.status().outputBytes, receipt.outputBytes);
}

TEST(ExportCoordinatorTest, DeferredCompletionCommitsFinalBytesExactlyOnce) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    coordinator.setDeferCompletionAck(true);
    ASSERT_TRUE(finishAllFrames(coordinator));
    EXPECT_EQ(harness.writerStatus.state, FrameWriterState::Completed);
    EXPECT_EQ(coordinator.status().state, ExportState::Finalizing);
    EXPECT_TRUE(coordinator.isWriterReadyForCompletionAck());
    auto const pending = coordinator.status();
    EXPECT_EQ(pending.state, ExportState::Finalizing);

    auto const finalBytes = pending.outputBytes + 4096u;
    ASSERT_TRUE(coordinator.acknowledgeCompletion(finalBytes));
    auto const receipt = coordinator.status();
    EXPECT_EQ(receipt.state, ExportState::Completed);
    EXPECT_EQ(receipt.outputBytes, finalBytes);
    EXPECT_EQ(receipt.outputPath, pending.outputPath);
    EXPECT_FALSE(coordinator.isWriterReadyForCompletionAck());
    EXPECT_FALSE(coordinator.acknowledgeCompletion(finalBytes + 1));
    EXPECT_EQ(coordinator.status().outputBytes, finalBytes);
    EXPECT_EQ(coordinator.status().state, ExportState::Completed);
}

TEST(ExportCoordinatorTest, AudioCompletionFailureFaultsImmediately) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    ASSERT_TRUE(finishAllFrames(coordinator, true));
    ASSERT_TRUE(coordinator.isWriterReadyForCompletionAck());
    EXPECT_EQ(coordinator.status().state, ExportState::Finalizing);

    ASSERT_TRUE(coordinator.failCompletion(ExportError::CaptureFailed, "audio capture failed"));
    auto const failed = coordinator.status();
    EXPECT_EQ(failed.state, ExportState::Faulted);
    EXPECT_EQ(failed.error, ExportError::CaptureFailed);
    EXPECT_EQ(failed.message, "audio capture failed");
    EXPECT_FALSE(coordinator.isWriterReadyForCompletionAck());
    EXPECT_FALSE(coordinator.acknowledgeCompletion(1234u));
    EXPECT_EQ(coordinator.status().state, ExportState::Faulted);
}

TEST(ExportCoordinatorTest, CancellationOverridesWriterCompletionBeforeAndAfterPolling) {
    for (bool pollFirst : {false, true}) {
        CoordinatorHarness harness;
        ExportCoordinator  coordinator(harness.ports());
        coordinator.setDeferCompletionAck(true);
        ASSERT_TRUE(finishAllFrames(coordinator));
        EXPECT_EQ(harness.writerStatus.state, FrameWriterState::Completed);
        if (pollFirst) {
            EXPECT_EQ(coordinator.status().state, ExportState::Finalizing);
            ASSERT_TRUE(coordinator.isWriterReadyForCompletionAck());
        }

        coordinator.cancel();
        EXPECT_EQ(coordinator.status().state, ExportState::Cancelled);
        EXPECT_EQ(coordinator.status().error, ExportError::Cancelled);
        EXPECT_FALSE(coordinator.isWriterReadyForCompletionAck());
        EXPECT_FALSE(coordinator.acknowledgeCompletion(1234u));
        EXPECT_EQ(coordinator.status().state, ExportState::Cancelled);
    }
}

TEST(ExportCoordinatorTest, CancelCancelsWriterAndResets) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    EXPECT_TRUE(coordinator.start(makeSettings(), makeProject()));

    coordinator.cancel();
    EXPECT_EQ(coordinator.status().state, ExportState::Cancelled);
    EXPECT_EQ(coordinator.status().error, ExportError::Cancelled);
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::RequestCancel), 1);

    coordinator.reset();
    EXPECT_EQ(coordinator.status().state, ExportState::Idle);
    EXPECT_FALSE(coordinator.plan().has_value());
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::Wait), 1);
}

TEST(ExportCoordinatorTest, FailRecordsErrorAndMessage) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());

    coordinator.fail(ExportError::CaptureFailed, "capture stopped");

    auto const current = coordinator.status();
    EXPECT_EQ(current.state, ExportState::Faulted);
    EXPECT_EQ(current.error, ExportError::CaptureFailed);
    EXPECT_EQ(current.message, "capture stopped");
}

TEST(ExportCoordinatorTest, ResetClearsPlan) {
    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());
    EXPECT_TRUE(coordinator.start(makeSettings(), makeProject()));
    ASSERT_TRUE(coordinator.plan().has_value());

    coordinator.reset();

    EXPECT_EQ(coordinator.status().state, ExportState::Idle);
    EXPECT_EQ(coordinator.status().submittedFrames, 0u);
    EXPECT_FALSE(coordinator.plan().has_value());
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::RequestCancel), 1);
    EXPECT_EQ(countCalls(harness.calls, WriterCall::Kind::Wait), 1);
}

TEST(ExportCoordinatorTest, FinishPreservesReceiptMetadataAndMeasuresOutputBytes) {
    struct TempDirGuard {
        std::filesystem::path dir;
        ~TempDirGuard() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    };

    TempDirGuard    guard{std::filesystem::temp_directory_path() / "playback_export_coordinator_receipt_test"};
    std::error_code ec;
    std::filesystem::remove_all(guard.dir, ec);
    std::filesystem::create_directories(guard.dir, ec);

    CoordinatorHarness harness;
    ExportCoordinator  coordinator(harness.ports());

    auto project                        = makeProject();
    project.totalTicks                  = 40;
    project.cameras[0].clips[0].inTick  = 10;
    project.cameras[0].clips[0].outTick = 35;

    auto settings            = makeSettings();
    settings.outputDirectory = guard.dir.string();
    settings.outputName      = "receipt";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.frameRate       = {60, 1};
    settings.resolutionX     = 1920;
    settings.resolutionY     = 1080;
    settings.rangeMode       = ExportRangeMode::SequenceInOut;
    settings.startTick       = 5;
    settings.endTick         = 35;

    ASSERT_TRUE(coordinator.start(settings, project));
    auto const plan = coordinator.plan();
    ASSERT_TRUE(plan.has_value());

    std::filesystem::create_directories(plan->outputPath, ec);
    {
        std::ofstream dummyPng(plan->outputPath / "frame_0001.png", std::ios::binary);
        dummyPng << "0123456789abcdef";
    }

    for (uint64_t index = 0; index < plan->frameCount; ++index) {
        auto frame = frameForPlan(*plan, index);
        EXPECT_EQ(coordinator.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    }

    EXPECT_TRUE(coordinator.finish());
    auto const st = coordinator.status();
    EXPECT_EQ(st.state, ExportState::Completed);
    EXPECT_EQ(st.requestedStartTick, 5);
    EXPECT_EQ(st.requestedEndTick, 35);
    EXPECT_EQ(st.effectiveStartTick, 10);
    EXPECT_EQ(st.effectiveEndTick, 35);
    EXPECT_EQ(st.outputWidth, 1920u);
    EXPECT_EQ(st.outputHeight, 1080u);
    EXPECT_EQ(st.outputFrameRate.numerator, 60);
    EXPECT_EQ(st.outputFrameRate.denominator, 1);
    EXPECT_EQ(st.outputContainer, ExportContainer::PngSequence);
    EXPECT_EQ(st.outputCodec, ExportVideoCodec::Png);
    EXPECT_GT(st.outputBytes, 0u);
    EXPECT_GE(st.elapsedSeconds, 0.0);
}

} // namespace
} // namespace playback::exporting
