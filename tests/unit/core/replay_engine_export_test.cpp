#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayEngine.h"

#include <cmath>
#include <filesystem>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/state/editing/models/CameraKeyframe.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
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
using playback::testing::fakes::FakeGameRuntime;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::FakeZipArchive;
using playback::testing::fakes::ScopedFakePlatformHost;
using playback::testing::fakes::ScopedFakeZipArchive;

// In-memory world. A scripted snapshot failure makes the next forced seek return false.
class ExportTimelineBackend final : public ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override {
        world.active = true;
        world.joined = true;
        world.ready  = true;
        return true;
    }

    void leaveReplayWorld() override { world = {}; }

    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {
        ++gamePacketCount;
        if (unsettleOnGamePacket) settled = false;
    }

    void beginSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const&) override {
        ++snapshotCount;
        lastSnapshotChunk = chunkIndex;
    }

    void onTickAdvanced(int32_t currentTick, bool) override {
        ++tickAdvanceCount;
        lastTick = currentTick;
    }

    void syncPreviewAfterSeek() override { ++previewSyncCount; }

    void moveExportObserver(keyframe::CameraRenderState const& pose) override {
        ++observerMoves;
        lastObserver = pose;
    }

    void onExportTimeline(bool active) override {
        ++timelineNotifications;
        timelineActive = active;
    }

    [[nodiscard]] bool isReplaySettled() const override { return settled; }

    [[nodiscard]] std::optional<ports::CapturedCameraPose> captureClientCamera() const override { return captured; }

    [[nodiscard]] state::editing::model::Vec3
    clipCameraRay(state::editing::model::Vec3 const&, state::editing::model::Vec3 const& target) const override {
        return clipHit.value_or(target);
    }

    void invalidateEntityVisibility() noexcept override { ++visibilityInvalidations; }

    void setFollowingRecorder(bool following, bool firstPerson) override {
        followingRecorder   = following;
        recorderFirstPerson = firstPerson;
    }

    void setAudioListenerSample(ports::AudioListenerSample const& sample) override { listener = sample; }

    ports::AudioListenerSample                 listener{};
    bool                                       followingRecorder{false};
    bool                                       recorderFirstPerson{false};
    ports::ReplayWorldState                    world{};
    bool                                       settled{true};
    bool                                       unsettleOnGamePacket{false};
    int                                        gamePacketCount{0};
    int                                        snapshotCount{0};
    int32_t                                    lastSnapshotChunk{-1};
    int                                        tickAdvanceCount{0};
    int32_t                                    lastTick{-1};
    int                                        previewSyncCount{0};
    int                                        observerMoves{0};
    int                                        timelineNotifications{0};
    bool                                       timelineActive{false};
    int                                        visibilityInvalidations{0};
    keyframe::CameraRenderState                lastObserver{};
    std::optional<ports::CapturedCameraPose>   captured;
    std::optional<state::editing::model::Vec3> clipHit;
};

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
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost;
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip;
    ExportTimelineBackend  backend;
    ReplayEngine           engine;
    std::string            error;

    ExportSession() : host(), scopedHost(host), zip(), scopedZip(zip), backend(), engine(backend) {
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
    }

    [[nodiscard]] bool start(int ticksPerChunk = 20, bool packetPerTick = false) {
        return writeExportArchive(zip, "memory/export_timeline.playback", ticksPerChunk, &error, packetPerTick)
            && engine.start("memory/export_timeline.playback");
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
    EXPECT_EQ(session.backend.timelineNotifications, 1);
    EXPECT_TRUE(session.backend.timelineActive);
    // The seek is only queued. The playhead stays on the start tick until tickFrame consumes it.
    EXPECT_EQ(session.engine.getCurrentTick(), 0);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);

    session.engine.tickFrame(0.0f);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 3);

    // A second begin is rejected while the first timeline is still active, and does not notify again.
    EXPECT_FALSE(session.engine.beginExportTimeline(1));
    EXPECT_EQ(session.backend.timelineNotifications, 1);
}

