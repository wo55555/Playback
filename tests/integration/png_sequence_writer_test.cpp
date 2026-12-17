#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportCoordinator.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/exporting/ReplayExportDriver.h"
#include "playback/platform/io/StbImageCodec.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/ScopedPortRegistration.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/ExportFrameCapture.h"
#include "playback/visuals/FrameCaptureTypes.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "testing/fakes/fake_replay_session.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using testing::ScopedTempDir;

struct ScopedStbImageCodec {
    platform::io::StbImageCodec                       codec;
    ports::ScopedPortRegistration<ports::IImageCodec> guard{&codec, &ports::tryImageCodec, &ports::setImageCodec};
};

CompiledExportPlan makePngPlan(std::filesystem::path const& outputDirectory) {
    CompiledExportPlan plan;
    plan.settings.outputDirectory       = outputDirectory.parent_path();
    plan.settings.outputName            = outputDirectory.filename().string();
    plan.settings.frameRate             = {60, 1};
    plan.settings.resolutionX           = 2;
    plan.settings.resolutionY           = 2;
    plan.settings.container             = ExportContainer::PngSequence;
    plan.settings.videoCodec            = ExportVideoCodec::Png;
    plan.settings.format                = ExportFormat::PngSequence;
    plan.settings.transparentBackground = false;
    plan.outputPath                     = outputDirectory;
    plan.frameCount                     = 3;
    return plan;
}

visuals::CapturedFrame makeTinyFrame(uint64_t frameIndex, uint8_t red) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = frameIndex;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(frameIndex);
    frame.ticket.ptsDenominator = 1;
    frame.width                 = 2;
    frame.height                = 2;
    frame.rowPitch              = 8;
    frame.pixelFormat           = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.pixels.assign(16, std::byte{0});
    for (uint32_t i = 0; i < 4; ++i) {
        auto* pixel = reinterpret_cast<uint8_t*>(frame.pixels.data()) + static_cast<size_t>(i) * 4;
        pixel[0]    = red;
        pixel[3]    = 255;
    }
    return frame;
}

std::vector<uint8_t> readAllBytes(std::filesystem::path const& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in.is_open()) return {};
    auto const size = in.tellg();
    if (size <= 0) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(bytes.data()), size);
    return bytes;
}

bool hasPngSignature(std::filesystem::path const& path) {
    auto const           bytes       = readAllBytes(path);
    static uint8_t const signature[] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    return bytes.size() >= sizeof(signature) && std::memcmp(bytes.data(), signature, sizeof(signature)) == 0;
}

TEST(PngSequenceWriterTest, WritesSequentialZeroPaddedPngFiles) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_sequence_write");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    for (uint64_t index = 0; index < 3; ++index) {
        auto frame = makeTinyFrame(index, static_cast<uint8_t>(index + 1));
        EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    }
    ASSERT_TRUE(writer.requestFinish());
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_EQ(done.submittedFrames, 3u);
    EXPECT_EQ(done.writtenFrames, 3u);

    for (uint64_t index = 0; index < 3; ++index) {
        auto name = std::string("frame_") + (index < 10 ? "00000" : "0000") + std::to_string(index) + ".png";
        auto path = output / name;
        EXPECT_TRUE(std::filesystem::is_regular_file(path));
        EXPECT_TRUE(hasPngSignature(path));
    }
    EXPECT_EQ(done.latestFramePath.filename().string(), "frame_000002.png");
}

TEST(PngSequenceWriterTest, CancelStopsAndReportsStatus) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_sequence_cancel");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto frame = makeTinyFrame(0, 9);
    EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    writer.requestCancel();
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Cancelled);
    EXPECT_EQ(done.error, ExportError::None);
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Closed);
}

