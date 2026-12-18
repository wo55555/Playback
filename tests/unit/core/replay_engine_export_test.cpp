#include "playback/core/format/ByteBuffer.h"
#include "playback/io/ZipArchive.h"
#include "testing/scoped_temp_dir.h"
#include "testing/replay_tick_driver.h"
#include "playback/core/replay/Replayer.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

#include "fakes/FakeGame.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/state/editing/models/CameraKeyframe.h"
#include "testing/playback_archive_writer.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::PlaybackArchiveWriteOptions;
using playback::core::format::PlaybackArchiveWriter;
using playback::core::format::PlaybackSnapshotContext;
namespace PacketIds = playback::core::protocol::PacketIds;
using playback::state::editing::model::CameraKeyframeMode;

namespace fake = game::fake;
using testing::driveTick;
using testing::driveUpdate;

[[nodiscard]] bool writeExportArchive(
    std::filesystem::path const& path,
    int                          ticksPerChunk,
    std::string*                 error,
    bool packetPerTick = false, bool dimensionChange = false
) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "ExportTimeline",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = ticksPerChunk,
        },
        PlaybackSnapshotContext{}
    );
    if (!packetPerTick) writer.recordPacket(PacketIds::SetTime, "tick-marker");
    for (int i = 0; i < 8; ++i) {
        if (dimensionChange && i == 1) {
            format::ByteBuffer change;
            change.writeVarInt(1);
            for(float v : {0.f,70.f,0.f}) change.writeFloat(v);
            change.writeBool(false);
            writer.recordPacket(PacketIds::ChangeDimension, std::move(change.mBuffer));
        }
        if (packetPerTick) writer.recordPacket(PacketIds::UpdateBlock, "tick-marker");
        writer.recordTick();
    }
    return writer.finishAndSave(path, error);
}

struct ExportSession {
    testing::ScopedTempDir dir;
    testing::ReplayTestContext env;
    game::Context& ctx{env.ctx};
    Replayer engine{ctx};
    std::string error;
    std::filesystem::path path{dir.child("export_timeline.playback")};

    void serverObserver(bool enabled) {
        auto caps = game::client::capabilities(ctx);
        caps.serverObserverFeet.available = enabled;
        fake::setCapabilities(ctx, caps);
    }

    bool open(std::filesystem::path const& archive) {
        serverObserver(false);
        if (!engine.start(archive)) return false;
        testing::makeReadyReplayWorld(engine);
        for (int i=0; i<8 && !engine.isReadyForExport(); ++i) driveTick(engine);
        return engine.isReadyForExport();
    }

    auto calls(std::string_view name) const { return std::ranges::count(fake::traceSnapshot(ctx), name); }

    void landSeek() {
        for (int i = 0; i < 32 && !engine.isReadyForExport(); ++i) {
            driveUpdate(engine);
            driveTick(engine);
        }
        driveUpdate(engine);
        ASSERT_FALSE(engine.isSeekPending());
        ASSERT_TRUE(engine.isReadyForExport());
    }

    void beginDimensionChange() {
        ASSERT_TRUE(engine.beginExportCutSeek(2, true));
        for (int i=0; i<16 && !engine.isDimensionTransitionPending(); ++i) {
            driveTick(engine);
            driveUpdate(engine);
        }
        ASSERT_TRUE(engine.isDimensionTransitionPending());
    }

    void completeDimensionChange() {
        auto state = game::client::sessionState(ctx);
        state.guard.dimensionId = 1;
        fake::setSessionState(ctx, state);
        fake::setDimensionChangeStatus(ctx, {game::NativeProgress::Ready, state.guard.sessionId, 1, false, {}});
        engine.onSessionChanged(state);
        driveUpdate(engine);
        driveUpdate(engine);
        ASSERT_FALSE(engine.isDimensionTransitionPending());
        landSeek();
    }

    [[nodiscard]] bool start(int ticksPerChunk = 20, bool packetPerTick = false, bool dimensionChange = false) {
        return writeExportArchive(path, ticksPerChunk, &error, packetPerTick, dimensionChange) && open(path);
    }
};

