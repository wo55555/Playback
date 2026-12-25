#include "fakes/FakeGame.h"
#include "playback/audio/ExportAudioWav.h"
#include "playback/core/replay/Replayer.h"
#include "playback/exporting/ExportActivity.h"
#include "playback/exporting/ExportAudioLedger.h"
#include "playback/exporting/ExportPresets.h"
#include "playback/exporting/ExportSession.h"
#include "playback/media/AvSupport.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "playback/utils/PathUtf8.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>
#include <utility>

namespace playback::exporting {
namespace {

// Completion records throughput in the process-wide store. Keep those writes inside this test's directory.
struct ScopedExportStats {
    ExportPresetStore saved;
    explicit ScopedExportStats(std::filesystem::path const& file)
    : saved(withUserExportPresets([&](ExportPresetStore& store) {
          return std::exchange(store, ExportPresetStore(file));
      })) {}
    ~ScopedExportStats() {
        withUserExportPresets([&](ExportPresetStore& store) { store = std::move(saved); });
    }
};

struct PipelineFixture : testing::ReplayTestContext {
    testing::ScopedTempDir                dir;
    ScopedExportStats                     stats{dir.child("stats.json")};
    core::replay::Replayer                replay{ctx};
    ExportSession                         session{ctx, replay};
    ExportSettings                        settings;
    state::editing::model::EditorStateExt project;

    PipelineFixture() {
        game::fake::setSurfaceMetrics(ctx, {16, 16});
        project.totalTicks       = 20;
        settings.outputDirectory = dir.path();
        settings.outputName      = "frames";
        settings.container       = ExportContainer::PngSequence;
        settings.videoCodec      = ExportVideoCodec::Png;
        settings.rangeMode       = ExportRangeMode::SequenceInOut;
        settings.endTick         = 2;
        settings.frameRate       = {20, 1};
        settings.resolutionX     = 16;
        settings.resolutionY     = 16;
        settings.warmupFrames    = 1;
        settings.audio           = false;
        settings.externalAudio   = false;
    }

    void ready(bool paused = false) {
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Pipeline", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int tick = 0; tick < project.totalTicks; ++tick) writer.recordTick();
        auto const path = dir.child("pipeline.playback");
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
        ASSERT_TRUE(replay.setPaused(paused));
        game::fake::clearTrace(ctx);
    }

    void start() {
        ASSERT_TRUE(session.startExport(settings, project)) << session.exportStatus().message;
        EXPECT_TRUE(session.isExportActive());
        EXPECT_TRUE(isExportActivityActive());
        EXPECT_TRUE(game::fake::exportEcoMode(ctx));
        EXPECT_TRUE(replay.isPaused());
    }

    void step() {
        while (game::fake::runNextTask(ctx)) {}
        testing::driveUpdate(replay);
        auto const now   = game::system::steadyNowNs(ctx);
        auto const guard = game::client::sessionState(ctx).guard;
        game::TickSample tick{static_cast<uint64_t>(now / 16'000'000), 0.016, now, guard,
                              game::fake::replayState(ctx).simulation.grantTick};
        if (replay.exportPhase() != core::replay::ReplayExportTimelinePhase::Inactive
            && session.beforeTick(tick, replay.appliedTick())) {
            replay.onTick(tick);
            session.afterTick(tick, replay.appliedTick());
        }
        session.onClientUpdate({now, guard});
    }

    void pump(ExportState expected) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        auto const path     = session.exportStatus().outputPath;
        while (session.isExportActive() && std::chrono::steady_clock::now() < deadline) {
            step();
            auto const status = session.exportStatus();
            EXPECT_EQ(status.outputPath, path);
            if (expected == ExportState::Finalizing && status.state == expected) return;
            std::this_thread::yield();
        }
        auto const status = session.exportStatus();
        ASSERT_EQ(status.state, expected) << status.message;
        EXPECT_FALSE(session.isExportActive());
        EXPECT_FALSE(isExportActivityActive());
        EXPECT_FALSE(game::fake::exportEcoMode(ctx));
        EXPECT_FALSE(game::fake::exportClockOverride(ctx).has_value());
        EXPECT_FALSE(game::fake::replayState(ctx).simulation.gateClientTicks);
        EXPECT_EQ(replay.exportPhase(), core::replay::ReplayExportTimelinePhase::Inactive);
    }

    int calls(std::string const& name) const {
        auto const trace = game::fake::traceSnapshot(ctx);
        return static_cast<int>(std::count(trace.begin(), trace.end(), name));
    }