bool writeFirstFrame(PngSequenceWriter& writer, std::filesystem::path const& output) {
    auto frame = makeTinyFrame(0, 9);
    if (writer.trySubmit(frame) != FrameWriterSubmitResult::Accepted) return false;
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (writer.status().writtenFrames == 0) {
        if (std::chrono::steady_clock::now() >= deadline) return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_FALSE(std::filesystem::exists(output / "frame_000000.png"));
    return true;
}

void expectOnlyEntry(std::filesystem::path const& expected) {
    auto it = std::filesystem::directory_iterator(expected.parent_path());
    ASSERT_NE(it, std::filesystem::directory_iterator{});
    EXPECT_EQ(it->path(), expected);
    ++it;
    EXPECT_EQ(it, std::filesystem::directory_iterator{});
}

TEST(PngSequenceWriterTest, FailedWriteRemovesPartialFrameButPreservesForeignStageFile) {
    struct FailingCodec final : ports::IImageCodec {
        std::filesystem::path partial;
        mutable bool          sawClaimedFrame{};
        mutable bool          usedFileEncoder{};

        bool encodeRgbaPngToFile(
            std::filesystem::path const&,
            uint32_t,
            uint32_t,
            uint8_t const*,
            uint32_t,
            bool
        ) const override {
            usedFileEncoder = true;
            return false;
        }

        bool encodeRgbaPngToBytes(
            uint32_t,
            uint32_t,
            uint8_t const*,
            uint32_t,
            std::vector<uint8_t>& outPng,
            bool
        ) const override {
            sawClaimedFrame = std::filesystem::is_regular_file(partial);
            outPng          = {0x89, 'P', 'N', 'G'};
            return false;
        }

        bool decodePngToRgba(
            std::span<uint8_t const>,
            ports::DecodedRgbaImage&,
            uint32_t,
            uint32_t,
            uint32_t
        ) const override {
            return false;
        }
    } codec;
    ports::ScopedPortRegistration<ports::IImageCodec> guard{&codec, &ports::tryImageCodec, &ports::setImageCodec};
    ScopedTempDir const                               temp("png_partial_write");
    auto const                                        output = temp.child("frames");
    PngSequenceWriter                                 writer(1);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    auto const entry = std::filesystem::directory_iterator(output.parent_path());
    ASSERT_NE(entry, std::filesystem::directory_iterator{});
    codec.partial = entry->path() / "frame_000000.png";
    ASSERT_FALSE(std::filesystem::exists(codec.partial));
    auto const foreign = entry->path() / "frame_000001.png";
    std::ofstream(foreign, std::ios::binary) << 'x';
    ASSERT_TRUE(readAllBytes(foreign) == std::vector<uint8_t>{'x'});

    auto frame = makeTinyFrame(0, 9);
    ASSERT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    (void)writer.requestFinish(); // The worker may already have reported the failure.
    writer.wait();
    EXPECT_TRUE(codec.sawClaimedFrame);
    EXPECT_FALSE(codec.usedFileEncoder);
    EXPECT_EQ(writer.status().state, FrameWriterState::Faulted);
    EXPECT_EQ(writer.status().error, ExportError::WriteFailed);
    EXPECT_EQ(writer.status().writtenFrames, 0u);
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_FALSE(std::filesystem::exists(codec.partial));
    expectOnlyEntry(foreign);
    EXPECT_TRUE(readAllBytes(foreign) == std::vector<uint8_t>{'x'});
}

TEST(PngSequenceWriterTest, RefusesToClaimAnExistingStageFrame) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_stage_collision");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(1);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    auto const entry = std::filesystem::directory_iterator(temp.path());
    ASSERT_NE(entry, std::filesystem::directory_iterator{});
    auto const foreign = entry->path() / "frame_000000.png";
    std::ofstream(foreign, std::ios::binary) << 'x';

    auto frame = makeTinyFrame(0, 9);
    ASSERT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    (void)writer.requestFinish();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Faulted);
    EXPECT_EQ(writer.status().error, ExportError::WriteFailed);
    EXPECT_EQ(writer.status().writtenFrames, 0u);
    EXPECT_FALSE(std::filesystem::exists(output));
    expectOnlyEntry(foreign);
    EXPECT_TRUE(readAllBytes(foreign) == std::vector<uint8_t>{'x'});
}