TEST(ReplayerExportTest, BeginPausesAndQueuesForcedSeek) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    ASSERT_TRUE(session.engine.setPaused(false));
    EXPECT_FALSE(session.engine.isPaused());
    ASSERT_TRUE(session.engine.beginExportTimeline(3));
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_TRUE(fake::replayState(session.ctx).simulation.exportTimeline);
    // The seek is only queued. The playhead stays on the start tick until a client tick consumes it.
    EXPECT_EQ(session.engine.getCurrentTick(), 0);
    EXPECT_EQ(session.engine.appliedTick(), 0);

    session.landSeek();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.appliedTick(), 3);

    // A second begin is rejected while the first timeline is still active, and does not notify again.
    EXPECT_FALSE(session.engine.beginExportTimeline(1));
    EXPECT_TRUE(fake::replayState(session.ctx).simulation.exportTimeline);
}

TEST(ReplayerExportTest, PrepareWaitsUntilClientTickConsumesSeek) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(3));

    EXPECT_EQ(session.engine.prepareExportTick(3), ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.appliedTick(), 0);

    driveUpdate(session.engine);
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.appliedTick(), 0);
    session.landSeek();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.appliedTick(), 3);
    EXPECT_GT(session.calls("clearParticles"), 1u);
    EXPECT_EQ(session.engine.prepareExportTick(3), ReplayExportTickState::Ready);
}

TEST(ReplayerExportTest, RejectsMismatchedTickWhileInitializing) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(3));

    EXPECT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Invalid);
    EXPECT_EQ(session.engine.prepareExportTick(4), ReplayExportTickState::Invalid);
    EXPECT_TRUE(session.engine.isSeekPending());
}

TEST(ReplayerExportTest, FinishInitializationEntersContinuous) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(2));
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());

    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
}

TEST(ReplayerExportTest, ContinuousPrepareAdvancesExactlyOneTick) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    auto& engine = session.engine;
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Waiting);
    driveUpdate(engine);
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Waiting);
    EXPECT_EQ(engine.appliedTick(), 1);
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 2);
    driveUpdate(engine);
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Ready);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Ready);

    EXPECT_EQ(engine.prepareExportTick(4), ReplayExportTickState::Waiting);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 3);
    engine.requestSeek(3);
    EXPECT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.prepareExportTick(4), ReplayExportTickState::Failed);
}

TEST(ReplayerExportTest, ClientTickDoesNotAdvanceByWallTimeDuringExport) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const tickBefore = session.engine.getCurrentTick();
    session.engine.onClientUpdate({5000000000LL,game::client::sessionState(session.ctx).guard});
    session.engine.onTick({100,5.0,5000000000LL,game::client::sessionState(session.ctx).guard,{}});
    EXPECT_EQ(session.engine.getCurrentTick(), tickBefore);
    EXPECT_TRUE(session.engine.isPaused());
}

TEST(ReplayerExportTest, CutSeekReinitializesWithSnapshotFlag) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    auto const snapshotsBefore = session.calls("clearParticles");

    ASSERT_TRUE(session.engine.beginExportCutSeek(4, true));
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(4), ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.prepareExportTick(1), ReplayExportTickState::Invalid);

    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 4);
    EXPECT_GT(session.calls("clearParticles"), snapshotsBefore);
    EXPECT_EQ(session.engine.prepareExportTick(4), ReplayExportTickState::Ready);

    // A cut that does not force a snapshot still lands, without another timeline notification.
    ASSERT_TRUE(session.engine.beginExportCutSeek(2, false));
    EXPECT_TRUE(fake::replayState(session.ctx).simulation.exportTimeline);
    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 2);
}

TEST(ReplayerExportTest, FailedSeekLatchesFailedUntilTimelineEnds) {
    ExportSession session;
    // The cut must read a different chunk from the one already loaded.
    ASSERT_TRUE(session.start(4)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    ASSERT_TRUE(playback::io::hasEntry(session.path, "chunk_1.bin"));
    ASSERT_TRUE(playback::io::replaceEntry(session.path, "chunk_1.bin", "not-a-chunk", session.error));

    ASSERT_TRUE(session.engine.beginExportCutSeek(5, true));
    driveTick(session.engine);
    // The reload reads the corrupt chunk and fails, so the export seek stays pending and the playhead stays at 1.
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 1);
    EXPECT_EQ(session.engine.prepareExportTick(5), ReplayExportTickState::Failed);
    EXPECT_FALSE(session.engine.isReadyForExport());

    // Update clears the outstanding seek while the export failure remains latched.
    driveUpdate(session.engine);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(5), ReplayExportTickState::Failed);
    session.engine.endExportTimeline();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    EXPECT_FALSE(session.engine.isExportSeekRequested());
}

