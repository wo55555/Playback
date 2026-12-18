#include "playback/core/replay/ReplayEngine.h"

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
#include "playback/ports/PacketCodec.h"
#include "playback/state/editing/models/CameraKeyframe.h"
#include "testing/fakes/fake_zip_archive.h"
#include "testing/playback_archive_writer.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::PlaybackArchiveWriteOptions;
using playback::core::format::PlaybackArchiveWriter;
using playback::core::format::PlaybackSnapshotContext;
namespace PacketIds = playback::core::protocol::PacketIds;
using playback::state::editing::model::CameraKeyframeMode;
using playback::testing::fakes::FakeZipArchive;
using playback::testing::fakes::ScopedFakeZipArchive;

namespace fake = game::fake;
using Drain    = game::world::ChunkDrainStatus;

[[nodiscard]] bool writeExportArchive(
    FakeZipArchive&              zip,
    std::filesystem::path const& path,
    int                          ticksPerChunk,
    std::string*                 error,
    bool                         packetPerTick = false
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
        if (packetPerTick) writer.recordPacket(PacketIds::SetTime, "tick-marker");
        writer.recordTick();
    }
    return writer.finishAndSave(zip, path, error);
}

struct ExportSession {
    FakeZipArchive          zip;
    ScopedFakeZipArchive    scopedZip{zip};
    fake::ScopedFakeContext ctx;
    ReplayEngine            engine{*ctx};
    std::string             error;

    ExportSession() {
        fake::setAllCapabilitiesAvailable(ctx, true);
        fake::setGameVersion(ctx, "1.26.60");
        fake::RecordingInputs inputs;
        inputs.protocolVersion = 944;
        fake::setRecordingInputs(ctx, inputs);
        game::StoragePaths paths;
        paths.worldsRoot = "memory/worlds";
        fake::setStoragePaths(ctx, paths);
        auto state            = game::client::sessionState(ctx);
        state.clientAvailable = state.leaveDone = true;
        fake::setSessionState(ctx, state);
    }

    bool open(std::filesystem::path const& path) {
        if (!engine.start(path)) return false;
        auto const launch = fake::replayState(ctx).launchRequest;
        if (!launch) return false;
        auto state = game::client::sessionState(ctx);
        ++state.guard.sessionId;
        state.inWorld = state.worldReady = state.networkReady = true;
        state.playerAvailable = state.readyToRender = true;
        state.leaveDone                             = false;
        state.levelId                               = launch->levelId;
        state.worldName                             = launch->worldName;
        fake::setSessionState(ctx, state);
        fake::setLaunchWorldStatus(ctx, {game::world::LaunchWorldOutcome::Ready, {}, state.levelId});
        engine.driver().tickWorldLifecycle(0.25f);
        engine.driver().tickWorldLifecycle(0.25f);
        engine.onClientUpdate({});
        engine.onClientTick({});
        engine.onClientUpdate({});
        return engine.isReadyForExport();
    }

    auto calls(std::string_view name) const { return std::ranges::count(fake::traceSnapshot(ctx), name); }

    void landSeek() {
        for (int i = 0; i < 32 && engine.isSeekPending(); ++i) {
            engine.onClientUpdate({});
            engine.onClientTick({});
        }
        engine.onClientUpdate({});
        ASSERT_FALSE(engine.isSeekPending());
        ASSERT_TRUE(engine.isReadyForExport());
    }

    void completeDimensionChange() {
        auto state        = game::client::sessionState(ctx);
        auto status       = game::world::dimensionChangeStatus(ctx);
        state.dimensionId = state.guard.dimensionId = status.targetDimensionId;
        status.completed                            = true;
        status.waitingForAck                        = false;
        fake::setSessionState(ctx, state);
        fake::setDimensionChangeStatus(ctx, status);
        engine.onClientUpdate({});
        engine.onClientUpdate({});
        ASSERT_FALSE(engine.isDimensionTransitionPending());
    }

    [[nodiscard]] bool start(int ticksPerChunk = 20, bool packetPerTick = false) {
        return writeExportArchive(zip, "memory/export_timeline.playback", ticksPerChunk, &error, packetPerTick)
            && open("memory/export_timeline.playback");
    }
};

TEST(ReplayEngineExportTest, BeginPausesAndQueuesForcedSeek) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    ASSERT_TRUE(session.engine.setPaused(false));
    EXPECT_FALSE(session.engine.isPaused());
    ASSERT_TRUE(session.engine.beginExportTimeline(3));
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.calls("setExportTimelineActive"), 1);
    EXPECT_TRUE(fake::replayState(session.ctx).exportTimelineActive);
    // The seek is only queued. The playhead stays on the start tick until a client tick consumes it.
    EXPECT_EQ(session.engine.getCurrentTick(), 0);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);

    session.landSeek();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 3);

    // A second begin is rejected while the first timeline is still active, and does not notify again.
    EXPECT_FALSE(session.engine.beginExportTimeline(1));
    EXPECT_EQ(session.calls("setExportTimelineActive"), 1);
}