TEST(PngSequenceWriterTest, CancelPreservesUnrelatedFileInNewDirectory) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_cancel_new");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_TRUE(writeFirstFrame(writer, output));
    ASSERT_FALSE(std::filesystem::exists(output));
    ASSERT_TRUE(std::filesystem::create_directory(output));
    auto const note = output / "notes.txt";
    std::ofstream(note, std::ios::binary) << 'x';

    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    expectOnlyEntry(output);
    expectOnlyEntry(note);
    EXPECT_TRUE(readAllBytes(note) == std::vector<uint8_t>{'x'});
}

TEST(PngSequenceWriterTest, CancelPreservesUnsubmittedFramesInExistingDirectory) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_cancel_existing");
    auto const                occupied = temp.child("occupied");
    ASSERT_TRUE(std::filesystem::create_directory(occupied));
    auto const existing = occupied / "frame_000001.png";
    std::ofstream(existing, std::ios::binary) << 'y';
    PngSequenceWriter writer(4);
    ASSERT_FALSE(writer.open(makePngPlan(occupied)));
    EXPECT_EQ(writer.status().error, ExportError::OutputExists);
    ASSERT_TRUE(readAllBytes(existing) == std::vector<uint8_t>{'y'});

    auto const output = temp.child("frames");
    ASSERT_TRUE(std::filesystem::create_directory(output));
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_TRUE(writeFirstFrame(writer, output));
    ASSERT_TRUE(std::filesystem::is_empty(output));
    auto const next = output / existing.filename();
    std::filesystem::rename(existing, next);
    ASSERT_TRUE(std::filesystem::remove(occupied));

    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    expectOnlyEntry(output);
    expectOnlyEntry(next);
    EXPECT_TRUE(readAllBytes(next) == std::vector<uint8_t>{'y'});
}

TEST(PngSequenceWriterTest, CancelPreservesExternallyReplacedFrameAndRemovesOwnedFrames) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_cancel_replaced");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    for (uint64_t index = 0; index < 3; ++index) {
        auto frame = makeTinyFrame(index, 9);
        ASSERT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    }
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (writer.status().writtenFrames < 3) {
        ASSERT_TRUE(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    ASSERT_FALSE(std::filesystem::exists(output));
    ASSERT_TRUE(std::filesystem::create_directory(output));
    auto const                 replaced = output / "frame_000001.png";
    std::vector<uint8_t> const replacement{'n', 0, 'w', 0xff};
    std::ofstream(replaced, std::ios::binary)
        .write(reinterpret_cast<char const*>(replacement.data()), static_cast<std::streamsize>(replacement.size()));
    ASSERT_TRUE(readAllBytes(replaced) == replacement);

    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    expectOnlyEntry(output);
    expectOnlyEntry(replaced);
    EXPECT_TRUE(readAllBytes(replaced) == replacement);
}

TEST(PngSequenceWriterTest, CancelPreservesFileReplacingOutputDirectory) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_cancel_output_file");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(std::filesystem::create_directory(output));
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_TRUE(writeFirstFrame(writer, output));
    ASSERT_TRUE(std::filesystem::remove(output));
    std::ofstream(output, std::ios::binary) << 'z';

    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    expectOnlyEntry(output);
    EXPECT_TRUE(readAllBytes(output) == std::vector<uint8_t>{'z'});
}

TEST(PngSequenceWriterTest, CancelRemovesEmptyNewDirectory) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_cancel_empty");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_FALSE(std::filesystem::exists(output));
    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    EXPECT_TRUE(std::filesystem::is_empty(temp.path()));
}