TEST(ReplayerExportTest, DimensionPendingKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start(20,false,true)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();

    session.beginDimensionChange();
    EXPECT_TRUE(session.engine.isDimensionTransitionPending());
    EXPECT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.isReadyForExport());

    session.completeDimensionChange();
    EXPECT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Ready);
}

TEST(ReplayerExportTest, UnsettledInjectionKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();

    session.serverObserver(true);
    session.engine.updateExportObserver({150, 80, 20, 0, 0, 0, 70});
    ASSERT_TRUE(session.engine.observerSyncPending());
    EXPECT_EQ(session.engine.prepareExportTick(1), ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.isReadyForExport());

    ASSERT_TRUE(fake::runNextTask(session.ctx));
    ASSERT_FALSE(session.engine.observerSyncPending());
    EXPECT_EQ(session.engine.prepareExportTick(1), ReplayExportTickState::Ready);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayerExportTest, EndRestoresAndNotifiesTimelineOnce) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.setPaused(false));
    ASSERT_TRUE(session.engine.beginExportTimeline(2));
    EXPECT_TRUE(session.engine.isSeekPending());

    // begin paused the clock. end leaves that pause alone; the export driver restores the pre-export state.
    session.engine.endExportTimeline();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_FALSE(fake::replayState(session.ctx).simulation.exportTimeline);
    EXPECT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Unavailable);

    // A second end is a no-op and does not notify again or touch the pause.
    session.engine.endExportTimeline();
    EXPECT_FALSE(fake::replayState(session.ctx).simulation.exportTimeline);
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_TRUE(session.engine.setPaused(false));

    // A client tick moves the playhead again once the timeline is gone.
    int const before = session.engine.getCurrentTick();
    driveTick(session.engine);
    EXPECT_GT(session.engine.getCurrentTick(), before);
}

TEST(ReplayerExportTest, ViewpointSanitizerDropsNonFiniteAndOutOfRangeFov) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    keyframe::CameraRenderState pose{1.0f, 2.0f, 3.0f, 10.0f, -5.0f, 0.0f, 60.0f};
    session.engine.setExportCameraViewpoint(pose);
    ASSERT_TRUE(session.engine.exportCameraViewpoint().has_value());
    EXPECT_FLOAT_EQ(session.engine.exportCameraViewpoint()->fov, 60.0f);

    pose.fov = 179.0f;
    session.engine.setExportCameraViewpoint(pose);
    EXPECT_FALSE(session.engine.exportCameraViewpoint().has_value());

    pose.fov = 1.0f;
    session.engine.setExportCameraViewpoint(pose);
    EXPECT_FALSE(session.engine.exportCameraViewpoint().has_value());

    pose.fov = 70.0f;
    pose.yaw = std::numeric_limits<float>::quiet_NaN();
    session.engine.setExportCameraViewpoint(pose);
    EXPECT_FALSE(session.engine.exportCameraViewpoint().has_value());

    session.engine.setExportCameraViewpoint(std::nullopt);
    EXPECT_FALSE(session.engine.exportCameraViewpoint().has_value());
}

TEST(ReplayerExportTest, IsReadyForExportRequiresJoinedReadySettledWorld) {
    ExportSession session;
    ASSERT_TRUE(session.start(20,false,true)) << session.error;
    EXPECT_TRUE(session.engine.isReadyForExport());

    auto state         = game::client::sessionState(session.ctx);
    state.networkReady = false;
    fake::setSessionState(session.ctx, state);
    EXPECT_FALSE(session.engine.isReadyForExport());
    state.networkReady = true;
    fake::setSessionState(session.ctx, state);

    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    session.serverObserver(true);
    session.engine.updateExportObserver({150, 80, 20, 0, 0, 0, 70});
    ASSERT_TRUE(session.engine.observerSyncPending());
    EXPECT_FALSE(session.engine.isReadyForExport());
    ASSERT_TRUE(fake::runNextTask(session.ctx));
    ASSERT_FALSE(session.engine.observerSyncPending());

    session.serverObserver(false);
    session.beginDimensionChange();
    EXPECT_FALSE(session.engine.isReadyForExport());
    session.completeDimensionChange();
    EXPECT_TRUE(session.engine.isReadyForExport());

    session.engine.requestStop();
    EXPECT_FALSE(session.engine.isReadyForExport());
}

