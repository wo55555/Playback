#include "fakes/FakeGame.h"
#include "playback/exporting/EncoderCatalog.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportEstimate.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSession.h"
#include "playback/exporting/ExportTypes.h"
#include "playback/exporting/PngSequenceWriter.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/visuals/FrameCaptureTypes.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::exporting {
namespace {

using testing::ScopedTempDir;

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
    ScopedTempDir const temp("png_sequence_write");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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
    ScopedTempDir const temp("png_sequence_cancel");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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

TEST(PngSequenceWriterTest, FailedWriteRemovesOwnedFrameButPreservesForeignStageFile) {
    ScopedTempDir const temp("png_partial_write");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(1);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    auto const entry = std::filesystem::directory_iterator(output.parent_path());
    ASSERT_NE(entry, std::filesystem::directory_iterator{});
    auto const partial = entry->path() / "frame_000000.png";
    ASSERT_FALSE(std::filesystem::exists(partial));
    auto const foreign = entry->path() / "frame_000001.png";
    std::ofstream(foreign, std::ios::binary) << 'x';
    ASSERT_TRUE(readAllBytes(foreign) == std::vector<uint8_t>{'x'});

    ASSERT_TRUE(writeFirstFrame(writer, output));
    ASSERT_TRUE(hasPngSignature(partial));
    auto frame = makeTinyFrame(1, 10);
    ASSERT_EQ(writer.trySubmit(frame), FrameWriterSubmitResult::Accepted);
    (void)writer.requestFinish(); // The worker may already have reported the failure.
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Faulted);
    EXPECT_EQ(writer.status().error, ExportError::WriteFailed);
    EXPECT_EQ(writer.status().writtenFrames, 1u);
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_FALSE(std::filesystem::exists(partial));
    expectOnlyEntry(foreign);
    EXPECT_TRUE(readAllBytes(foreign) == std::vector<uint8_t>{'x'});
}

TEST(PngSequenceWriterTest, RefusesToClaimAnExistingStageFrame) {
    ScopedTempDir const temp("png_stage_collision");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(1);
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
    ScopedTempDir const temp("png_cancel_new");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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
    ScopedTempDir const temp("png_cancel_existing");
    auto const          occupied = temp.child("occupied");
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
    ScopedTempDir const temp("png_cancel_replaced");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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
    ScopedTempDir const temp("png_cancel_output_file");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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
    ScopedTempDir const temp("png_cancel_empty");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
    ASSERT_TRUE(writer.open(makePngPlan(output)));
    ASSERT_FALSE(std::filesystem::exists(output));
    writer.requestCancel();
    writer.wait();
    EXPECT_EQ(writer.status().state, FrameWriterState::Cancelled);
    EXPECT_TRUE(std::filesystem::is_empty(temp.path()));
}