TEST(PngSequenceWriterTest, FinishPreservesLateOutputFileAndCleansStaging) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_finish_output_file");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_TRUE(writeFirstFrame(writer, output));
    ASSERT_FALSE(std::filesystem::exists(output));
    std::ofstream(output, std::ios::binary) << 'x';

    ASSERT_TRUE(writer.requestFinish());
    writer.wait();
    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Faulted);
    EXPECT_TRUE(done.error == ExportError::OutputExists || done.error == ExportError::WriteFailed);
    expectOnlyEntry(output);
    EXPECT_TRUE(readAllBytes(output) == std::vector<uint8_t>{'x'});
}

TEST(PngSequenceWriterTest, FinishFlushesQueuedFrames) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_sequence_finish");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(1);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto first = makeTinyFrame(0, 4);
    ASSERT_EQ(writer.trySubmit(first), FrameWriterSubmitResult::Accepted);
    ASSERT_TRUE(writer.requestFinish());

    auto extra = makeTinyFrame(1, 5);
    EXPECT_EQ(writer.trySubmit(extra), FrameWriterSubmitResult::Closed);
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Completed);
    EXPECT_EQ(done.writtenFrames, 1u);
    EXPECT_TRUE(hasPngSignature(output / "frame_000000.png"));
    EXPECT_FALSE(std::filesystem::exists(output / "frame_000001.png"));
}

TEST(PngSequenceWriterTest, RejectsOutOfOrderFrameIndex) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_sequence_order");
    auto const                output = temp.child("frames");
    PngSequenceWriter         writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));

    auto skipped = makeTinyFrame(2, 7);
    EXPECT_EQ(writer.trySubmit(skipped), FrameWriterSubmitResult::Failed);
    writer.wait();

    auto const done = writer.status();
    EXPECT_EQ(done.state, FrameWriterState::Faulted);
    EXPECT_EQ(done.error, ExportError::FrameOutOfOrder);
    EXPECT_EQ(done.writtenFrames, 0u);
    EXPECT_FALSE(std::filesystem::exists(output));
}

class StubFrameExecutor final : public IOfflineRenderFrameExecutor {
public:
    [[nodiscard]] bool
    open(ExportSettings const&, state::editing::model::EditorStateExt const&, std::optional<std::string>) override {
        return true;
    }
    void close() override {}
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
        OfflineRenderFrameExecutorStatus current{};
        current.uiStable = true;
        return current;
    }
    [[nodiscard]] bool isUiStable() const override { return true; }
    bool               forceFinishDimensionLoading() const override { return false; }
};

class StubFrameCapture final : public visuals::IExportFrameCapture {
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
    void                                  pollFrameCapture() override {}

    std::optional<visuals::FrameTicket> armedTicket;
    std::deque<visuals::CapturedFrame>  readyFrames;
    visuals::FrameTapStatus             captureStatus{};
};

class FileCreatingWriter final : public IFrameWriter {
public:
    explicit FileCreatingWriter(size_t payloadBytes) : mPayloadBytes(payloadBytes) {}

    [[nodiscard]] bool open(CompiledExportPlan const& plan) override {
        mOutputPath   = plan.outputPath;
        mStatus.state = FrameWriterState::Running;
        return true;
    }
    [[nodiscard]] FrameWriterSubmitResult trySubmit(visuals::CapturedFrame&) override {
        ++mStatus.submittedFrames;
        ++mStatus.writtenFrames;
        return FrameWriterSubmitResult::Accepted;
    }
    [[nodiscard]] bool requestFinish() override {
        std::error_code ec;
        if (mOutputPath.has_parent_path()) std::filesystem::create_directories(mOutputPath.parent_path(), ec);
        std::ofstream out(mOutputPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            mStatus.state = FrameWriterState::Faulted;
            mStatus.error = ExportError::WriteFailed;
            return false;
        }
        std::string const payload(mPayloadBytes, 'G');
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.close();
        mStatus.state = FrameWriterState::Completed;
        return true;
    }
    void requestCancel() override {
        if (mStatus.state != FrameWriterState::Completed) mStatus.state = FrameWriterState::Cancelled;
    }
    void                            wait() override {}
    [[nodiscard]] FrameWriterStatus status() const override { return mStatus; }

private:
    size_t                mPayloadBytes{};
    std::filesystem::path mOutputPath;
    FrameWriterStatus     mStatus{};
};