    void audioChunk(uint32_t rate = 48000, uint16_t channels = 2) {
        game::AudioChunk chunk;
        chunk.format = {rate, channels};
        chunk.interleavedPcm.assign(4800u * channels, 0.25f);
        game::fake::emitAudioChunk(ctx, std::move(chunk));
    }

    void externalAudio() {
        auto const file = dir.child("music.wav");
        audio::exportcap::WavWriter wav;
        ASSERT_TRUE(wav.open(file, 2));
        std::vector<float> samples(9600, 0.125f);
        ASSERT_TRUE(wav.append(samples.data(), samples.size()));
        ASSERT_TRUE(wav.finalize());
        auto& track = project.audioTracks.emplace_back();
        track.id = "music";
        auto& clip = track.clips.emplace_back();
        clip.id = "audio";
        clip.filePath = core::util::pathToUtf8(file);
        settings.externalAudio = true;
    }

    std::filesystem::path videoStage() const {
        for (auto const& entry : std::filesystem::directory_iterator(dir.path())) {
            if (entry.is_directory() && entry.path().filename().string().starts_with(".playback_video_stage_"))
                return entry.path();
        }
        return {};
    }
};

TEST(ExportPipelineTest, StartupFailuresLeaveReplayAndOutputUntouched) {
    for (bool audioFailure : {false, true}) {
        PipelineFixture f;
        f.ready();
        f.settings.audio = audioFailure;
        f.settings.hideHud = true;
        game::fake::failNextCall(f.ctx, audioFailure ? "startCapture" : "beginOfflineRender",
                                 game::ErrorCode::Failed, "device lost");
        EXPECT_FALSE(f.session.startExport(f.settings, f.project));
        f.pump(ExportState::Faulted);
        EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureUnavailable);
        if (audioFailure) EXPECT_EQ(f.session.exportStatus().message, "device lost");
        EXPECT_EQ(f.calls("beginOfflineRender"), audioFailure ? 0 : 1);
        EXPECT_FALSE(f.replay.isPaused());
        EXPECT_FALSE(game::fake::forceHideHud(f.ctx));
        EXPECT_FALSE(std::filesystem::exists(f.dir.child("frames")));
        EXPECT_FALSE(std::filesystem::exists(f.dir.child("frames.audio.wav")));
    }
}

TEST(ExportPipelineTest, WriterOpenFailureDoesNotBindRenderer) {
    PipelineFixture f;
    f.ready();
    f.settings.outputDirectory = f.dir.child("file");
    std::ofstream(f.settings.outputDirectory) << "foreign";
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Faulted);
    EXPECT_EQ(f.calls("beginOfflineRender"), 0);
    EXPECT_FALSE(f.replay.isPaused());
    EXPECT_EQ(std::filesystem::file_size(f.settings.outputDirectory), 7u);
}

TEST(ExportPipelineTest, ResetAndDestructionReleaseActiveBindingOnce) {
    for (bool reset : {false, true}) {
        PipelineFixture f;
        f.ready();
        {
            ExportSession active(f.ctx, f.replay);
            ASSERT_TRUE(active.startExport(f.settings, f.project));
            if (reset) {
                active.resetExport();
                active.resetExport();
                EXPECT_EQ(active.exportStatus().state, ExportState::Idle);
            }
        }
        EXPECT_EQ(f.calls("endOfflineRender"), 1);
        EXPECT_FALSE(game::fake::exportEcoMode(f.ctx));
        EXPECT_FALSE(isExportActivityActive());
        EXPECT_FALSE(f.replay.isPaused());
    }
}

TEST(ExportPipelineTest, CancelDrainsAudioOnceAndPreservesPausedReplay) {
    PipelineFixture f;
    f.ready(true);
    f.settings.audio = true;
    f.start();
    f.audioChunk();
    f.session.cancelExport();
    f.session.cancelExport();
    f.pump(ExportState::Cancelled);
    f.session.resetExport();
    EXPECT_EQ(f.calls("startCapture"), 1);
    EXPECT_EQ(f.calls("stopCapture"), 1);
    EXPECT_EQ(f.calls("drainReceipts"), 1);
    EXPECT_EQ(f.calls("endOfflineRender"), 1);
    EXPECT_FALSE(game::fake::completeNextAudioReceipt(f.ctx));
    EXPECT_TRUE(f.replay.isPaused());
    EXPECT_FALSE(std::filesystem::exists(f.dir.child("frames.audio.wav")));
}