TEST(ReplayEngineExportTest, PrepareWaitsUntilTickFrameConsumesSeek) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(3));

    EXPECT_EQ(session.engine.prepareExportTick(3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);

    session.engine.tickFrame(1.0f);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 3);
    EXPECT_GT(session.backend.snapshotCount, 1);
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

    session.engine.tickFrame(1.0f);
    ASSERT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
}

TEST(ReplayEngineExportTest, ContinuousPrepareAdvancesExactlyOneTick) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    int const advancesBefore = session.backend.tickAdvanceCount;

    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    EXPECT_EQ(session.engine.getCurrentTick(), 2);
    EXPECT_EQ(session.backend.tickAdvanceCount, advancesBefore + 1);

    // The same tick is already applied, so a repeat prepare does not step again.
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    EXPECT_EQ(session.backend.tickAdvanceCount, advancesBefore + 1);

    // Multi-tick gap advances one committed tick per call and stays waiting instead of jumping the playhead.
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getCurrentTick(), 3);

    // prepare(4) moved the continuous target to 4. A later preview seek still moves the clock, but the settle reports
    // the tick it left behind. Asking for that same target passes the backward check and fails on the pending seek.
    session.engine.requestSeek(3);
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Failed);
}

TEST(ReplayEngineExportTest, TickFrameDoesNotAdvanceByWallTimeDuringExport) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const tickBefore = session.engine.getCurrentTick();
    session.engine.tickFrame(5.0f);
    EXPECT_EQ(session.engine.getCurrentTick(), tickBefore);
    EXPECT_TRUE(session.engine.isPaused());
}

TEST(ReplayEngineExportTest, CutSeekReinitializesWithSnapshotFlag) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    int const snapshotsBefore = session.backend.snapshotCount;

    ASSERT_TRUE(session.engine.beginExportCutSeek(4, true));
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Invalid);

    session.engine.tickFrame(1.0f);
    EXPECT_EQ(session.engine.getCurrentTick(), 4);
    EXPECT_GT(session.backend.snapshotCount, snapshotsBefore);
    EXPECT_EQ(session.engine.prepareExportTick(4), ports::ReplayExportTickState::Ready);

    // A cut that does not force a snapshot still lands, without another timeline notification.
    ASSERT_TRUE(session.engine.beginExportCutSeek(2, false));
    EXPECT_EQ(session.backend.timelineNotifications, 1);
    session.engine.tickFrame(0.0f);
    EXPECT_EQ(session.engine.getCurrentTick(), 2);
}

TEST(ReplayEngineExportTest, FailedSeekLatchesFailedUntilTimelineEnds) {
    ExportSession session;
    // Two chunks of four ticks. Landing tick 1 leaves chunk 0 loaded, so a later backward cut into chunk 1 is a
    // snapshot reload of a chunk that is not the loaded one.
    ASSERT_TRUE(session.start(4)) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    auto const archive = session.zip.archives.find(std::filesystem::path("memory/export_timeline.playback"));
    ASSERT_NE(archive, session.zip.archives.end());
    ASSERT_TRUE(archive->second.contains("chunk_1.bin"));
    archive->second.insert_or_assign("chunk_1.bin", std::string("not-a-chunk"));

    ASSERT_TRUE(session.engine.beginExportCutSeek(5, true));
    session.engine.tickFrame(1.0f);
    // The reload reads the corrupt chunk and fails, so the export seek stays pending and the playhead stays at 1.
    EXPECT_TRUE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.getCurrentTick(), 1);
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Failed);
    EXPECT_FALSE(session.engine.isReadyForExport());

    // The latch survives the unreadable chunk being the only failure, and end clears it.
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Failed);
    session.engine.endExportTimeline();
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(5), ports::ReplayExportTickState::Unavailable);
}

TEST(ReplayEngineExportTest, DimensionPendingKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);

    session.backend.world.dimensionTransitionPending = true;
    EXPECT_TRUE(session.engine.isDimensionTransitionPending());
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.finishExportTimelineInitialization());
    EXPECT_FALSE(session.engine.isReadyForExport());

    session.backend.world.dimensionTransitionPending = false;
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
}