TEST(ReplayerExportTest, CurrentViewpointUsesClientCapture) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    auto const fallback = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(fallback);
    game::CameraPose capture{
        {4, 5, 6},
        11,
        -2,
        0,
        55,
        true
    };
    fake::setClientCameraCapture(session.ctx, capture);
    // Use the active session guard to check raw capture before Replayer's free-camera fallback.
    WorldDriver camera(session.ctx);
    camera.enterLiveSession();
    ASSERT_TRUE(camera.captureClientCamera());
    auto const viewpoint = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 4.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 55.0f);

    capture.yaw = std::numeric_limits<float>::infinity();
    fake::setClientCameraCapture(session.ctx, capture);
    EXPECT_FALSE(camera.captureClientCamera());
    auto const restored = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(restored);
    EXPECT_FLOAT_EQ(restored->yaw, fallback->yaw);
}

TEST(ReplayerExportTest, ExportObserverViewpointUsesFreeCameraNotLiveActor) {
    PlaybackSnapshotContext context{};
    context.hasView   = true;
    context.viewX     = 0.5f;
    context.viewY     = 74.62f;
    context.viewZ     = 0.5f;
    context.viewYaw   = 0.0f;
    context.viewPitch = 0.0f;
    context.fov       = 70.0f;

    ExportSession         session;
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "ExportObserver",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        context
    );
    writer.recordPacket(PacketIds::SetTime, "tick-marker");
    for (int i = 0; i < 8; ++i) writer.recordTick();
    ASSERT_TRUE(writer.finishAndSave(session.dir.child("export_observer.playback"), &session.error)) << session.error;
    game::CameraPose const actor{
        {1.50f, 50.72f, 102.50f},
        90,
        -15,
        0,
        60,
        true
    };
    auto inputs = fake::recordingInputs(session.ctx);
    inputs.playerPose = game::PlayerPose{
        actor.position.x, actor.position.y, actor.position.z, actor.yaw, actor.pitch, actor.fov, actor.valid
    };
    fake::setRecordingInputs(session.ctx, std::move(inputs));
    ASSERT_TRUE(session.open(session.dir.child("export_observer.playback")));
    auto& engine = session.engine;
    EXPECT_TRUE(engine.isPaused());
    EXPECT_TRUE(fake::replayState(session.ctx).simulation.levelPaused);
    auto const guard = game::client::sessionState(session.ctx).guard;
    auto const player = game::view::readPlayerPose(session.ctx, guard);
    ASSERT_TRUE(game::isOk(player));
    EXPECT_FLOAT_EQ(std::get<0>(player).x, actor.position.x);
    EXPECT_FALSE(game::isOk(game::view::readRenderedCamera(session.ctx, guard)));

    auto const viewpoint = engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 0.5f);
    EXPECT_FLOAT_EQ(viewpoint->y, 74.62f);
    EXPECT_FLOAT_EQ(viewpoint->z, 0.5f);
    EXPECT_FLOAT_EQ(viewpoint->yaw, 0.0f);
    EXPECT_FLOAT_EQ(viewpoint->pitch, 0.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 70.0f);
    EXPECT_NE(viewpoint->x, actor.position.x);
    EXPECT_NE(viewpoint->y, actor.position.y);
}

TEST(ReplayerExportTest, UpdateExportObserverMovesOnlyWhileExporting) {
    ExportSession session;
    ASSERT_TRUE(session.start(20,false,true)) << session.error;
    keyframe::CameraRenderState const pose{8.0f, 9.0f, 10.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    fake::clearTrace(session.ctx);

    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverFeet"), 0);

    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverFeet"), 1);
    auto const observer = fake::replayState(session.ctx).observer;
    ASSERT_TRUE(observer);
    EXPECT_FLOAT_EQ(observer->position.x, 8.0f);

    session.landSeek();
    session.beginDimensionChange();
    auto const before = session.calls("setObserverFeet");
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverFeet"), before);

    session.engine.requestStop();
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverFeet"), before);
}

TEST(ReplayerExportTest, ThirdPersonViewClipsAgainstClientRay) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    keyframe::CameraRenderState const eye{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f};

    auto const full = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(full.z, -4.0f, 0.001f);

    fake::setNextBlockPickResult(session.ctx, {.hit = true, .hitPos = {0,0,-1}});
    auto const clipped = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(clipped.z, -1.0f, 0.35f);
    EXPECT_GT(clipped.z, full.z);
    EXPECT_LT(clipped.z, eye.z);
}