TEST(ExportPipelineTest, SilentSequenceReportsProgressAndRestoresPlayingReplay) {
    PipelineFixture f;
    f.ready();
    f.start();
    ASSERT_EQ(f.session.exportStatus().totalFrames, 2u);
    for (int i = 0; i < 128 && f.session.exportStatus().submittedFrames == 0; ++i) f.step();
    EXPECT_EQ(f.session.exportStatus().submittedFrames, 1u);
    f.pump(ExportState::Finalizing);
    EXPECT_FALSE(f.replay.isPaused());
    f.pump(ExportState::Completed);
    auto const status = f.session.exportStatus();
    EXPECT_EQ(status.submittedFrames, 2u);
    EXPECT_EQ(status.writtenFrames, 2u);
    EXPECT_GT(status.outputBytes, 0u);
    EXPECT_TRUE(std::filesystem::is_regular_file(status.outputPath / "frame_000000.png"));
    EXPECT_TRUE(std::filesystem::is_regular_file(status.outputPath / "frame_000001.png"));
    EXPECT_EQ(f.calls("startCapture"), 0);
    EXPECT_EQ(f.calls("endOfflineRender"), 1);
    EXPECT_FALSE(std::filesystem::exists(f.dir.child("frames.audio.wav")));
    EXPECT_GT(userExportStats().pixelsPerSecond.value_or(0), 0.0);
}

TEST(ExportPipelineTest, InvalidAudioCannotBeHiddenByAnExternalMix) {
    enum class Failure { Empty, Rejected, Rate, Channels };
    for (auto failure : {Failure::Empty, Failure::Rejected, Failure::Rate, Failure::Channels}) {
        PipelineFixture f;
        f.ready();
        f.externalAudio();
        f.settings.audio = true;
        f.start();
        if (failure == Failure::Rate) f.audioChunk(8000);
        if (failure == Failure::Channels) f.audioChunk(48000, 9);
        if (failure == Failure::Rejected) {
            f.audioChunk();
            ASSERT_TRUE(game::fake::completeNextAudioReceipt(f.ctx, game::TaskOutcome::Rejected));
        }
        f.pump(ExportState::Faulted);
        EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureUnavailable);
        EXPECT_EQ(f.session.exportStatus().message, "Game audio capture failed or produced no audio");
        EXPECT_FALSE(f.replay.isPaused());
        EXPECT_FALSE(std::filesystem::exists(f.dir.child("frames.audio.wav")));
    }
}

TEST(ExportPipelineTest, Resamples44100StereoAcrossChunksTo48000Wav) {
    PipelineFixture f;
    f.ready();
    f.settings.audio       = true;
    f.settings.audioStereo = true;
    f.start();
    auto emit = [&](size_t frames, float value) {
        game::AudioChunk chunk;
        chunk.format = {44100, 2};
        for (size_t i = 0; i < frames; ++i) {
            chunk.interleavedPcm.push_back(value);
            chunk.interleavedPcm.push_back(-value);
        }
        game::fake::emitAudioChunk(f.ctx, std::move(chunk));
    };
    emit(1000, 0.0f);
    emit(1205, 0.5f);
    f.pump(ExportState::Completed);

    std::ifstream wav(f.dir.child("frames.audio.wav"), std::ios::binary);
    uint16_t channels{};
    uint32_t rate{};
    wav.seekg(22);
    ASSERT_TRUE(wav.read(reinterpret_cast<char*>(&channels), sizeof(channels)));
    ASSERT_TRUE(wav.read(reinterpret_cast<char*>(&rate), sizeof(rate)));
    ASSERT_EQ(channels, 2u);
    ASSERT_EQ(rate, 48000u);
    // Output frame 1088 lands at input frame 999.6, straddling the two chunks.
    float samples[4]{};
    wav.seekg(44 + 1088 * 2 * sizeof(float));
    ASSERT_TRUE(wav.read(reinterpret_cast<char*>(samples), sizeof(samples)));
    EXPECT_NEAR(samples[0], 0.3f, 1e-6f);
    EXPECT_NEAR(samples[1], -0.3f, 1e-6f);
    EXPECT_EQ(samples[2], 0.5f);
    EXPECT_EQ(samples[3], -0.5f);
}