TEST(ReplayEngineExportTest, UnsettledInjectionKeepsPrepareWaiting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);

    session.backend.settled = false;
    EXPECT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Waiting);
    EXPECT_FALSE(session.engine.isReadyForExport());

    session.backend.settled = true;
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
    EXPECT_EQ(session.backend.timelineNotifications, 2);
    EXPECT_FALSE(session.backend.timelineActive);
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Unavailable);

    // A second end is a no-op and does not notify again or touch the pause.
    session.engine.endExportTimeline();
    EXPECT_EQ(session.backend.timelineNotifications, 2);
    EXPECT_TRUE(session.engine.isPaused());
    EXPECT_TRUE(session.engine.setPaused(false));

    // Wall time moves the playhead again once the timeline is gone.
    int const before = session.engine.getCurrentTick();
    session.engine.tickFrame(1.0f);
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

    session.backend.world.ready = false;
    EXPECT_FALSE(session.engine.isReadyForExport());
    session.backend.world.ready = true;

    session.backend.settled = false;
    EXPECT_FALSE(session.engine.isReadyForExport());
    session.backend.settled = true;

    session.backend.world.dimensionTransitionPending = true;
    EXPECT_FALSE(session.engine.isReadyForExport());
    session.backend.world.dimensionTransitionPending = false;
    EXPECT_TRUE(session.engine.isReadyForExport());

    session.engine.requestStop();
    EXPECT_FALSE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, CurrentViewpointUsesBackendCapture) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    EXPECT_FALSE(session.engine.currentCameraViewpoint().has_value());

    session.backend.captured = ports::CapturedCameraPose{4.0, 5.0, 6.0, 11.0f, -2.0f, 0.0f, 55.0f};
    auto const viewpoint     = session.engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 4.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 55.0f);

    session.backend.captured->yaw = std::numeric_limits<float>::infinity();
    EXPECT_FALSE(session.engine.currentCameraViewpoint().has_value());
}

// Export ticks outside every camera clip fall back to the observer viewpoint
// (OfflineRenderBoundary.cpp:107). PC reads the renderer camera, which the free-fly controller owns
// (OfflineRenderPlatformPort.cpp:33). The runtime engine must report that same free-camera pose, not the
// live local-player actor pose a scrub leaves parked on a keyframe.
TEST(ReplayEngineExportTest, ExportObserverViewpointUsesFreeCameraNotLiveActor) {
    PlaybackSnapshotContext context{};
    context.hasView   = true;
    context.viewX     = 0.5f;
    context.viewY     = 74.62f;
    context.viewZ     = 0.5f;
    context.viewYaw   = 0.0f;
    context.viewPitch = 0.0f;
    context.fov       = 70.0f;

    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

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
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(zip, "memory/export_observer.playback", &error)) << error;

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch  = true;
    runtime.caps.packetReplay = true;
    runtime.worldsRoot        = "memory/worlds";
    runtime.inWorld           = false;
    // Actor pose left by a scrub. Distinct from the free camera the editor shows.
    runtime.livePose = ports::LivePose{1.50f, 50.72f, 102.50f, 90.0f, -15.0f, 60.0f, true};

    GameRuntimeReplayBackend replayBackend(runtime);
    replayBackend.setTargetGameVersion(ports::platformHost().currentGameVersion());
    ReplayEngine engine(replayBackend);
    ASSERT_TRUE(engine.start("memory/export_observer.playback")) << "runtime engine failed to start";
    // The second frame completes the dedicated world launch and primes the initial snapshot.
    runtime.inWorld = true;
    engine.tickFrame(0.25f);
    engine.tickFrame(0.25f);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_TRUE(runtime.simulationPaused);
    // The primed snapshot stays queued, so the world is not settled. Export still asks for the observer
    // viewpoint at the start tick (OfflineRenderBoundary.cpp:107), and that query must not wait on settle.

    auto const viewpoint = engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_FLOAT_EQ(viewpoint->x, 0.5f);
    EXPECT_FLOAT_EQ(viewpoint->y, 74.62f);
    EXPECT_FLOAT_EQ(viewpoint->z, 0.5f);
    EXPECT_FLOAT_EQ(viewpoint->yaw, 0.0f);
    EXPECT_FLOAT_EQ(viewpoint->pitch, 0.0f);
    EXPECT_FLOAT_EQ(viewpoint->fov, 70.0f);
    EXPECT_NE(viewpoint->x, runtime.livePose.x);
    EXPECT_NE(viewpoint->y, runtime.livePose.y);
}