TEST(PngSequenceWriterTest, FinishPreservesLateOutputFileAndCleansStaging) {
    ScopedTempDir const temp("png_finish_output_file");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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
    ScopedTempDir const temp("png_sequence_finish");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(1);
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
    ScopedTempDir const temp("png_sequence_order");
    auto const          output = temp.child("frames");
    PngSequenceWriter   writer(4);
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

struct ExportFixture : testing::ReplayTestContext {
    ExportPresetStore      saved;
    core::replay::Replayer replay{ctx};
    ExportSession          session{ctx, replay};

    explicit ExportFixture(std::filesystem::path const& root)
    : saved(withUserExportPresets([&](ExportPresetStore& store) {
          return std::exchange(store, ExportPresetStore(root / "stats.json"));
      })) {}
    ~ExportFixture() {
        (void)session.shutdown();
        withUserExportPresets([&](ExportPresetStore& store) { store = std::move(saved); });
    }
    void start(ExportSettings const& settings, state::editing::model::EditorStateExt const& project) {
        game::fake::setSurfaceMetrics(ctx, {settings.resolutionX, settings.resolutionY});
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Size", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int i = 0; i < project.totalTicks; ++i) writer.recordTick();
        auto const  path = settings.outputDirectory / "size.playback";
        std::string error;
        ASSERT_TRUE(writer.finishAndSave(path, &error)) << error;
        ASSERT_TRUE(replay.start(path));
        testing::makeReadyReplayWorld(replay);
        while (game::fake::runNextTask(ctx)) {}
        for (int i = 0; i < 16 && !replay.isReadyForExport(); ++i) {
            testing::driveTick(replay);
            testing::driveUpdate(replay);
            while (game::fake::runNextTask(ctx)) {}
        }
        ASSERT_TRUE(replay.isReadyForExport());
        ASSERT_TRUE(session.startExport(settings, project)) << session.exportStatus().message;
    }
    void finish() {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (session.isExportActive() && std::chrono::steady_clock::now() < deadline) {
            while (game::fake::runNextTask(ctx)) {}
            testing::driveUpdate(replay);
            auto const       now   = game::system::steadyNowNs(ctx);
            auto const       guard = game::client::sessionState(ctx).guard;
            game::TickSample tick{
                static_cast<uint64_t>(now / 16'000'000),
                0.016,
                now,
                guard,
                game::fake::replayState(ctx).simulation.grantTick
            };
            if (replay.exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive
                && session.beforeTick(tick, replay.appliedTick())) {
                replay.onTick(tick);
                session.afterTick(tick, replay.appliedTick());
            }
            session.onClientUpdate({now, guard});
            std::this_thread::yield();
        }
        EXPECT_FALSE(session.isExportActive());
        ASSERT_EQ(session.exportStatus().state, ExportState::Completed) << session.exportStatus().message;
    }
    void checkSize(ExportSettings const& settings, std::string const& key, uint64_t bytes) {
        auto const status = session.exportStatus();
        EXPECT_EQ(status.outputBytes, bytes);
        EXPECT_EQ(status.writtenFrames, status.totalFrames);
        auto const stats = userExportStats();
        ASSERT_EQ(stats.sizeCorrection.size(), 1u);
        ASSERT_TRUE(stats.sizeCorrection.contains(key));
        auto const estimated = estimateVideoMidpointBytes(settings, status.totalFrames, key);
        ASSERT_GT(estimated, 0u);
        EXPECT_DOUBLE_EQ(
            stats.sizeCorrection.at(key),
            blendSizeCorrection(std::nullopt, static_cast<double>(bytes) / estimated)
        );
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

TEST(PngSequenceWriterTest, DriverRecordsSummedPngSequenceBytesOnly) {
    ScopedTempDir const temp("png_sequence_driver_size");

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

    ExportFixture harness(temp.path());
    harness.start(settings, makeSingleClipProject());
    auto const output = harness.session.exportStatus().outputPath;
    ASSERT_FALSE(std::filesystem::exists(output));
    // The writer publishes the entire stage directory atomically.
    for (auto const& entry : std::filesystem::directory_iterator(temp.path())) {
        if (!entry.path().filename().string().starts_with(".playback_png_stage_")) continue;
        writeTextFile(entry.path() / "sidecar.wav", std::string(123, 'W'));
        writeTextFile(entry.path() / "frame_000000.png.part", std::string(45, 'P'));
        writeTextFile(entry.path() / "nested" / "ignored.png", std::string(77, 'N'));
    }
    harness.finish();
    auto const frames = harness.session.exportStatus().totalFrames;
    ASSERT_GT(frames, 1u);
    EXPECT_EQ(std::filesystem::file_size(output / "sidecar.wav"), 123u);
    EXPECT_EQ(std::filesystem::file_size(output / "frame_000000.png.part"), 45u);
    EXPECT_EQ(std::filesystem::file_size(output / "nested" / "ignored.png"), 77u);

    uint64_t expectedPngBytes = 0;
    for (uint64_t index = 0; index < frames; ++index) {
        auto const name = std::string("frame_") + (index < 10 ? "00000" : "0000") + std::to_string(index) + ".png";
        auto const file = output / name;
        ASSERT_TRUE(std::filesystem::is_regular_file(file));
        ASSERT_TRUE(hasPngSignature(file));
        expectedPngBytes += std::filesystem::file_size(file);
    }

    harness.checkSize(settings, "png", expectedPngBytes);
}

TEST(PngSequenceWriterTest, DriverRecordsRegularFileBytesForNonPngExport) {
    ScopedTempDir const temp("gif_driver_size");
    bool const          needsProbeOverride = [] {
        auto const existing = detectedEncoderCapabilities();
        return !existing || !existing->has("gif") || !existing->has("libx264");
    }();
    struct ProbeReset {
        bool active{};
        ~ProbeReset() {
            if (active) setEncoderDetectionProbes(nullptr, nullptr);
        }
    } const probeReset{needsProbeOverride};
    if (needsProbeOverride) {
        // The shared video-writer availability check probes H.264 before resolving the GIF encoder.
        auto const fallback = []() -> EncoderCapabilities {
            EncoderCapabilities caps;
            caps.encoders.insert("gif");
            caps.encoders.insert("libx264");
            return caps;
        };
        setEncoderDetectionProbes(nullptr, fallback);
    }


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

    ExportFixture harness(temp.path());
    harness.start(settings, makeSingleClipProject());
    harness.finish();
    auto const output = harness.session.exportStatus().outputPath;
    ASSERT_TRUE(std::filesystem::is_regular_file(output));
    auto const bytes = std::filesystem::file_size(output);
    ASSERT_GT(bytes, 0u);
    harness.checkSize(settings, "gif", bytes);
}

} // namespace
} // namespace playback::exporting