struct SizeRecord {
    std::string key;
    uint64_t    actualBytes{};
    uint64_t    estimatedBytes{};
};

struct ExportDriverHarness {
    testing::fakes::FakeReplaySession     session;
    StubFrameCapture                      capture;
    std::chrono::steady_clock::time_point clock{};
    uint64_t                              nextClockId{1};
    uint64_t                              nextTickId{1};
    bool                                  clockInstalled{false};
    std::vector<SizeRecord>               sizeRecords;
    ExportCoordinator                     coordinator;
    std::unique_ptr<ReplayExportDriver>   driver;

    explicit ExportDriverHarness(ExportCoordinatorPorts::WriterFactory writerFactory)
    : coordinator(makeCoordinatorPorts(std::move(writerFactory))) {
        session.active         = true;
        session.readyForExport = true;
        ExportKeyframePorts keyframes;
        keyframes.session = &session;
        driver = std::make_unique<ReplayExportDriver>(coordinator, session, makePlatform(), std::move(keyframes));
        driver->setRendererAvailable(true);
    }

    ~ExportDriverHarness() { (void)setExportActivityActive(false); }

    [[nodiscard]] static ExportCoordinatorPorts makeCoordinatorPorts(ExportCoordinatorPorts::WriterFactory factory) {
        ExportCoordinatorPorts ports;
        ports.makeWriter        = std::move(factory);
        ports.isFormatAvailable = [](ExportFormat) { return true; };
        return ports;
    }

    [[nodiscard]] ExportDriverPlatformPort makePlatform() {
        ExportDriverPlatformPort port;
        port.isIdleDetectionGuardInstalled = [] { return true; };
        port.isOfflineRenderClockInstalled = [this] { return clockInstalled; };
        port.hookOfflineRenderClock        = [this](bool enable) {
            clockInstalled = enable;
            return true;
        };
        port.applyExportEcoMode = [](bool) {};
        port.exportEnd          = [] {};
        port.finalizeSidecar    = [] {};
        port.recordExportSize   = [this](std::string const& key, uint64_t actualBytes, uint64_t estimatedBytes) {
            sizeRecords.push_back(SizeRecord{key, actualBytes, estimatedBytes});
        };
        port.takeOfflineReplayTickPacing = [] { return runtime::OfflineReplayTickPacing{}; };
        port.makeRenderBoundary          = [this](ports::IReplaySession& replay) { return makeBoundary(replay); };
        return port;
    }

    [[nodiscard]] std::unique_ptr<OfflineRenderBoundary> makeBoundary(ports::IReplaySession& replay) {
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
            completion.replayTickAfter    = session.appliedTick;
            completion.clientTickExecuted = true;
            return std::optional<runtime::OfflineReplayTickCompletion>{completion};
        };
        port.capture = &capture;
        return std::make_unique<OfflineRenderBoundary>(replay, std::move(port), std::make_unique<StubFrameExecutor>());
    }
};

