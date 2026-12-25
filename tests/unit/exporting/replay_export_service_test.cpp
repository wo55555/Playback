#include "fakes/FakeGame.h"
#include "playback/core/replay/Replayer.h"
#include "playback/exporting/EncoderDetection.h"
#include "playback/exporting/ExportSession.h"
#include "playback/state/editing/models/EditorStateExt.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <chrono>
#include <thread>

namespace playback::exporting {
namespace {

struct SessionFixture : testing::ReplayTestContext {
    testing::ScopedTempDir                dir;
    core::replay::Replayer                replay{ctx};
    ExportSession                         session{ctx, replay};
    ExportSettings                        settings;
    state::editing::model::EditorStateExt project;

    SessionFixture() {
        game::fake::setSurfaceMetrics(ctx, {16, 16});
        project.totalTicks       = 40;
        settings.outputDirectory = dir.path();
        settings.container       = ExportContainer::PngSequence;
        settings.videoCodec      = ExportVideoCodec::Png;
        settings.rangeMode       = ExportRangeMode::SequenceInOut;
        settings.endTick         = 40;
        settings.frameRate       = {1, 1};
        settings.audio           = false;
        settings.externalAudio   = false;
    }

    void launch() {
        auto const path = dir.child("session.playback");
        core::format::PlaybackArchiveWriter writer;
        writer.begin({"Session", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
        for (int i = 0; i < project.totalTicks; ++i) writer.recordTick();
        std::string error;
        ASSERT_TRUE(writer.finishAndSave(path, &error)) << error;
        ASSERT_TRUE(replay.start(path));
    }

    void finishLoading() {
        testing::makeReadyReplayWorld(replay);
        while (game::fake::runNextTask(ctx)) {}
        for (int i = 0; i < 16 && !replay.isReadyForExport(); ++i) {
            testing::driveTick(replay);
            testing::driveUpdate(replay);
            while (game::fake::runNextTask(ctx)) {}
        }
    }

    void update() {
        while (game::fake::runNextTask(ctx)) {}
        testing::driveUpdate(replay);
        session.onClientUpdate({game::system::steadyNowNs(ctx), game::client::sessionState(ctx).guard});
    }

    void awaitStop() {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (session.isExportActive() && std::chrono::steady_clock::now() < deadline) {
            update();
            std::this_thread::yield();
        }
        ASSERT_FALSE(session.isExportActive());
    }
};

TEST(ExportSessionTest, VideoAvailabilityRequiresClockCaptureAndOfflineRenderingWithoutStartingWork) {
    SessionFixture f;
    auto const all = game::client::capabilities(f.ctx);
    for (auto member : {&game::CapabilitySnapshot::exportClock, &game::CapabilitySnapshot::frameCapture,
                        &game::CapabilitySnapshot::offlineRender}) {
        auto caps = all;
        (caps.*member).available = false;
        game::fake::setCapabilities(f.ctx, caps);
        EXPECT_FALSE(f.session.isVideoExportAvailable());
        EXPECT_FALSE(f.session.isExportAvailable());
        EXPECT_FALSE(f.session.startExport(f.settings, f.project));
        EXPECT_EQ(f.session.exportStatus().state, ExportState::Faulted);
        EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureUnavailable);
        EXPECT_FALSE(f.session.pauseExport());
        EXPECT_FALSE(f.session.resumeExport());
        f.session.resetExport();
        game::fake::setCapabilities(f.ctx, all);
        EXPECT_TRUE(f.session.isVideoExportAvailable());
        EXPECT_TRUE(f.session.isExportAvailable());
        EXPECT_FALSE(game::fake::exportEcoMode(f.ctx));
        EXPECT_TRUE(game::fake::actions(f.ctx).renders.empty());
        EXPECT_TRUE(std::filesystem::is_empty(f.dir.path()));
    }
    ASSERT_TRUE(game::isOk(f.session.shutdown()));
    EXPECT_FALSE(f.session.isVideoExportAvailable());
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
}

TEST(ExportSessionTest, MissingVideoEncoderLeavesPngAvailable) {
    SessionFixture f;
    struct NoEncoders {
        NoEncoders() {
            setEncoderDetectionProbes([]() -> std::optional<EncoderCapabilities> { return EncoderCapabilities{}; },
                                      [] { return EncoderCapabilities{}; });
        }
        ~NoEncoders() { setEncoderDetectionProbes(nullptr, nullptr); }
    } const probe;
    EXPECT_TRUE(f.session.isExportFormatAvailable(ExportFormat::PngSequence));
    EXPECT_FALSE(f.session.isExportFormatAvailable(ExportFormat::Mp4Video));
    f.settings.container  = ExportContainer::Mp4;
    f.settings.videoCodec = ExportVideoCodec::H264;
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().error, ExportError::WriterUnavailable);
}

TEST(ExportSessionTest, ActiveReplayMustFinishLoadingBeforeStart) {
    SessionFixture f;
    EXPECT_TRUE(f.session.isVideoExportAvailable());
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().error, ExportError::ReplayUnavailable);
    f.session.resetExport();
    f.launch();
    ASSERT_TRUE(f.replay.isActive());
    ASSERT_FALSE(f.replay.isReadyForExport());
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().error, ExportError::ReplayUnavailable);
    EXPECT_FALSE(f.session.isExportActive());
    f.session.resetExport();
    f.finishLoading();
    ASSERT_TRUE(f.replay.isReadyForExport());
    ASSERT_TRUE(f.session.startExport(f.settings, f.project));
    EXPECT_TRUE(f.session.isExportActive());
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Running);
    EXPECT_EQ(f.session.exportStatus().totalFrames, 2u);
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    ASSERT_TRUE(f.session.pauseExport());
    EXPECT_FALSE(f.session.pauseExport());
    for (int i = 0; i < 3; ++i) f.update();
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Paused);
    EXPECT_EQ(f.session.exportStatus().submittedFrames, 0u);
    EXPECT_TRUE(game::fake::actions(f.ctx).renders.empty());
    ASSERT_TRUE(f.session.resumeExport());
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Running);
    f.session.cancelExport();
    f.awaitStop();
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Cancelled);
    f.session.resetExport();
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Idle);
    EXPECT_EQ(f.session.exportStatus().error, ExportError::None);
}

TEST(ExportSessionTest, MissingAudioBlocksRealtimeCaptureButAllowsFixedTimelapse) {
    SessionFixture f;
    f.launch();
    f.finishLoading();
    ASSERT_TRUE(f.replay.isReadyForExport());
    auto caps = game::client::capabilities(f.ctx);
    caps.fmodCapture.available = false;
    game::fake::setCapabilities(f.ctx, caps);
    EXPECT_FALSE(f.session.isGameAudioCaptureAvailable());
    EXPECT_TRUE(f.session.isVideoExportAvailable());
    f.settings.audio = true;
    EXPECT_FALSE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureUnavailable);
    EXPECT_FALSE(f.session.exportStatus().message.empty());
    EXPECT_FALSE(f.session.isExportActive());
    f.session.resetExport();
    f.settings.timelapse = true;
    ASSERT_TRUE(f.session.startExport(f.settings, f.project));
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Running);
    f.session.failExport(ExportError::CaptureFailed, "renderer lost");
    f.awaitStop();
    EXPECT_EQ(f.session.exportStatus().state, ExportState::Faulted);
    EXPECT_EQ(f.session.exportStatus().error, ExportError::CaptureFailed);
    EXPECT_EQ(f.session.exportStatus().message, "renderer lost");
}

} // namespace
} // namespace playback::exporting