TEST(ReplayEngineExportTest, PrepareWaitsUntilClientTickConsumesSeek) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(3));

    EXPECT_EQ(session.engine.prepareExportTick(3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);

    session.engine.onClientUpdate({});
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);
    session.landSeek();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 3);
    EXPECT_GT(fake::traceNativeChunks(session.ctx).size(), 1u);
    EXPECT_EQ(session.engine.prepareExportTick(3), ports::ReplayExportTickState::Ready);
}

TEST(ReplayEngineExportTest, RejectsMismatchedTickWhileInitializing) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(3));

    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Invalid);
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Invalid);
    EXPECT_TRUE(session.engine.isSeekPending());
}

TEST(ReplayEngineExportTest, FinishInitializationEntersContinuous) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(2));
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());

    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
}

TEST(ReplayEngineExportTest, ContinuousPrepareAdvancesExactlyOneTick) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    auto& engine = session.engine;
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    engine.onClientUpdate({});
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    engine.onClientTick({});
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    engine.onClientUpdate({});
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    engine.onClientTick({});
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);

    EXPECT_EQ(engine.prepareExportTick(4), ports::ReplayExportTickState::Waiting);
    engine.onClientTick({});
    EXPECT_EQ(engine.getCurrentTick(), 3);
    engine.requestSeek(3);
    EXPECT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.prepareExportTick(4), ports::ReplayExportTickState::Failed);
}

TEST(ReplayEngineExportTest, ClientTickDoesNotAdvanceByWallTimeDuringExport) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const tickBefore = session.engine.getCurrentTick();
    session.engine.onClientUpdate({.steadyTimeNs = 5000000000LL});
    session.engine.onClientTick({.deltaSeconds = 5.0});
    EXPECT_EQ(session.engine.getCurrentTick(), tickBefore);
    EXPECT_TRUE(session.engine.isPaused());
}

TEST(ReplayEngineExportTest, CutSeekReinitializesWithSnapshotFlag) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    auto const snapshotsBefore = fake::traceNativeChunks(session.ctx).size();

    ASSERT_TRUE(session.engine.beginExportCutSeek(4, true));
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Invalid);

    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 4);
    EXPECT_GT(fake::traceNativeChunks(session.ctx).size(), snapshotsBefore);
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Ready);

    // A cut that does not force a snapshot still lands, without another timeline notification.
    ASSERT_TRUE(session.engine.beginExportCutSeek(2, false));
    EXPECT_EQ(session.calls("setExportTimelineActive"), 1);
    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 2);
}

TEST(ReplayEngineExportTest, FailedSeekLatchesFailedUntilTimelineEnds) {
    ExportSession session;
    // The cut must read a different chunk from the one already loaded.
    ASSERT_TRUE(session.start(4)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    auto const archive = session.zip.archives.find(std::filesystem::path("memory/export_timeline.playback"));
    ASSERT_NE(archive, session.zip.archives.end());
    ASSERT_TRUE(archive->second.contains("chunk_1.bin"));
    archive->second.insert_or_assign("chunk_1.bin", std::string("not-a-chunk"));

    ASSERT_TRUE(session.engine.beginExportCutSeek(5, true));
    session.engine.onClientTick({});
    // The reload reads the corrupt chunk and fails, so the export seek stays pending and the playhead stays at 1.
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 1);
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Failed);
    EXPECT_FALSE(session.engine.isReadyForExport());

    // Update clears the outstanding seek while the export failure remains latched.
    session.engine.onClientUpdate({});
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Failed);
    session.engine.endExportTimeline();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    EXPECT_FALSE(session.engine.isExportSeekRequested());
}

TEST(ReplayEngineExportTest, DimensionPendingKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();

    session.engine.driver().beginDimensionChange(1);
    EXPECT_TRUE(session.engine.isDimensionTransitionPending());
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.isReadyForExport());

    session.completeDimensionChange();
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
}

TEST(ReplayEngineExportTest, UnsettledInjectionKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();

    fake::setChunkDrainStatus(session.ctx, Drain::HoldsReplay);
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.isReadyForExport());

    fake::setChunkDrainStatus(session.ctx, Drain::Idle);
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, EndRestoresAndNotifiesTimelineOnce) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.setPaused(false));
    ASSERT_TRUE(session.engine.beginExportTimeline(2));
    EXPECT_TRUE(session.engine.isSeekPending());

    // begin paused the clock. end leaves that pause alone; the export driver restores the pre-export state.
    session.engine.endExportTimeline();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_EQ(session.calls("setExportTimelineActive"), 2);
    EXPECT_FALSE(fake::replayState(session.ctx).exportTimelineActive);
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Unavailable);

    // A second end is a no-op and does not notify again or touch the pause.
    session.engine.endExportTimeline();
    EXPECT_EQ(session.calls("setExportTimelineActive"), 2);
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_TRUE(session.engine.setPaused(false));

    // A client tick moves the playhead again once the timeline is gone.
    int const before = session.engine.getCurrentTick();
    session.engine.onClientTick({});
    EXPECT_GT(session.engine.getCurrentTick(), before);
}