TEST(ReplayerExportTest, SetShotSubjectInvalidatesVisibilityOnChange) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    model::SceneVisibility visibility;
    visibility.hideParticles = true;
    auto const apply         = [&] { session.engine.applyEntityVisibility(visibility, 1); };
    apply();
    fake::clearTrace(session.ctx);
    session.engine.setShotSubject(std::string("actor-1"));
    EXPECT_TRUE(session.engine.userReplaySubjectChoice().empty());
    apply();
    EXPECT_EQ(session.calls("applyPresentation"), 1);

    session.engine.setShotSubject(std::string("actor-1"));
    apply();
    EXPECT_EQ(session.calls("applyPresentation"), 1);

    session.engine.setShotSubject(std::nullopt);
    EXPECT_TRUE(session.engine.userReplaySubjectChoice().empty());
    apply();
    EXPECT_EQ(session.calls("applyPresentation"), 2);
}

TEST(ReplayerExportTest, PersonShotSamplesOverrideAndRestoresPersistentSubject) {
    ExportSession                 session;
    PlaybackArchiveWriter         writer;
    PlaybackSnapshotContext const recorder{.x = 10.0f, .y = 64.0f};
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "ExportSubjects",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        recorder
    );
    protocol::MinimalAddPlayerSpec player{};
    player.uuid      = protocol::kSyntheticRecordedPlayerUuid;
    player.name      = "Recorder";
    player.runtimeId = protocol::kRecordedPlayerRuntimeId;
    player.uniqueId  = protocol::kRecordedPlayerUniqueId;
    player.x         = recorder.x;
    player.y         = recorder.y;
    writer.recordCreateLocalPlayer(protocol::encodeMinimalAddPlayer(player));
    auto const addPlayer = [&](uint8_t id, std::string const& name, float x) {
        player.uuid      = {};
        player.uuid[0]   = id;
        player.name      = name;
        player.runtimeId = 5000 + id;
        player.uniqueId  = 5000 + id;
        player.x         = x;
        writer.recordPacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(player));
        return protocol::formatUuidString(player.uuid);
    };
    auto const user = addPlayer(2, "B", 20.0f);
    auto const shot = addPlayer(3, "C", 30.0f);
    writer.recordTick();
    writer.recordTick();
    ASSERT_TRUE(writer.finishAndSave(session.dir.child("export_subjects.playback"), &session.error)) << session.error;
    auto& engine = session.engine;
    ASSERT_TRUE(session.open(session.dir.child("export_subjects.playback")));
    engine.setReplaySubjectChoice(user);
    ASSERT_TRUE(engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(engine.finishExportTimelineInitialization());

    auto const checkPose = [&](float expectedX) {
        auto const pose = engine.sampleRecordedPlayerView(ReplaySampleTime{1, 1});
        ASSERT_TRUE(pose.has_value());
        EXPECT_FLOAT_EQ(pose->x, expectedX);
        EXPECT_EQ(engine.userReplaySubjectChoice(), user);
    };
    checkPose(20.0f);
    engine.setShotSubject(shot);
    checkPose(30.0f);
    engine.setShotSubject(std::string{});
    checkPose(10.0f);
    engine.setShotSubject(std::nullopt);
    checkPose(20.0f);
}

TEST(ReplayerExportTest, ExportObserverAndFramePublishMatchingListenerAndRecorderFlags) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    auto& engine = session.engine;
    engine.setReplaySubjectChoice("actor-2");
    ASSERT_TRUE(engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(engine.finishExportTimelineInitialization());

    auto const checkFeedback = [&](keyframe::CameraRenderState const& pose, bool following, bool firstPerson) {
        auto const listener = fake::replayState(session.ctx).listener;
        EXPECT_TRUE(listener.valid);
        EXPECT_FLOAT_EQ(listener.x, pose.x);
        EXPECT_FLOAT_EQ(listener.y, pose.y);
        EXPECT_FLOAT_EQ(listener.z, pose.z);
        EXPECT_EQ(listener.followingRecorder, following);
        engine.setExportCameraViewpoint(pose);
        engine.evaluateCameraPresentation();
        auto const render = engine.observerRenderSnapshot();
        EXPECT_EQ(render.followingRecorder, following);
        EXPECT_EQ(render.followingRecorder && !render.thirdPerson, firstPerson);
    };
    keyframe::CameraRenderState const eye{8.0f, 9.0f, 10.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    keyframe::CameraRenderState const orbit{12.0f, 13.0f, 14.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    engine.setExportCompatCamera(CameraKeyframeMode::FirstPerson, std::string{});
    engine.updateExportObserver(eye);
    checkFeedback(eye, true, true);

    engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string{});
    engine.setExportCameraViewpoint(orbit);
    engine.evaluateCameraPresentation();
    checkFeedback(orbit, true, false);

    engine.setExportCompatCamera(CameraKeyframeMode::FirstPerson, std::nullopt);
    engine.updateExportObserver(eye);
    checkFeedback(eye, false, false);
}

TEST(ReplayerExportTest, CompatCameraIsStoredAndPublishStaysNoOp) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    fake::clearTrace(session.ctx);
    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    session.engine.publishCompatSnapshot();
    EXPECT_FALSE(fake::replayState(session.ctx).simulation.exportTimeline);
    EXPECT_EQ(session.calls("setObserverFeet"), 0);

    // Storing the same shot again must not disturb an active timeline.
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    EXPECT_TRUE(session.engine.isSeekPending());
}