TEST(ExportPipelineTest, SidecarMatchesLedgerAfterCaptureOrMixAndSurvivesReset) {
    for (bool gameAudio : {false, true}) {
        for (bool external : {false, true}) {
            if (!gameAudio && !external) continue;
            PipelineFixture f;
            f.ready();
            if (external) f.externalAudio();
            f.settings.audio = gameAudio;
            f.settings.audioStereo = external;
            f.start();
            if (gameAudio) f.audioChunk();
            auto const wav = f.dir.child(gameAudio ? "frames.audio.wav" : "frames.wav");
            f.pump(ExportState::Finalizing);
            EXPECT_FALSE(std::filesystem::exists(wav));
            f.pump(ExportState::Completed);
            EXPECT_EQ(f.calls("startCapture"), gameAudio ? 1 : 0);
            core::exporting::ExportAudioLedger ledger;
            ledger.reset(20, 1, f.settings.audioStereo);
            auto const frames = ledger.idealSamples(2);
            f.session.resetExport();
            ASSERT_TRUE(std::filesystem::is_regular_file(wav));
            EXPECT_EQ(std::filesystem::file_size(wav), 44u + frames * (external ? 2u : 1u) * sizeof(float));
        }
    }
}

TEST(ExportPipelineTest, SidecarCollisionPreservesForeignFile) {
    PipelineFixture f;
    f.ready();
    f.settings.audio = true;
    f.start();
    f.audioChunk();
    auto const wav = f.dir.child("frames.audio.wav");
    std::ofstream(wav) << "foreign";
    f.pump(ExportState::Faulted);
    EXPECT_EQ(f.session.exportStatus().error, ExportError::WriteFailed);
    f.session.resetExport();
    std::string contents;
    std::ifstream(wav) >> contents;
    EXPECT_EQ(contents, "foreign");
}

TEST(ExportPipelineTest, InvalidFinalizedWavFailsBeforeMix) {
    PipelineFixture f;
    f.ready();
    f.settings.audio = true;
    f.externalAudio();
    f.start();
    f.audioChunk();
    f.pump(ExportState::Finalizing);
    std::filesystem::path scratch;
    for (auto const& entry : std::filesystem::directory_iterator(f.dir.path())) {
        if (entry.path().filename().string().ends_with(".audio.wav")) scratch = entry.path();
    }
    ASSERT_FALSE(scratch.empty());
    std::ofstream(scratch, std::ios::binary) << "not a WAV";
    f.pump(ExportState::Faulted);
    EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureUnavailable);
    EXPECT_TRUE(f.session.exportStatus().message.starts_with("Invalid game audio WAV:"));
    EXPECT_FALSE(std::filesystem::exists(scratch));
}

TEST(ExportPipelineTest, VideoCancellationPreservesForeignStageOccupants) {
    if (!media::hasAvEncoder("libx264")) SKIP_TEST() << "Software H.264 unavailable";
    PipelineFixture f;
    f.ready();
    f.settings.container = ExportContainer::Mp4;
    f.settings.videoCodec = ExportVideoCodec::H264;
    f.settings.audio = true;
    f.start();
    auto const stage = f.videoStage();
    ASSERT_FALSE(stage.empty());
    auto const part = stage / "video.part.foreign.mp4";
    std::ofstream(part) << "unrelated";
    f.session.cancelExport();
    f.pump(ExportState::Cancelled);
    EXPECT_EQ(std::filesystem::file_size(part), 9u);
    EXPECT_FALSE(std::filesystem::exists(f.session.exportStatus().outputPath));
}

TEST(ExportPipelineTest, MuxPublishesOnlyAfterFinalizationAndNeverReplacesForeignVideo) {
    if (!media::hasAvEncoder("libx264") || !media::hasAvEncoder("aac")) SKIP_TEST() << "H.264 or AAC unavailable";
    for (bool collision : {false, true}) {
        PipelineFixture f;
        f.ready();
        f.settings.container = ExportContainer::Mp4;
        f.settings.videoCodec = ExportVideoCodec::H264;
        f.settings.audio = true;
        f.start();
        f.audioChunk();
        auto const stage = f.videoStage();
        ASSERT_FALSE(stage.empty());
        auto const output = f.dir.child("frames.mp4");
        EXPECT_EQ(f.session.exportStatus().outputPath, output);
        f.pump(ExportState::Finalizing);
        EXPECT_FALSE(std::filesystem::exists(output));
        if (collision) std::ofstream(output) << "foreign";
        f.pump(collision ? ExportState::Faulted : ExportState::Completed);
        EXPECT_FALSE(std::filesystem::exists(stage));
        if (collision) {
            EXPECT_EQ(f.session.exportStatus().error, ExportError::WriteFailed);
            std::string contents;
            std::ifstream(output) >> contents;
            EXPECT_EQ(contents, "foreign");
        } else {
            EXPECT_GT(f.session.exportStatus().outputBytes, 0u);
            EXPECT_EQ(std::filesystem::file_size(output), f.session.exportStatus().outputBytes);
        }
    }
}

} // namespace
} // namespace playback::exporting