TEST(ReplayEngineExportTest, ViewpointSanitizerDropsNonFiniteAndOutOfRangeFov) {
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

TEST(ReplayEngineExportTest, IsReadyForExportRequiresJoinedReadySettledWorld) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    EXPECT_TRUE(session.engine.isReadyForExport());

    auto state         = game::client::sessionState(session.ctx);
    state.networkReady = false;
    fake::setSessionState(session.ctx, state);
    EXPECT_FALSE(session.engine.isReadyForExport());
    state.networkReady = true;
    fake::setSessionState(session.ctx, state);

    fake::setChunkDrainStatus(session.ctx, Drain::HoldsReplay);
    EXPECT_FALSE(session.engine.isReadyForExport());
    fake::setChunkDrainStatus(session.ctx, Drain::Idle);

    session.engine.driver().beginDimensionChange(1);
    EXPECT_FALSE(session.engine.isReadyForExport());
    session.completeDimensionChange();
    EXPECT_TRUE(session.engine.isReadyForExport());

    session.engine.requestStop();
    EXPECT_FALSE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, CurrentViewpointUsesClientCapture) {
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
    auto const viewpoint = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 4.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 55.0f);

    capture.yaw = std::numeric_limits<float>::infinity();
    fake::setClientCameraCapture(session.ctx, capture);
    EXPECT_FALSE(session.engine.driver().captureClientCamera());
    auto const restored = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(restored);
    EXPECT_FLOAT_EQ(restored->yaw, fallback->yaw);
}

TEST(ReplayEngineExportTest, ExportObserverViewpointUsesFreeCameraNotLiveActor) {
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
    ASSERT_TRUE(writer.finishAndSave(session.zip, "memory/export_observer.playback", &session.error)) << session.error;
    game::CameraPose const actor{
        {1.50f, 50.72f, 102.50f},
        90,
        -15,
        0,
        60,
        true
    };
    fake::setLiveCameraPose(session.ctx, actor);
    ASSERT_TRUE(session.open("memory/export_observer.playback"));
    auto& engine = session.engine;
    EXPECT_TRUE(engine.isPaused());
    EXPECT_TRUE(fake::replayState(session.ctx).levelSimPaused);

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

TEST(ReplayEngineExportTest, UpdateExportObserverMovesOnlyWhileExporting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    keyframe::CameraRenderState const pose{8.0f, 9.0f, 10.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    fake::clearTrace(session.ctx);

    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverPosition"), 0);

    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverPosition"), 1);
    auto const observer = fake::replayState(session.ctx).view.observer;
    ASSERT_TRUE(observer);
    EXPECT_FLOAT_EQ(observer->position.x, 8.0f);

    session.engine.driver().beginDimensionChange(1);
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverPosition"), 1);

    session.engine.driver().leaveReplayWorld();
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.calls("setObserverPosition"), 1);
}

TEST(ReplayEngineExportTest, ThirdPersonViewClipsAgainstClientRay) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    keyframe::CameraRenderState const eye{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f};

    auto const full = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(full.z, -4.0f, 0.001f);

    fake::setCameraRayClip(session.ctx, model::Vec3{0, 0, -1});
    auto const clipped = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(clipped.z, -1.0f, 0.001f);
    EXPECT_GT(clipped.z, full.z);
    EXPECT_LT(clipped.z, eye.z);
}

TEST(ReplayEngineExportTest, SetShotSubjectInvalidatesVisibilityOnChange) {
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
    EXPECT_EQ(session.calls("setParticlesHidden"), 1);

    session.engine.setShotSubject(std::string("actor-1"));
    apply();
    EXPECT_EQ(session.calls("setParticlesHidden"), 1);

    session.engine.setShotSubject(std::nullopt);
    EXPECT_TRUE(session.engine.userReplaySubjectChoice().empty());
    apply();
    EXPECT_EQ(session.calls("setParticlesHidden"), 2);
}