TEST(ReplayerExportTest, NonExportClientTickAdvancesAndFailedPreviewSeekStopsPlayback) {
    ExportSession session;
    ASSERT_TRUE(session.start(4)) << session.error;
    ASSERT_TRUE(session.engine.setPaused(false));

    int const before = session.engine.getCurrentTick();
    driveUpdate(session.engine);
    EXPECT_EQ(session.engine.getCurrentTick(), before);
    driveTick(session.engine);
    EXPECT_GT(session.engine.getCurrentTick(), before);
    EXPECT_FALSE(session.engine.isPaused());

    session.engine.requestSeek(3);
    EXPECT_TRUE(session.engine.isSeekPending());
    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(3), ReplayExportTickState::Unavailable);
    EXPECT_TRUE(session.engine.isReadyForExport());

    ASSERT_TRUE(playback::io::hasEntry(session.path, "chunk_1.bin"));
    std::vector<playback::io::ZipWriteEntry> kept;
    for(auto entry : {"metadata.json", "chunk_0.bin"}) {
        auto bytes = playback::io::readEntry(session.path, entry, 1024*1024);
        ASSERT_TRUE(bytes);
        kept.push_back({entry, {bytes->begin(),bytes->end()}});
    }
    ASSERT_TRUE(playback::io::writeArchive(session.path, kept, session.error));
    session.engine.requestSeek(5);
    driveTick(session.engine);
    driveUpdate(session.engine);
    EXPECT_FALSE(session.engine.isActive());
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(5), ReplayExportTickState::Unavailable);
}

TEST(ReplayerExportTest, PrepareExportTickResamplesSettlementAfterStepping) {
    ExportSession session;
    ASSERT_TRUE(session.start(20, true)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(1), ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    auto&      engine        = session.engine;
    auto const packetsBefore = fake::sentPacketCount(session.ctx);
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Waiting);
    EXPECT_EQ(fake::sentPacketCount(session.ctx), packetsBefore);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_FALSE(engine.isReadyForExport());
    EXPECT_EQ(engine.prepareExportTick(2), ReplayExportTickState::Waiting);
    driveUpdate(engine);
    driveTick(engine);
    EXPECT_GT(fake::sentPacketCount(session.ctx), packetsBefore);
    EXPECT_EQ(session.engine.prepareExportTick(2), ReplayExportTickState::Ready);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayerExportTest, PrepareExportTickAdvancesAcrossMultiTickGapInContinuousMode) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(1), ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const startTick = session.engine.getCurrentTick();
    auto&     engine    = session.engine;
    for (int i = 1; i <= 3; ++i) {
        EXPECT_EQ(engine.prepareExportTick(startTick + 3), ReplayExportTickState::Waiting);
        driveUpdate(engine);
        EXPECT_EQ(engine.getCurrentTick(), startTick + i - 1);
        driveTick(engine);
        EXPECT_EQ(engine.appliedTick(), startTick + i);
    }
    driveUpdate(engine);
    EXPECT_EQ(session.engine.prepareExportTick(startTick + 3), ReplayExportTickState::Ready);
    EXPECT_EQ(session.engine.getCurrentTick(), startTick + 3);
    EXPECT_EQ(session.engine.appliedTick(), startTick + 3);
}

} // namespace
} // namespace playback::core::replay