TEST(ReplayEngineExportTest, UpdateExportObserverMovesOnlyWhileExporting) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    keyframe::CameraRenderState const pose{8.0f, 9.0f, 10.0f, 20.0f, 1.0f, 0.0f, 50.0f};

    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.backend.observerMoves, 0);

    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.backend.observerMoves, 1);
    EXPECT_FLOAT_EQ(session.backend.lastObserver.x, 8.0f);

    session.backend.world.dimensionTransitionPending = true;
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.backend.observerMoves, 1);

    session.backend.world.dimensionTransitionPending = false;
    session.backend.world.joined                     = false;
    session.backend.world.ready                      = false;
    session.engine.updateExportObserver(pose);
    EXPECT_EQ(session.backend.observerMoves, 1);
}

TEST(ReplayEngineExportTest, ThirdPersonViewClipsAgainstBackendRay) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    keyframe::CameraRenderState const eye{0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 70.0f};

    auto const full = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(full.z, -4.0f, 0.001f);

    session.backend.clipHit = state::editing::model::Vec3{0.0f, 0.0f, -1.0f};
    auto const clipped      = session.engine.thirdPersonView(eye);
    EXPECT_NEAR(clipped.z, -1.0f, 0.001f);
    EXPECT_GT(clipped.z, full.z);
    EXPECT_LT(clipped.z, eye.z);
}

TEST(ReplayEngineExportTest, SetShotSubjectInvalidatesVisibilityOnChange) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    session.engine.setShotSubject(std::string("actor-1"));
    EXPECT_TRUE(session.engine.userReplaySubjectChoice().empty());
    EXPECT_EQ(session.backend.visibilityInvalidations, 1);

    session.engine.setShotSubject(std::string("actor-1"));
    EXPECT_EQ(session.backend.visibilityInvalidations, 1);

    session.engine.setShotSubject(std::nullopt);
    EXPECT_TRUE(session.engine.userReplaySubjectChoice().empty());
    EXPECT_EQ(session.backend.visibilityInvalidations, 2);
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
    ASSERT_TRUE(engine.start("memory/export_subjects.playback"));
    engine.setReplaySubjectChoice(user);
    ASSERT_TRUE(engine.beginExportTimeline(1));
    engine.tickFrame(0.0f);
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
    engine.tickFrame(0.0f);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());

    auto const checkFeedback = [&](keyframe::CameraRenderState const& pose, bool following, bool firstPerson) {
        auto const& backend = session.backend;
        EXPECT_TRUE(backend.listener.valid);
        EXPECT_FLOAT_EQ(backend.listener.x, pose.x);
        EXPECT_FLOAT_EQ(backend.listener.y, pose.y);
        EXPECT_FLOAT_EQ(backend.listener.z, pose.z);
        EXPECT_EQ(backend.listener.followingRecorder, following);
        EXPECT_EQ(backend.followingRecorder, following);
        EXPECT_EQ(backend.recorderFirstPerson, firstPerson);
    };
    keyframe::CameraRenderState const eye{8.0f, 9.0f, 10.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    keyframe::CameraRenderState const orbit{12.0f, 13.0f, 14.0f, 20.0f, 1.0f, 0.0f, 50.0f};
    engine.setExportCompatCamera(CameraKeyframeMode::FirstPerson, std::string{});
    engine.updateExportObserver(eye);
    checkFeedback(eye, true, true);

    engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string{});
    engine.setExportCameraViewpoint(orbit);
    engine.tickFrame(0.0f);
    checkFeedback(orbit, true, false);

    engine.setExportCompatCamera(CameraKeyframeMode::FirstPerson, std::nullopt);
    engine.updateExportObserver(eye);
    checkFeedback(eye, false, false);
}