state::editing::model::EditorStateExt makeSingleClipProject(int outTick = 20) {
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

void writeTextFile(std::filesystem::path const& path, std::string const& content) {
    std::error_code ec;
    if (path.has_parent_path()) std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

visuals::CapturedFrame makeSolidFrame(uint64_t frameIndex, uint32_t width, uint32_t height, uint8_t red) {
    visuals::CapturedFrame frame;
    frame.ticket.frameIndex     = frameIndex;
    frame.ticket.ptsNumerator   = static_cast<int64_t>(frameIndex);
    frame.ticket.ptsDenominator = 1;
    frame.width                 = width;
    frame.height                = height;
    frame.rowPitch              = width * 4;
    frame.pixelFormat           = visuals::FramePixelFormat::Rgba8;
    frame.colorSpace            = visuals::FrameColorSpace::SdrSrgb;
    frame.pixels.assign(static_cast<size_t>(frame.rowPitch) * height, std::byte{0});
    auto const pixelCount = static_cast<size_t>(width) * height;
    for (size_t i = 0; i < pixelCount; ++i) {
        auto* pixel = reinterpret_cast<uint8_t*>(frame.pixels.data()) + i * 4;
        pixel[0]    = red;
        pixel[3]    = 255;
    }
    return frame;
}

void pumpDriverToCompletion(ExportDriverHarness& harness, uint32_t width, uint32_t height) {
    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (harness.driver->isActive() && std::chrono::steady_clock::now() < deadline) {
        bool const supplied = harness.capture.captureStatus.armed && harness.capture.readyFrames.empty();
        if (supplied) {
            auto const ticket = *harness.capture.armedTicket;
            auto       frame =
                makeSolidFrame(ticket.frameIndex, width, height, static_cast<uint8_t>((ticket.frameIndex + 1) * 30));
            frame.ticket = ticket;
            harness.capture.readyFrames.push_back(std::move(frame));
            harness.capture.captureStatus.bufferedFrames = 1;
            harness.capture.captureStatus.armed          = false;
        }
        harness.driver->tick();
        if (!supplied && harness.driver->isActive()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

class PngWriterWithSidecars final : public IFrameWriter {
public:
    bool open(CompiledExportPlan const& plan) override {
        mOutput = plan.outputPath;
        return mWriter.open(plan);
    }
    FrameWriterSubmitResult trySubmit(visuals::CapturedFrame& frame) override { return mWriter.trySubmit(frame); }
    bool                    requestFinish() override { return mWriter.requestFinish(); }
    void                    requestCancel() override { mWriter.requestCancel(); }
    void                    wait() override { mWriter.wait(); }

    FrameWriterStatus status() const override {
        auto const result = mWriter.status();
        // Install the extra files after publication but before the driver measures the sequence.
        if (result.state == FrameWriterState::Completed && !mAddedSidecars) {
            writeTextFile(mOutput / "sidecar.wav", std::string(123, 'W'));
            writeTextFile(mOutput / "frame_000000.png.part", std::string(45, 'P'));
            writeTextFile(mOutput / "nested" / "ignored.png", std::string(77, 'N'));
            mAddedSidecars = true;
        }
        return result;
    }

private:
    PngSequenceWriter     mWriter{4};
    std::filesystem::path mOutput;
    mutable bool          mAddedSidecars{};
};

TEST(PngSequenceWriterTest, DriverRecordsSummedPngSequenceBytesOnly) {
    ScopedStbImageCodec const codec;
    ScopedTempDir const       temp("png_sequence_driver_size");
    ExportDriverHarness       harness([](ExportFormat) -> std::unique_ptr<IFrameWriter> {
        return std::make_unique<PngWriterWithSidecars>();
    });

    ExportSettings settings;
    settings.outputDirectory = temp.path();
    settings.outputName      = "seq_size";
    settings.container       = ExportContainer::PngSequence;
    settings.videoCodec      = ExportVideoCodec::Png;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.format          = ExportFormat::PngSequence;
    settings.frameRate       = {2, 1};
    settings.startTick       = 0;
    settings.endTick         = 20;
    settings.resolutionX     = 16;
    settings.resolutionY     = 16;
    settings.warmupFrames    = 1;
    settings.audio           = false;
    settings.externalAudio   = false;

    ASSERT_TRUE(harness.driver->start(settings, makeSingleClipProject(20)));
    auto const plan = harness.coordinator.plan();
    ASSERT_TRUE(plan.has_value());
    ASSERT_FALSE(std::filesystem::exists(plan->outputPath));

    pumpDriverToCompletion(harness, settings.resolutionX, settings.resolutionY);

    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    ASSERT_GT(plan->frameCount, 1u);
    EXPECT_EQ(std::filesystem::file_size(plan->outputPath / "sidecar.wav"), 123u);
    EXPECT_EQ(std::filesystem::file_size(plan->outputPath / "frame_000000.png.part"), 45u);
    EXPECT_EQ(std::filesystem::file_size(plan->outputPath / "nested" / "ignored.png"), 77u);

    uint64_t expectedPngBytes = 0;
    for (uint64_t index = 0; index < plan->frameCount; ++index) {
        auto const name = std::string("frame_") + (index < 10 ? "00000" : "0000") + std::to_string(index) + ".png";
        auto const file = plan->outputPath / name;
        ASSERT_TRUE(std::filesystem::is_regular_file(file));
        ASSERT_TRUE(hasPngSignature(file));
        expectedPngBytes += std::filesystem::file_size(file);
    }

    ASSERT_EQ(harness.sizeRecords.size(), 1u);
    EXPECT_EQ(harness.sizeRecords[0].key, "png");
    EXPECT_EQ(harness.sizeRecords[0].actualBytes, expectedPngBytes);
    EXPECT_EQ(
        harness.sizeRecords[0].estimatedBytes,
        estimateVideoMidpointBytes(plan->settings, plan->frameCount, "png")
    );
}

TEST(PngSequenceWriterTest, DriverRecordsRegularFileBytesForNonPngExport) {
    ScopedTempDir const temp("gif_driver_size");
    bool const          needsProbeOverride = [] {
        auto const existing = detectedEncoderCapabilities();
        return !existing || !existing->has("gif");
    }();
    struct ProbeReset {
        bool active{};
        ~ProbeReset() {
            if (active) setEncoderDetectionProbes(nullptr, nullptr);
        }
    } const probeReset{needsProbeOverride};
    if (needsProbeOverride) {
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
    }

    static constexpr size_t FakeGifBytes = 4096;
    ExportDriverHarness     harness([](ExportFormat) -> std::unique_ptr<IFrameWriter> {
        return std::make_unique<FileCreatingWriter>(FakeGifBytes);
    });

    ExportSettings settings;
    settings.outputDirectory = temp.path();
    settings.outputName      = "clip_gif";
    settings.container       = ExportContainer::Gif;
    settings.videoCodec      = ExportVideoCodec::Gif;
    settings.encoder         = ExportEncoderBackend::Software;
    settings.frameRate       = {1, 1};
    settings.startTick       = 0;
    settings.endTick         = 0;
    settings.resolutionX     = 16;
    settings.resolutionY     = 16;
    settings.warmupFrames    = 1;
    settings.audio           = false;
    settings.externalAudio   = false;

    ASSERT_TRUE(harness.driver->start(settings, makeSingleClipProject(20)));
    auto const plan = harness.coordinator.plan();
    ASSERT_TRUE(plan.has_value());

    pumpDriverToCompletion(harness, settings.resolutionX, settings.resolutionY);

    EXPECT_FALSE(harness.driver->isActive());
    EXPECT_EQ(harness.coordinator.status().state, ExportState::Completed);
    ASSERT_TRUE(std::filesystem::is_regular_file(plan->outputPath));
    EXPECT_EQ(std::filesystem::file_size(plan->outputPath), FakeGifBytes);

    ASSERT_EQ(harness.sizeRecords.size(), 1u);
    EXPECT_EQ(harness.sizeRecords[0].key, "gif");
    EXPECT_EQ(harness.sizeRecords[0].actualBytes, FakeGifBytes);
    EXPECT_EQ(
        harness.sizeRecords[0].estimatedBytes,
        estimateVideoMidpointBytes(plan->settings, plan->frameCount, "gif")
    );
}

} // namespace
} // namespace playback::exporting