TEST(ReplayEngineExportTest, PersonShotSamplesOverrideAndRestoresPersistentSubject) {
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
    ports::MinimalAddPlayerSpec player{};
    player.uuid      = protocol::kSyntheticRecordedPlayerUuid;
    player.name      = "Recorder";
    player.runtimeId = protocol::kRecordedPlayerRuntimeId;
    player.uniqueId  = protocol::kRecordedPlayerUniqueId;
    player.x         = recorder.x;
    player.y         = recorder.y;
    writer.recordCreateLocalPlayer(ports::packetCodec().encodeMinimalAddPlayer(player));
    auto const addPlayer = [&](uint8_t id, std::string const& name, float x) {
        player.uuid      = {};
        player.uuid[0]   = id;
        player.name      = name;
        player.runtimeId = 5000 + id;
        player.uniqueId  = 5000 + id;
        player.x         = x;
        writer.recordPacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(player));
        return protocol::formatUuidString(player.uuid);
    };
    auto const user = addPlayer(2, "B", 20.0f);
    auto const shot = addPlayer(3, "C", 30.0f);
    writer.recordTick();
    writer.recordTick();
    ASSERT_TRUE(writer.finishAndSave(session.zip, "memory/export_subjects.playback", &session.error)) << session.error;
    auto& engine = session.engine;
    ASSERT_TRUE(session.open("memory/export_subjects.playback"));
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

TEST(ReplayEngineExportTest, ExportObserverAndFramePublishMatchingListenerAndRecorderFlags) {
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
        engine.onClientUpdate({});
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
    engine.onClientUpdate({});
    checkFeedback(orbit, true, false);

    engine.setExportCompatCamera(CameraKeyframeMode::FirstPerson, std::nullopt);
    engine.updateExportObserver(eye);
    checkFeedback(eye, false, false);
}

TEST(ReplayEngineExportTest, CompatCameraIsStoredAndPublishStaysNoOp) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    fake::clearTrace(session.ctx);
    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    session.engine.publishCompatSnapshot();
    EXPECT_EQ(session.calls("setExportTimelineActive"), 0);
    EXPECT_EQ(session.calls("setObserverPosition"), 0);

    // Storing the same shot again must not disturb an active timeline.
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    EXPECT_TRUE(session.engine.isSeekPending());
}

TEST(ReplayEngineExportTest, NonExportClientTickAdvancesAndFailedPreviewSeekStopsPlayback) {
    ExportSession session;
    ASSERT_TRUE(session.start(4)) << session.error;
    ASSERT_TRUE(session.engine.setPaused(false));

    int const before = session.engine.getCurrentTick();
    session.engine.onClientUpdate({});
    EXPECT_EQ(session.engine.getCurrentTick(), before);
    session.engine.onClientTick({});
    EXPECT_GT(session.engine.getCurrentTick(), before);
    EXPECT_FALSE(session.engine.isPaused());

    session.engine.requestSeek(3);
    EXPECT_TRUE(session.engine.isSeekPending());
    session.landSeek();
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(3), ports::ReplayExportTickState::Unavailable);
    EXPECT_TRUE(session.engine.isReadyForExport());

    auto const archive = session.zip.archives.find(std::filesystem::path("memory/export_timeline.playback"));
    ASSERT_NE(archive, session.zip.archives.end());
    ASSERT_EQ(archive->second.erase("chunk_1.bin"), 1u);
    session.engine.requestSeek(5);
    session.engine.onClientTick({});
    session.engine.onClientUpdate({});
    EXPECT_FALSE(session.engine.isActive());
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Unavailable);
}

TEST(ReplayEngineExportTest, PrepareExportTickResamplesSettlementAfterStepping) {
    ExportSession session;
    ASSERT_TRUE(session.start(20, true)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    auto&      engine        = session.engine;
    auto const packetsBefore = fake::sentPacketCount(session.ctx);
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(fake::sentPacketCount(session.ctx), packetsBefore);
    engine.onClientTick({});
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_FALSE(engine.driver().isReplaySettled());
    EXPECT_EQ(engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    engine.onClientUpdate({});
    EXPECT_GT(fake::sentPacketCount(session.ctx), packetsBefore);
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, PrepareExportTickAdvancesAcrossMultiTickGapInContinuousMode) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.landSeek();
    ASSERT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const startTick = session.engine.getCurrentTick();
    auto&     engine    = session.engine;
    for (int i = 1; i <= 3; ++i) {
        EXPECT_EQ(engine.prepareExportTick(startTick + 3), ports::ReplayExportTickState::Waiting);
        engine.onClientUpdate({});
        EXPECT_EQ(engine.getCurrentTick(), startTick + i - 1);
        engine.onClientTick({});
        EXPECT_EQ(engine.getAppliedReplayTick(), startTick + i);
    }
    engine.onClientUpdate({});
    EXPECT_EQ(session.engine.prepareExportTick(startTick + 3), ports::ReplayExportTickState::Ready);
    EXPECT_EQ(session.engine.getCurrentTick(), startTick + 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), startTick + 3);
}

} // namespace
} // namespace playback::core::replay