TEST(ReplayEngineExportTest, CompatCameraIsStoredAndPublishStaysNoOp) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;

    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    session.engine.publishCompatSnapshot();
    EXPECT_EQ(session.backend.timelineNotifications, 0);
    EXPECT_EQ(session.backend.observerMoves, 0);

    // Storing the same shot again must not disturb an active timeline.
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.setExportCompatCamera(CameraKeyframeMode::ThirdPerson, std::string("actor-2"));
    EXPECT_TRUE(session.engine.isSeekPending());
}

TEST(ReplayEngineExportTest, NonExportTickFrameStillAdvancesAndIgnoresSeekFailure) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_TRUE(session.engine.setPaused(false));

    int const before = session.engine.getCurrentTick();
    session.engine.tickFrame(1.0f);
    EXPECT_GT(session.engine.getCurrentTick(), before);
    EXPECT_FALSE(session.engine.isPaused());

    // A failed preview seek still moves the playhead and does not latch the export failure flag.
    auto const archive = session.zip.archives.find(std::filesystem::path("memory/export_timeline.playback"));
    ASSERT_NE(archive, session.zip.archives.end());
    archive->second.erase("chunk_0.bin");
    session.engine.requestSeek(3);
    session.engine.tickFrame(0.0f);
    EXPECT_EQ(session.engine.getCurrentTick(), 3);
    EXPECT_FALSE(session.engine.isSeekPending());
    EXPECT_EQ(session.engine.prepareExportTick(3), ports::ReplayExportTickState::Unavailable);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, PrepareExportTickResamplesSettlementAfterStepping) {
    ExportSession session;
    ASSERT_TRUE(session.start(20, true)) << session.error;
    ASSERT_FALSE(session.backend.capabilities().usesClientTickLoop);
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());
    ASSERT_TRUE(session.backend.isReplaySettled());

    int const packetsBefore              = session.backend.gamePacketCount;
    session.backend.unsettleOnGamePacket = true;

    // Stepping tick 2 dispatches applyGamePacket, which unsettles the backend. prepareExportTick must resample
    // settlement after stepping and return Waiting until the post-step injection settles.
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getCurrentTick(), 2);
    EXPECT_GT(session.backend.gamePacketCount, packetsBefore);
    EXPECT_FALSE(session.backend.isReplaySettled());

    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getCurrentTick(), 2);

    session.backend.settled = true;
    EXPECT_EQ(session.engine.prepareExportTick(2), ports::ReplayExportTickState::Ready);
    EXPECT_TRUE(session.engine.isReadyForExport());
}

TEST(ReplayEngineExportTest, PrepareExportTickAdvancesAcrossMultiTickGapInContinuousMode) {
    ExportSession session;
    ASSERT_TRUE(session.start()) << session.error;
    ASSERT_FALSE(session.backend.capabilities().usesClientTickLoop);
    ASSERT_TRUE(session.engine.beginExportTimeline(1));
    session.engine.tickFrame(1.0f);
    ASSERT_EQ(session.engine.prepareExportTick(1), ports::ReplayExportTickState::Ready);
    ASSERT_TRUE(session.engine.finishExportTimelineInitialization());

    int const startTick      = session.engine.getCurrentTick();
    int const advancesBefore = session.backend.tickAdvanceCount;

    EXPECT_EQ(session.engine.prepareExportTick(startTick + 3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getCurrentTick(), startTick + 1);
    EXPECT_EQ(session.backend.tickAdvanceCount, advancesBefore + 1);

    EXPECT_EQ(session.engine.prepareExportTick(startTick + 3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(session.engine.getCurrentTick(), startTick + 2);
    EXPECT_EQ(session.backend.tickAdvanceCount, advancesBefore + 2);

    EXPECT_EQ(session.engine.prepareExportTick(startTick + 3), ports::ReplayExportTickState::Ready);
    EXPECT_EQ(session.engine.getCurrentTick(), startTick + 3);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), startTick + 3);
    EXPECT_EQ(session.backend.tickAdvanceCount, advancesBefore + 3);
}

} // namespace
} // namespace playback::core::replay
