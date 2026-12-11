#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/state/editing/models/Track.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_zip_archive.h"
#include "testing/playback_archive_writer.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::ByteBuffer;
using playback::core::format::EntityMoveSample;
using playback::core::format::PlaybackArchiveWriteOptions;
using playback::core::format::PlaybackArchiveWriter;
using playback::core::format::PlaybackSnapshotContext;
using playback::core::protocol::IndexedSubChunkEntry;
using playback::core::protocol::MinimalAddPlayerSpec;
namespace PacketIds = playback::core::protocol::PacketIds;
using playback::core::protocol::encodeMinimalAddPlayer;
using playback::core::protocol::formatUuidString;
using playback::core::protocol::kRecordedPlayerRuntimeId;
using playback::core::protocol::kRecordedPlayerUniqueId;
using playback::core::protocol::kSyntheticRecordedPlayerUuid;
using playback::core::protocol::parseSubChunkPacketEntries;
using playback::core::protocol::SubChunkCoord;
using playback::core::protocol::SubChunkRequestOffset;
using playback::core::recording::PassiveWorldCache;
using playback::testing::fakes::FakeGameRuntime;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::FakeZipArchive;
using playback::testing::fakes::ScopedFakePlatformHost;
using playback::testing::fakes::ScopedFakeZipArchive;

constexpr std::array<uint8_t, 16> kAliceUuid{
    0x10,
    0x11,
    0x12,
    0x13,
    0x14,
    0x15,
    0x46,
    0x17,
    0x88,
    0x19,
    0x1a,
    0x1b,
    0x1c,
    0x1d,
    0x1e,
    0x1f,
};

[[nodiscard]] std::string
makeSingleEntrySubChunkPacket(int32_t x, int32_t y, int32_t z, std::string_view payloadBytes) {
    ByteBuffer buf;
    buf.writeByte(0u);
    buf.writeVarInt(0);
    buf.writeUnsignedInt(static_cast<uint32_t>(x));
    buf.writeUnsignedInt(static_cast<uint32_t>(y));
    buf.writeUnsignedInt(static_cast<uint32_t>(z));
    buf.writeUnsignedVarInt(1u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(1u);
    buf.writeByte(1u);
    buf.writeString(payloadBytes);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    return std::move(buf.mBuffer);
}

[[nodiscard]] std::string makeSubChunkRequestPacket(
    int32_t                                   dimension,
    int32_t                                   centerX,
    int32_t                                   centerY,
    int32_t                                   centerZ,
    std::vector<SubChunkRequestOffset> const& offsets
) {
    // [dimension i32 LE][count u32 LE][count x (dx,dy,dz) i8][center x,y,z i32 LE]
    ByteBuffer req;
    req.writeUnsignedInt(static_cast<uint32_t>(dimension));
    req.writeUnsignedInt(static_cast<uint32_t>(offsets.size()));
    for (auto const& off : offsets) {
        req.writeByte(static_cast<uint8_t>(off.dx));
        req.writeByte(static_cast<uint8_t>(off.dy));
        req.writeByte(static_cast<uint8_t>(off.dz));
    }
    req.writeUnsignedInt(static_cast<uint32_t>(centerX));
    req.writeUnsignedInt(static_cast<uint32_t>(centerY));
    req.writeUnsignedInt(static_cast<uint32_t>(centerZ));
    return std::move(req.mBuffer);
}

[[nodiscard]] std::shared_ptr<playback::keyframe::CameraTimelineEvaluator> makeSingleKeyframeTimeline() {
    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_1";
    cameraTrack.name = "Camera 1";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 200;
    cameraTrack.clips.push_back(clip);
    playback::state::editing::model::CameraKeyframe kf;
    kf.position = {100.0f, 90.0f, -40.0f};
    kf.yaw      = 125.0f;
    kf.pitch    = -15.0f;
    kf.fov      = 55.0f;
    cameraTrack.keysByTick.emplace(0, kf);
    project.cameras.push_back(std::move(cameraTrack));
    return std::make_shared<playback::keyframe::CameraTimelineEvaluator>(project, std::string("cam_1"));
}

void populateSampleRoster(ReplayEntityRoster& roster) {
    std::string const skinTail{"\xde\xad\xbe\xef\x00\x01\x02\x03trailing_skin_blob", 26};

    ByteBuffer plBuf;
    plBuf.writeUnsignedVarInt(1u);
    plBuf.writeByte(1u);
    plBuf.writeByte(0u);
    plBuf.write(kAliceUuid.data(), kAliceUuid.size());
    plBuf.writeVarInt64(2001);
    plBuf.writeString("Alice");
    plBuf.write(skinTail.data(), skinTail.size());
    roster.observePacket(PacketIds::PlayerList, plBuf.view());

    MinimalAddPlayerSpec aliceSpec;
    aliceSpec.uuid      = kAliceUuid;
    aliceSpec.name      = "Alice";
    aliceSpec.runtimeId = 5001ULL;
    aliceSpec.uniqueId  = 2001;
    aliceSpec.x         = 10.0f;
    aliceSpec.y         = 65.0f;
    aliceSpec.z         = 20.0f;
    roster.observePacket(PacketIds::AddPlayer, encodeMinimalAddPlayer(aliceSpec), false);

    MinimalAddPlayerSpec recSpec;
    recSpec.uuid      = kSyntheticRecordedPlayerUuid;
    recSpec.name      = "Recorder";
    recSpec.runtimeId = kRecordedPlayerRuntimeId;
    recSpec.uniqueId  = kRecordedPlayerUniqueId;
    recSpec.x         = 1.0f;
    recSpec.y         = 70.0f;
    recSpec.z         = 2.0f;
    roster.observePacket(PacketIds::AddPlayer, encodeMinimalAddPlayer(recSpec), true);

    ByteBuffer pigBuf;
    pigBuf.writeVarInt64(-3001);
    pigBuf.writeUnsignedVarInt64(6001ULL);
    pigBuf.writeString("minecraft:pig");
    pigBuf.writeFloat(5.0f);
    pigBuf.writeFloat(64.0f);
    pigBuf.writeFloat(6.0f);
    pigBuf.writeFloat(0.0f);
    pigBuf.writeFloat(0.0f);
    pigBuf.writeFloat(0.0f);
    pigBuf.writeFloat(0.0f);
    pigBuf.writeFloat(0.0f);
    pigBuf.writeFloat(0.0f);
    roster.observePacket(PacketIds::AddActor, pigBuf.view());
}

// --- ReplayClock tests ---

TEST(ReplayClockTest, AdvancesWrapsPausesAndSamplesRenderTimes) {
    EXPECT_NEAR(ReplayClock::snapPlaybackSpeed(1.05f), 1.0f, 1e-3f);
    EXPECT_NEAR(ReplayClock::stepPlaybackSpeed(1.0f, 1), 2.0f, 1e-3f);
    EXPECT_NEAR(ReplayClock::stepPlaybackSpeed(1.0f, -1), 0.5f, 1e-3f);

    ReplayClock clock;
    clock.reset(10, false);
    auto const adv1 = clock.advanceFrame(0.15f);
    EXPECT_EQ(adv1.steps, 3);
    EXPECT_FALSE(adv1.wrappedToStart);
    EXPECT_EQ(clock.currentTick(), 3);

    clock.setPaused(true);
    auto const advPaused = clock.advanceFrame(0.5f);
    EXPECT_EQ(advPaused.steps, 0);
    EXPECT_EQ(clock.currentTick(), 3);

    clock.setPaused(false);
    // advanceFrame clamps dtSeconds to 0.25s (5 ticks at 1x) to guard against frame hitches.
    auto const advMid  = clock.advanceFrame(0.25f);
    auto const advWrap = clock.advanceFrame(0.25f);
    EXPECT_EQ(advMid.steps, 5);
    EXPECT_FALSE(advMid.wrappedToStart);
    EXPECT_TRUE(advWrap.wrappedToStart);
    EXPECT_GE(clock.currentTick(), 0);
    EXPECT_LT(clock.currentTick(), 10);

    auto const inactiveSample = clock.entityRenderSampleTime(false);
    EXPECT_FALSE(inactiveSample.has_value());

    clock.seek(4);
    auto const activeCamSample = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(activeCamSample.has_value());
    EXPECT_EQ(activeCamSample->floorTick(), 4);
}

// ReplaySession.cpp:916-938 and ReplayPlaybackClock.cpp:111-118. Entity pose trails the camera by one tick;
// the partial is the same value for both. Speed only changes how fast the accumulator reaches that partial.
TEST(ReplayClockTest, EntitySampleTrailsCameraWhilePlaying) {
    ReplayClock clock;
    clock.reset(40, false);
    clock.setPlaybackSpeed(1.0f);
    auto const adv = clock.advanceFrame(0.025f); // 0.5 of a 20 Hz tick at 1x
    EXPECT_EQ(adv.steps, 0);
    EXPECT_EQ(clock.currentTick(), 0);
    EXPECT_NEAR(clock.previewPartialTick(), 0.5f, 1e-4f);

    EXPECT_FALSE(clock.entityRenderSampleTime(true).has_value());
    auto const camera = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(camera->floorTick(), 0);
    EXPECT_NEAR(camera->partialTick(), 0.5f, 1e-4f);

    clock.setCurrentAndAppliedTick(7);
    (void)clock.advanceFrame(0.025f);
    EXPECT_EQ(clock.appliedTick(), 7);
    EXPECT_NEAR(clock.previewPartialTick(), 0.5f, 1e-4f);

    auto const entity = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(entity.has_value());
    EXPECT_EQ(entity->floorTick(), 6);
    EXPECT_NEAR(entity->partialTick(), 0.5f, 1e-4f);
    auto const cameraAtSeven = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(cameraAtSeven.has_value());
    EXPECT_EQ(cameraAtSeven->floorTick(), 7);
    EXPECT_NEAR(cameraAtSeven->partialTick(), 0.5f, 1e-4f);
}

TEST(ReplayClockTest, PausedSampleKeepsFrozenPartial) {
    ReplayClock clock;
    clock.reset(40, false);
    clock.setCurrentAndAppliedTick(5);
    auto const adv = clock.advanceFrame(0.01f); // 0.2 of a tick
    EXPECT_EQ(adv.steps, 0);
    EXPECT_NEAR(clock.previewPartialTick(), 0.2f, 1e-4f);

    clock.setPaused(true);
    auto const held = clock.advanceFrame(0.5f);
    EXPECT_EQ(held.steps, 0);
    EXPECT_EQ(clock.appliedTick(), 5);
    EXPECT_NEAR(clock.previewPartialTick(), 0.2f, 1e-4f);

    auto const entity = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(entity.has_value());
    EXPECT_EQ(entity->floorTick(), 4);
    EXPECT_NEAR(entity->partialTick(), 0.2f, 1e-4f);
    auto const camera = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(camera->floorTick(), 5);
    EXPECT_NEAR(camera->partialTick(), 0.2f, 1e-4f);
}

TEST(ReplayClockTest, HalfAndDoubleSpeedScaleTheSamePartial) {
    ReplayClock half;
    half.reset(40, false);
    half.setCurrentAndAppliedTick(8);
    half.setPlaybackSpeed(0.5f);
    auto const halfAdv = half.advanceFrame(0.05f); // 0.5 tick * 0.5 speed
    EXPECT_EQ(halfAdv.steps, 0);
    EXPECT_NEAR(half.previewPartialTick(), 0.5f, 1e-4f);
    auto const halfEntity = half.entityRenderSampleTime(true);
    ASSERT_TRUE(halfEntity.has_value());
    EXPECT_EQ(halfEntity->floorTick(), 7);
    EXPECT_NEAR(halfEntity->partialTick(), 0.5f, 1e-4f);
    auto const halfCamera = half.cameraRenderSampleTime(true);
    ASSERT_TRUE(halfCamera.has_value());
    EXPECT_EQ(halfCamera->floorTick(), 8);

    ReplayClock fast;
    fast.reset(40, false);
    fast.setCurrentAndAppliedTick(8);
    fast.setPlaybackSpeed(2.0f);
    auto const fastAdv = fast.advanceFrame(0.0125f); // 0.25 tick * 2 speed
    EXPECT_EQ(fastAdv.steps, 0);
    EXPECT_NEAR(fast.previewPartialTick(), 0.5f, 1e-4f);
    auto const fastEntity = fast.entityRenderSampleTime(true);
    ASSERT_TRUE(fastEntity.has_value());
    EXPECT_EQ(fastEntity->floorTick(), 7);
    EXPECT_NEAR(fastEntity->partialTick(), 0.5f, 1e-4f);
}

TEST(ReplayClockTest, SeekResetsPartialAndStillTrails) {
    ReplayClock clock;
    clock.reset(40, false);
    clock.setCurrentAndAppliedTick(9);
    (void)clock.advanceFrame(0.02f);
    EXPECT_GT(clock.previewPartialTick(), 0.0f);

    // ReplaySession.cpp:1149-1163 freezes partial 0 when a paused seek lands. seek() does the same.
    clock.seek(4);
    clock.setAppliedTick(4);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(), 0.0f);
    auto const entity = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(entity.has_value());
    EXPECT_EQ(entity->floorTick(), 3);
    // ReplaySampleTime.h:29 reports an exact tick as partial 1, so the step ends instead of starting late.
    EXPECT_NEAR(entity->partialTick(), 1.0f, 1e-4f);
    auto const camera = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(camera->floorTick(), 4);
}

TEST(ReplayClockTest, AppliedTickZeroClampsEntitySample) {
    ReplayClock clock;
    clock.reset(40, false);
    (void)clock.advanceFrame(0.01f);
    EXPECT_EQ(clock.appliedTick(), 0);
    EXPECT_FALSE(clock.entityRenderSampleTime(true).has_value());

    clock.setAppliedTick(-3);
    EXPECT_EQ(clock.appliedTick(), 0);
    EXPECT_FALSE(clock.entityRenderSampleTime(true).has_value());

    auto const camera = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(camera->floorTick(), 0);
}

TEST(ReplayClockTest, ExportTimelineSkipsFreezeAndTrailsAppliedTick) {
    ReplayClock clock;
    clock.reset(40, false);
    clock.setCurrentAndAppliedTick(6);

    playback::state::editing::model::FreezeTrack track;
    track.enabled       = true;
    track.keysByTick[2] = playback::state::editing::model::FreezeKeyframe{true, 0};
    clock.setFreezeTrack(track);

    auto const frozen = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(frozen.has_value());
    // ReplaySession.cpp:930: frozen entity time is clientTick - 1. Delay 0 pins clientTick at the anchor.
    EXPECT_EQ(frozen->floorTick(), 1);

    // ReplaySession.cpp:923: an active export timeline does not consult the freeze track.
    clock.setExportTimelineActive(true);
    auto const exported = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(exported.has_value());
    EXPECT_EQ(exported->floorTick(), 5);
    // ReplaySampleTime.h:29 reports an exact tick as partial 1, so the step ends instead of starting late.
    EXPECT_NEAR(exported->partialTick(), 1.0f, 1e-4f);
    auto const camera = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(camera.has_value());
    EXPECT_EQ(camera->floorTick(), 6);

    clock.setExportTimelineActive(false);
    auto const restored = clock.entityRenderSampleTime(true);
    ASSERT_TRUE(restored.has_value());
    EXPECT_EQ(restored->floorTick(), 1);
}

// --- ReplayCameraController tests ---

TEST(ReplayCameraControllerTest, AdjustsFreeCameraAndThirdPersonOrbit) {
    ReplayCameraController cam;
    cam.seedFreeCamera(10.0f, 75.0f, -5.0f, 0.0f, 0.0f, 70.0f);
    cam.adjustFreeCamera(1.0f, 0.0f, 0.5f, 15.0f, -5.0f);
    auto const freePose = cam.freeCamera();
    EXPECT_GT(freePose.y, 75.0f);
    EXPECT_NEAR(freePose.yaw, 15.0f, 0.01f);

    cam.adjustThirdPersonOrbit(30.0f, 10.0f, 2.0f);
    auto const orb = cam.thirdPersonOrbitSnapshot();
    EXPECT_NEAR(orb.yaw, 30.0f, 0.01f);
    EXPECT_GT(orb.distance, 4.0f);

    cam.resetThirdPersonOrbit();
    EXPECT_NEAR(cam.thirdPersonOrbitSnapshot().yaw, 0.0f, 0.01f);
}

TEST(ReplayCameraControllerTest, SwitchesOverrideBetweenEditorAndFullscreenNative) {
    ReplayCameraController          cam;
    playback::ports::LivePose const live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};

    auto const outEditor = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, live);
    EXPECT_TRUE(outEditor.applyOverride);
    EXPECT_FALSE(outEditor.clearOverride);

    cam.setFullscreenNativeControl(true);
    auto const outNative = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, live);
    EXPECT_FALSE(outNative.applyOverride);
    EXPECT_TRUE(outNative.clearOverride);
}

TEST(ReplayCameraControllerTest, SuppressesAndReengagesPreviewTimelineInFullscreen) {
    ReplayCameraController          cam;
    playback::ports::LivePose const live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};
    auto const                      timeline = makeSingleKeyframeTimeline();
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplaySampleTime const sampleTick{20, 1};
    cam.setFullscreenNativeControl(false, false);
    auto const outTimelineDocked = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, live);
    EXPECT_TRUE(outTimelineDocked.applyOverride);
    EXPECT_FALSE(outTimelineDocked.clearOverride);
    EXPECT_NEAR(outTimelineDocked.x, 100.0f, 0.01f);
    EXPECT_TRUE(playback::keyframe::wasPreviewCameraApplied());

    playback::ports::LivePose const flownLive{25.5f, 82.0f, -14.25f, 64.0f, -8.5f, 70.0f, true};
    cam.setFullscreenNativeControl(true, true);
    auto const outFlySuppressed = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, flownLive);
    EXPECT_TRUE(outFlySuppressed.clearOverride);
    EXPECT_FALSE(outFlySuppressed.applyOverride);
    EXPECT_FALSE(playback::keyframe::wasPreviewCameraApplied());
    auto const syncedFree = cam.freeCamera();
    EXPECT_NEAR(syncedFree.x, 25.5f, 0.01f);
    EXPECT_NEAR(syncedFree.y, 82.0f, 0.01f);
    EXPECT_NEAR(syncedFree.z, -14.25f, 0.01f);
    EXPECT_NEAR(syncedFree.yaw, 64.0f, 0.01f);
    auto const lastPreview = playback::keyframe::takeLastPreviewPose();
    ASSERT_TRUE(lastPreview.has_value());
    EXPECT_NEAR(lastPreview->x, 25.5f, 0.01f);

    playback::ports::LivePose const liveFlown{31.0f, 84.0f, -9.0f, 72.0f, -4.0f, 70.0f, true};
    auto const                      outLiveFly = cam.evaluateFrame(true, true, sampleTick, std::nullopt, {}, liveFlown);
    EXPECT_FALSE(outLiveFly.applyOverride);
    EXPECT_FALSE(playback::keyframe::wasPreviewCameraApplied());
    EXPECT_NEAR(cam.freeCamera().x, 31.0f, 0.01f);

    cam.setFullscreenNativeControl(true, false);
    auto const outFlyPreviewOn = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, liveFlown);
    EXPECT_TRUE(outFlyPreviewOn.applyOverride);
    EXPECT_FALSE(outFlyPreviewOn.clearOverride);
    EXPECT_TRUE(playback::keyframe::wasPreviewCameraApplied());
    EXPECT_NEAR(outFlyPreviewOn.x, 100.0f, 0.01f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, SyncsOneShotObserverTeleportAndCapsPushFrames) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, true);

    playback::ports::LivePose const staleLive{10.0f, 70.0f, 10.0f, 0.0f, 0.0f, 70.0f, true};
    cam.parkObserver({250.0f, 95.0f, -120.0f, -45.0f, 12.0f, 0.0f, 65.0f});
    auto const syncPush1 = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, staleLive);
    EXPECT_TRUE(syncPush1.applyOverride);
    EXPECT_FALSE(syncPush1.clearOverride);
    EXPECT_NEAR(syncPush1.x, 250.0f, 0.01f);
    EXPECT_NEAR(syncPush1.y, 95.0f, 0.01f);
    EXPECT_NEAR(syncPush1.yaw, -45.0f, 0.01f);

    playback::ports::LivePose const caughtUpLive{250.01f, 95.0f, -119.99f, -44.8f, 12.1f, 65.0f, true};
    auto const syncClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, caughtUpLive);
    EXPECT_FALSE(syncClear.applyOverride);
    EXPECT_TRUE(syncClear.clearOverride);

    playback::ports::LivePose const movedNativeLive{255.0f, 96.0f, -115.0f, -30.0f, 8.0f, 65.0f, true};
    auto const nativeTrack = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
    EXPECT_FALSE(nativeTrack.applyOverride);
    EXPECT_FALSE(nativeTrack.clearOverride);
    EXPECT_NEAR(cam.freeCamera().x, 255.0f, 0.01f);
    EXPECT_NEAR(cam.freeCamera().yaw, -30.0f, 0.01f);

    cam.teleportToAnchor({400.0f, 80.0f, 200.0f, 90.0f, 0.0f, 0.0f, 70.0f});
    for (int i = 0; i < 6; ++i) {
        auto const pushFrame = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
        EXPECT_TRUE(pushFrame.applyOverride);
        EXPECT_FALSE(pushFrame.clearOverride);
    }
    auto const capClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedNativeLive);
    EXPECT_FALSE(capClear.applyOverride);
    EXPECT_TRUE(capClear.clearOverride);
}

// --- ReplayEntityRoster tests ---

TEST(ReplayEntityRosterTest, TracksPlayersAndActorsFromSpawnPackets) {
    ReplayEntityRoster roster;
    populateSampleRoster(roster);

    EXPECT_EQ(roster.size(), 3u);
    EXPECT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    EXPECT_EQ(roster.resolveRuntimeId(2001), std::optional<uint64_t>{5001ULL});
    EXPECT_EQ(roster.resolveRuntimeId(-3001), std::optional<uint64_t>{6001ULL});
    EXPECT_TRUE(roster.isKnownPlayer(kRecordedPlayerUniqueId));
    EXPECT_TRUE(roster.isKnownPlayer(2001));
    EXPECT_FALSE(roster.isKnownPlayer(-3001));
}

TEST(ReplayEntityRosterTest, UpdatesWorldEntityPositionsOnMovesAndRemovesActors) {
    ReplayEntityRoster roster;
    populateSampleRoster(roster);

    std::vector<EntityMoveSample> const moves{
        EntityMoveSample{
                         .actorUniqueId = 2001,
                         .x             = 12.0f,
                         .y             = 66.0f,
                         .z             = 22.0f,
                         .pitch         = 0.0f,
                         .yaw           = 45.0f,
                         .headYaw       = 45.0f,
                         .bodyYaw       = 45.0f,
                         .onGround      = true,
                         .isPlayer      = true,
                         },
        EntityMoveSample{
                         .actorUniqueId = -3001,
                         .x             = 8.0f,
                         .y             = 64.0f,
                         .z             = 9.0f,
                         .pitch         = 0.0f,
                         .yaw           = 0.0f,
                         .headYaw       = 0.0f,
                         .bodyYaw       = 0.0f,
                         .onGround      = true,
                         .isPlayer      = false,
                         },
    };
    roster.observeEntityMoves(moves);

    auto const snaps = roster.toWorldEntities();
    ASSERT_EQ(snaps.size(), 3u);
    EXPECT_TRUE(snaps[0].recorder);
    EXPECT_TRUE(snaps[0].player);
    EXPECT_EQ(snaps[0].label, "Recorder");

    EXPECT_FALSE(snaps[1].recorder);
    EXPECT_TRUE(snaps[1].player);
    EXPECT_EQ(snaps[1].label, "Alice");
    EXPECT_EQ(snaps[1].choice, formatUuidString(kAliceUuid));
    EXPECT_NEAR(snaps[1].x, 12.0f, 1e-4f);
    EXPECT_NEAR(snaps[1].y, 66.0f - camera::kPlayerEyeHeight, 1e-4f);
    EXPECT_NEAR(snaps[1].z, 22.0f, 1e-4f);

    EXPECT_FALSE(snaps[2].player);
    EXPECT_TRUE(snaps[2].mob);
    EXPECT_EQ(snaps[2].label, "minecraft:pig");
    EXPECT_EQ(snaps[2].choice, "entity:-3001");
    EXPECT_NEAR(snaps[2].x, 8.0f, 1e-4f);
    EXPECT_NEAR(snaps[2].y, 64.0f, 1e-4f);
    EXPECT_NEAR(snaps[2].z, 9.0f, 1e-4f);

    ByteBuffer raBuf;
    raBuf.writeVarInt64(-3001);
    roster.observePacket(PacketIds::RemoveActor, raBuf.view());
    EXPECT_EQ(roster.size(), 2u);
    EXPECT_FALSE(roster.resolveRuntimeId(-3001).has_value());
}

// --- EntityVisibilityDiff tests ---

TEST(EntityVisibilityDiffTest, DeduplicatesResolvedSetsAndInvalidates) {
    using playback::state::editing::model::SceneVisibility;

    EntityVisibilityDiff diff;
    SceneVisibility      vis;
    vis.hidePlayers    = true;
    vis.hiddenEntities = {"12345", "-42", "player-uuid-1"};

    auto resolver = [](std::string_view key) -> std::optional<int64_t> {
        if (key == "player-uuid-1") {
            return int64_t{999};
        }
        return std::nullopt;
    };

    auto u1 = diff.computeUpdate(vis, 1, resolver);
    ASSERT_TRUE(u1.has_value());
    EXPECT_TRUE(u1->hidePlayers);
    EXPECT_TRUE(u1->hiddenUniqueIds.contains(12345));
    EXPECT_TRUE(u1->hiddenUniqueIds.contains(-42));
    EXPECT_TRUE(u1->hiddenUniqueIds.contains(999));

    EXPECT_FALSE(diff.computeUpdate(vis, 1, resolver).has_value());
    EXPECT_FALSE(diff.computeUpdate(vis, 2, resolver).has_value());

    vis.hiddenEntities.push_back("late-uuid");
    EXPECT_FALSE(diff.computeUpdate(vis, 2, resolver).has_value());

    auto lateResolver = [](std::string_view key) -> std::optional<int64_t> {
        if (key == "player-uuid-1") {
            return int64_t{999};
        }
        if (key == "late-uuid") {
            return int64_t{777};
        }
        return std::nullopt;
    };
    auto u5 = diff.computeUpdate(vis, 3, lateResolver);
    ASSERT_TRUE(u5.has_value());
    EXPECT_TRUE(u5->hiddenUniqueIds.contains(777));

    diff.invalidate();
    EXPECT_TRUE(diff.computeUpdate(vis, 3, lateResolver).has_value());
}

TEST(EntityVisibilityFilterTest, ClassifiesActorTypesAndProjectileFlags) {
    EXPECT_TRUE(isProjectileActorType(kActorTypeProjectileFlag));
    EXPECT_TRUE(isProjectileActorType(kActorTypeProjectileFlag | 80u));
    EXPECT_TRUE(isProjectileActorType(kActorTypeFireworksRocket));
    EXPECT_TRUE(isProjectileActorType(kActorTypeFishingHook));
    EXPECT_TRUE(isProjectileActorType(kActorTypeEyeOfEnder));
    EXPECT_FALSE(isProjectileActorType(kActorTypeItemEntity));
    EXPECT_FALSE(isProjectileActorType(kActorTypeArmorStand));
    EXPECT_FALSE(isProjectileActorType(0u));

    EXPECT_EQ(
        classifyEntityFilterCategory(true, kActorTypeItemEntity, kActorCategoryMonster),
        EntityFilterCategory::Players
    );
    EXPECT_EQ(classifyEntityFilterCategory(false, kActorTypeItemEntity, 0u), EntityFilterCategory::ItemDrops);
    EXPECT_EQ(classifyEntityFilterCategory(false, kActorTypeExperience, 0u), EntityFilterCategory::XpOrbs);
    EXPECT_EQ(classifyEntityFilterCategory(false, kActorTypeFireworksRocket, 0u), EntityFilterCategory::Projectiles);
    EXPECT_EQ(
        classifyEntityFilterCategory(false, kActorTypeProjectileFlag | 82u, 0u),
        EntityFilterCategory::Projectiles
    );
    EXPECT_EQ(
        classifyEntityFilterCategory(false, kActorTypeArmorStand, kActorCategoryMonster | kActorCategoryMob),
        EntityFilterCategory::Other
    );
    EXPECT_EQ(
        classifyEntityFilterCategory(false, 33u, kActorCategoryMonster | kActorCategoryMob),
        EntityFilterCategory::HostileMobs
    );
    EXPECT_EQ(classifyEntityFilterCategory(false, 12u, kActorCategoryMob), EntityFilterCategory::PassiveMobs);
    EXPECT_EQ(classifyEntityFilterCategory(false, 61u, 0u), EntityFilterCategory::Other);
}

TEST(EntityVisibilityFilterTest, FiltersAnyActorAndCategoryHiddenFlags) {
    EntityVisibilityState empty{};
    EXPECT_FALSE(filtersAnyActor(empty));

    EntityVisibilityState particlesOnly{};
    particlesOnly.hideParticles = true;
    EXPECT_FALSE(filtersAnyActor(particlesOnly));

    EntityVisibilityState byUniqueId{};
    byUniqueId.hiddenUniqueIds.insert(42);
    EXPECT_TRUE(filtersAnyActor(byUniqueId));

    EntityVisibilityState players{};
    players.hidePlayers = true;
    EXPECT_TRUE(filtersAnyActor(players));
    EXPECT_TRUE(isEntityCategoryHidden(players, true, false, EntityFilterCategory::Players));
    EXPECT_TRUE(isEntityCategoryHidden(players, true, true, EntityFilterCategory::Players));

    EntityVisibilityState spectators{};
    spectators.hideSpectators = true;
    EXPECT_TRUE(filtersAnyActor(spectators));
    EXPECT_FALSE(isEntityCategoryHidden(spectators, true, false, EntityFilterCategory::Players));
    EXPECT_TRUE(isEntityCategoryHidden(spectators, true, true, EntityFilterCategory::Players));

    EntityVisibilityState categories{};
    categories.hideHostileMobs   = true;
    categories.hideItemDrops     = true;
    categories.hideOtherEntities = true;
    EXPECT_TRUE(filtersAnyActor(categories));
    EXPECT_TRUE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::HostileMobs));
    EXPECT_FALSE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::PassiveMobs));
    EXPECT_TRUE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::ItemDrops));
    EXPECT_FALSE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::XpOrbs));
    EXPECT_FALSE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::Projectiles));
    EXPECT_TRUE(isEntityCategoryHidden(categories, false, false, EntityFilterCategory::Other));
}

TEST(EntityVisibilityFilterTest, FiltersEntitiesWithUniqueIdPrecedence) {
    EntityVisibilityState state{};
    state.hiddenUniqueIds.insert(1001);
    state.hideSpectators  = true;
    state.hideHostileMobs = true;

    EXPECT_TRUE(isEntityFilteredOut(state, true, false, 1001, std::nullopt, std::nullopt));
    EXPECT_FALSE(isEntityFilteredOut(state, true, false, 1002, std::nullopt, std::nullopt));
    EXPECT_FALSE(isEntityFilteredOut(state, true, false, -1, std::nullopt, std::nullopt));
    EXPECT_TRUE(isEntityFilteredOut(state, true, true, std::nullopt, std::nullopt, std::nullopt));

    EXPECT_FALSE(isEntityFilteredOut(state, false, false, std::nullopt, std::nullopt, kActorCategoryMonster));
    EXPECT_TRUE(isEntityFilteredOut(state, false, false, std::nullopt, 33u, kActorCategoryMonster));
    EXPECT_FALSE(isEntityFilteredOut(state, false, false, std::nullopt, 12u, kActorCategoryMob));
    EXPECT_FALSE(isEntityFilteredOut(state, false, false, std::nullopt, kActorTypeArmorStand, kActorCategoryMonster));
    EXPECT_TRUE(isEntityFilteredOut(state, false, false, 1001, kActorTypeArmorStand, kActorCategoryMonster));
}

// --- ReplayWorldSpec & ReplayWorldLifecycle tests ---

TEST(ReplayWorldSpecTest, GeneratesWorldIdsAndLevelDatHeader) {
    std::string const id1 = createReplayWorldId();
    std::string const id2 = createReplayWorldId();
    EXPECT_TRUE(isReplayWorldId(id1));
    EXPECT_TRUE(isReplayWorldId(id2));
    EXPECT_NE(id1, id2);
    EXPECT_FALSE(isReplayWorldId("MyWorld"));

    ReplayWorldSpec spec{};
    spec.levelName        = "Unit Test Void";
    spec.useVoidGenerator = true;
    spec.platformId       = 7;
    auto const bytes      = buildReplayLevelDatBytes(spec);
    ASSERT_GT(bytes.size(), 32u);
    uint32_t const storageVer = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8)
                              | (static_cast<uint32_t>(bytes[2]) << 16) | (static_cast<uint32_t>(bytes[3]) << 24);
    uint32_t const payloadLen = static_cast<uint32_t>(bytes[4]) | (static_cast<uint32_t>(bytes[5]) << 8)
                              | (static_cast<uint32_t>(bytes[6]) << 16) | (static_cast<uint32_t>(bytes[7]) << 24);
    EXPECT_EQ(storageVer, 10u);
    EXPECT_EQ(payloadLen + 8u, bytes.size());
}

TEST(ReplayWorldLifecycleTest, TransitionsInMemoryWithoutFilesystemWorldRoot) {
    ReplayWorldSpec spec{};
    spec.levelName        = "Unit Test Void";
    spec.useVoidGenerator = true;
    spec.platformId       = 7;

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch = false;
    runtime.inWorld          = false;

    ReplayWorldLifecycle lifecycle;
    EXPECT_EQ(lifecycle.phase(), ReplayWorldPhase::Idle);
    auto const notReady = lifecycle.beginReplayWorld(runtime, spec);
    EXPECT_FALSE(notReady.ok);
    EXPECT_FALSE(notReady.enteredImmediately);
    EXPECT_FALSE(notReady.error.empty());

    runtime.caps.worldLaunch = true;
    runtime.worldsRoot.clear();
    runtime.inWorld          = true;
    auto const immediateJoin = lifecycle.beginReplayWorld(runtime, spec);
    EXPECT_TRUE(immediateJoin.ok);
    EXPECT_TRUE(immediateJoin.enteredImmediately);
    EXPECT_TRUE(lifecycle.hasJoinedReplayWorld());
    EXPECT_FALSE(lifecycle.hasLaunchedReplayWorld());
    EXPECT_FALSE(lifecycle.isTransitioning());
    EXPECT_EQ(lifecycle.phase(), ReplayWorldPhase::InReplayWorld);

    lifecycle.beginStop(runtime);
    EXPECT_EQ(lifecycle.phase(), ReplayWorldPhase::Idle);
    EXPECT_TRUE(lifecycle.activeLevelId().empty());
    EXPECT_TRUE(lifecycle.activeWorldDir().empty());
}

// --- PassiveWorldCache & ReplayPacketStreamer tests ---

TEST(PassiveWorldCacheTest, ResetsOnNewHandshakeEpochAndDeduplicatesChunks) {
    PassiveWorldCache cache;
    cache.observePacket(PacketIds::ResourcePacksInfo, "rp_info_v1");
    cache.observePacket(PacketIds::StartGame, "start_game_v1");
    cache.observePacket(PacketIds::SetTime, "time_100");
    cache.observePacket(PacketIds::FullChunkData, "chunk_A");
    cache.observePacket(PacketIds::FullChunkData, "chunk_A");
    cache.observePacket(PacketIds::SubChunkPacket, makeSingleEntrySubChunkPacket(0, 4, 0, "\x09\x00\x01\x02"));
    EXPECT_EQ(cache.configCount(), 2u);
    EXPECT_TRUE(cache.hasSetTime());
    EXPECT_EQ(cache.fullChunkCount(), 1u);
    EXPECT_EQ(cache.subChunkCount(), 1u);

    cache.observePacket(PacketIds::ResourcePacksInfo, "rp_info_v2");
    EXPECT_EQ(cache.configCount(), 1u);
    EXPECT_EQ(cache.fullChunkCount(), 0u);
    EXPECT_EQ(cache.subChunkCount(), 0u);
}

TEST(ReplayPacketStreamerTest, FiltersInjectablePacketIdsBySnapshotFlag) {
    EXPECT_TRUE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::FullChunkData));
    EXPECT_TRUE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::SubChunkPacket));
    EXPECT_FALSE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/true));
    EXPECT_TRUE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/false));
    EXPECT_FALSE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::StartGame));
    EXPECT_FALSE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::Disconnect));
}

TEST(ReplayPacketStreamerTest, StreamsSeededArchiveAndDeduplicatesSubChunkWaves) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive       fakeZip;
    ScopedFakeZipArchive scopedZip(fakeZip);

    PassiveWorldCache cache;
    cache.observePacket(PacketIds::ResourcePacksInfo, "rp_info_v2");
    cache.observePacket(PacketIds::StartGame, "start_game_v2");
    cache.observePacket(PacketIds::FullChunkData, "chunk_B");
    cache.observePacket(PacketIds::SubChunkPacket, makeSingleEntrySubChunkPacket(0, 4, 0, "\x09\x00\x01\x02"));

    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.x             = 12.5f;
    ctx.y             = 70.0f;
    ctx.z             = -8.25f;
    ctx.yaw           = 45.0f;
    ctx.pitch         = -10.0f;
    ctx.fov           = 75.0f;
    ctx.dimensionName = "overworld";

    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "InMemoryStream",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        ctx
    );
    auto seededSnapshot = cache.collectSnapshot();
    for (auto& cfg : seededSnapshot.configurationPackets) {
        writer.recordPacket(cfg.packetId, std::move(cfg.payload));
    }
    for (auto& chunk : seededSnapshot.chunkPackets) {
        writer.recordPacket(chunk.packetId, std::move(chunk.payload));
    }
    for (auto& pkt : seededSnapshot.snapshotGamePackets) {
        writer.recordSnapshotPacket(pkt.packetId, std::move(pkt.payload));
    }
    EXPECT_EQ(seededSnapshot.configurationPackets.size(), 2u);
    EXPECT_EQ(seededSnapshot.fullChunkCount, 1u);
    EXPECT_EQ(seededSnapshot.subChunkCount, 1u);

    MinimalAddPlayerSpec localSpec;
    localSpec.x    = 12.5f;
    localSpec.y    = 70.0f;
    localSpec.z    = -8.25f;
    localSpec.name = "Recorder";
    writer.recordCreateLocalPlayer(encodeMinimalAddPlayer(localSpec));
    writer.recordPacket(PacketIds::SetTime, "set_time_1");
    writer.recordTick();
    writer.recordTick();

    std::filesystem::path const archivePath("memory/streamer_test.playback");
    std::string                 err;
    ASSERT_TRUE(writer.finishAndSave(fakeZip, archivePath, &err));

    FakeGameRuntime      runtime;
    ReplayPacketStreamer streamer;
    streamer.setTargetGameVersion("1.26.60");
    ASSERT_TRUE(streamer.openArchive(archivePath, &err));
    EXPECT_TRUE(streamer.isOpen());
    EXPECT_EQ(streamer.totalTicks(), 2);
    ASSERT_TRUE(streamer.primeInitialSnapshot(0, &err));
    EXPECT_EQ(streamer.indexedSubChunkCount(), 1u);

    streamer.dispatchInjectBatch(runtime, true);
    bool sawFullChunk = false;
    for (auto const& [pid, payload] : runtime.injectedPackets) {
        (void)payload;
        if (pid == PacketIds::FullChunkData) {
            sawFullChunk = true;
        }
    }
    EXPECT_TRUE(sawFullChunk);

    std::string const subReq = makeSubChunkRequestPacket(
        0,
        0,
        4,
        0,
        {
            SubChunkRequestOffset{0, 0, 0},
            SubChunkRequestOffset{1, 0, 0},
    }
    );
    streamer.tickSubChunkWaves(0.1f, 1, std::span<std::string const>(&subReq, 1));
    // Duplicate SubChunkRequestPacket must be ignored (once-per-subchunk guarantee).
    streamer.tickSubChunkWaves(0.1f, 2, std::span<std::string const>(&subReq, 1));
    EXPECT_EQ(streamer.pendingSubChunkCount(), 1u);
    EXPECT_EQ(streamer.subChunkWaveCount(), 1);

    streamer.dispatchInjectBatch(runtime, true);
    std::size_t subChunkResponses = 0;
    std::string subChunkReply;
    for (auto const& [pid, payload] : runtime.injectedPackets) {
        if (pid == PacketIds::SubChunkPacket) {
            ++subChunkResponses;
            subChunkReply = payload;
        }
    }
    EXPECT_EQ(subChunkResponses, 1u);
    std::vector<IndexedSubChunkEntry> replyEntries;
    ASSERT_TRUE(parseSubChunkPacketEntries(subChunkReply, replyEntries));
    ASSERT_EQ(replyEntries.size(), 2u);
    EXPECT_TRUE((replyEntries[0].coord == SubChunkCoord{0, 0, 4, 0}));
    EXPECT_EQ(static_cast<uint8_t>(replyEntries[0].rawTailAfterOffset[0]), 1u);
    EXPECT_TRUE((replyEntries[1].coord == SubChunkCoord{0, 1, 4, 0}));
    EXPECT_EQ(replyEntries[1].rawTailAfterOffset, std::string("\x06\x00\x00\x00\x00\x00\x00", 7));

    EXPECT_EQ(streamer.stepTicks(1, false, 2), 1);
    EXPECT_EQ(streamer.appliedTick(), 1);
    ASSERT_TRUE(streamer.seekToTick(2, 2, &err));
    EXPECT_EQ(streamer.appliedTick(), 2);
    EXPECT_FALSE(streamer.replayPlayers().empty());
    EXPECT_FALSE(streamer.snapshotWorldEntities().empty());
    streamer.close();
    EXPECT_FALSE(streamer.isOpen());
}

TEST(ReplayPacketStreamerTest, TeleportsLegacyOriginAddPlayerAndDeliversUnparseableSubChunkOnce) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive       fakeZip;
    ScopedFakeZipArchive scopedZip(fakeZip);

    PlaybackArchiveWriter       legacyWriter;
    PlaybackArchiveWriteOptions legacyOpts;
    legacyOpts.displayName     = "LegacyOriginPose";
    legacyOpts.gameVersion     = "26.60";
    legacyOpts.protocolVersion = 944;
    PlaybackSnapshotContext legacyCtx{};
    legacyCtx.x = -526.24f;
    legacyCtx.y = 64.62f;
    legacyCtx.z = -125.23f;
    legacyWriter.begin(legacyOpts, legacyCtx);

    MinimalAddPlayerSpec originSpec{};
    originSpec.x = 0.0f;
    originSpec.y = 70.38f;
    originSpec.z = 0.0f;
    legacyWriter.recordCreateLocalPlayer(encodeMinimalAddPlayer(originSpec));
    legacyWriter.recordPacket(PacketIds::SubChunkPacket, "unparseable_legacy_subchunk");
    legacyWriter.recordTick();

    std::filesystem::path const legacyPath("memory/legacy_origin.playback");
    std::string                 err;
    ASSERT_TRUE(legacyWriter.finishAndSave(fakeZip, legacyPath, &err));

    ReplayPacketStreamer legacyStreamer;
    ASSERT_TRUE(legacyStreamer.openArchive(legacyPath, &err));
    ASSERT_TRUE(legacyStreamer.primeInitialSnapshot(0, &err));
    EXPECT_EQ(legacyStreamer.indexedSubChunkCount(), 0u);

    auto const legacyBatch        = legacyStreamer.popNextInjectBatch();
    bool       sawOriginAddPlayer = false;
    bool       sawTeleportMove    = false;
    for (auto const& pkt : legacyBatch) {
        if (pkt.packetId == PacketIds::AddPlayer) {
            sawOriginAddPlayer = true;
        }
        if (pkt.packetId == PacketIds::MovePlayer) {
            sawTeleportMove = true;
        }
    }
    EXPECT_TRUE(sawOriginAddPlayer);
    EXPECT_TRUE(sawTeleportMove);

    // Unparseable SubChunk fallback waits >= 1.5s and dispatches once.
    legacyStreamer.tickSubChunkWaves(0.5f, 1);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    legacyStreamer.tickSubChunkWaves(1.0f, 1);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    legacyStreamer.tickSubChunkWaves(0.6f, 1);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 1u);
    (void)legacyStreamer.popNextInjectBatch();
    legacyStreamer.tickSubChunkWaves(2.0f, 5);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    legacyStreamer.close();
}

// Manual ResourcePacksInfo: mode 0, four flags, empty template PackIdVersion, then the pack count.
[[nodiscard]] std::string makeResourcePacksInfoPayload(uint32_t packCount) {
    ByteBuffer buf;
    buf.writeByte(0u);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.write(std::string(16, '\0').data(), 16);
    buf.writeUnsignedInt(0u);
    buf.writeUnsignedInt(0u);
    buf.writeUnsignedInt(0u);
    buf.writeByte(0u);
    buf.writeUnsignedVarInt(packCount);
    return std::move(buf.mBuffer);
}

[[nodiscard]] std::string makeResourcePackStackPayload(uint32_t packCount) {
    ByteBuffer buf;
    buf.writeUnsignedVarInt(packCount);
    return std::move(buf.mBuffer);
}

class PackStatusReplayBackend final : public ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override {
        world.active = true;
        world.joined = true;
        world.ready  = true;
        return true;
    }

    void leaveReplayWorld() override { world = {}; }

    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}

    ports::ReplayWorldState world{};
};

[[nodiscard]] bool startArchiveWithPackPackets(
    ReplayEngine&         engine,
    FakeZipArchive&       zip,
    std::filesystem::path path,
    std::string           infoPayload,
    std::string           stackPayload,
    std::string*          error
) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "PackStatus",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
        },
        PlaybackSnapshotContext{}
    );
    if (!infoPayload.empty()) {
        writer.recordPacket(PacketIds::ResourcePacksInfo, std::move(infoPayload));
    }
    if (!stackPayload.empty()) {
        writer.recordPacket(PacketIds::ResourcePackStack, std::move(stackPayload));
    }
    writer.recordTick();
    return writer.finishAndSave(zip, path, error) && engine.start(path);
}

TEST(ReplayEngineTest, ReportsServerResourcePacksFromArchivePackets) {
    FakePlatformHost host;
    host.gameVersion                                  = "1.26.60";
    host.protocolVersion                              = 944;
    host.hostConfig.replay.disableServerResourcePacks = true;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive          zip;
    ScopedFakeZipArchive    scopedZip(zip);
    PackStatusReplayBackend backend;

    {
        ReplayEngine engine(backend);
        std::string  err;
        ASSERT_TRUE(startArchiveWithPackPackets(engine, zip, "memory/no_packs.playback", {}, {}, &err)) << err;
        EXPECT_FALSE(engine.replayHasServerResourcePacks());
        EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayEngine engine(backend);
        std::string  err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            zip,
            "memory/empty_packs.playback",
            makeResourcePacksInfoPayload(0),
            makeResourcePackStackPayload(0),
            &err
        )) << err;
        EXPECT_FALSE(engine.replayHasServerResourcePacks());
        EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayEngine engine(backend);
        std::string  err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            zip,
            "memory/info_packs.playback",
            makeResourcePacksInfoPayload(1),
            {},
            &err
        )) << err;
        EXPECT_TRUE(engine.replayHasServerResourcePacks());
        EXPECT_TRUE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayEngine engine(backend);
        std::string  err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            zip,
            "memory/stack_packs.playback",
            makeResourcePacksInfoPayload(0),
            makeResourcePackStackPayload(2),
            &err
        )) << err;
        EXPECT_TRUE(engine.replayHasServerResourcePacks());
        EXPECT_TRUE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    host.hostConfig.replay.disableServerResourcePacks = false;
    {
        ReplayEngine engine(backend);
        std::string  err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            zip,
            "memory/packs_enabled.playback",
            makeResourcePacksInfoPayload(1),
            {},
            &err
        )) << err;
        EXPECT_TRUE(engine.replayHasServerResourcePacks());
        EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }
}

// --- ReplayReloadState tests ---

TEST(ReplayReloadStateTest, EvaluatesBlockingScreenStartMenuAndTimeouts) {
    {
        PendingReloadInputs in;
        in.showingBlockingScreen = true;
        in.onStartMenu           = false;
        in.startMenuOnStack      = true;
        in.elapsedMs             = 20000;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);
    }

    {
        PendingReloadInputs in;
        in.onStartMenu       = false;
        in.startMenuOnStack  = true;
        in.scheduledPopCount = 0;
        in.popRateLimited    = false;
        in.elapsedMs         = 100;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::PopToStartMenu);

        in.popRateLimited = true;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);

        in.popRateLimited    = false;
        in.scheduledPopCount = 1;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);

        in.scheduledPopCount = 0;
        in.startMenuOnStack  = false;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);
    }

    {
        PendingReloadInputs in;
        in.onStartMenu       = true;
        in.startMenuOnStack  = true;
        in.scheduledPopCount = 0;
        in.screenModelReady  = false;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);

        in.screenModelReady  = true;
        in.scheduledPopCount = 1;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::Wait);

        in.scheduledPopCount = 0;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::StartReplay);

        in.popRateLimited = true;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::StartReplay);
    }

    {
        PendingReloadInputs in;
        in.onStartMenu      = false;
        in.startMenuOnStack = true;
        in.elapsedMs        = kPendingReloadTimeoutMs - 1;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::PopToStartMenu);

        in.elapsedMs = kPendingReloadTimeoutMs;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::AbortTimeout);

        in.onStartMenu      = true;
        in.screenModelReady = true;
        in.elapsedMs        = kPendingReloadTimeoutMs + 1;
        EXPECT_EQ(evaluatePendingReload(in), PendingReloadAction::AbortTimeout);
    }
}

// --- GameRuntimeReplayBackend tests ---

TEST(GameRuntimeReplayBackendTest, StreamsSnapshotsEntityMovesAndSubChunkWaves) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch  = true;
    runtime.caps.packetReplay = true;
    runtime.inWorld           = true;

    GameRuntimeReplayBackend backend(runtime);

    ReplayWorldSpec spec{};
    spec.levelName        = "Backend Push Test";
    spec.useVoidGenerator = true;
    spec.platformId       = 7;

    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    EXPECT_TRUE(backend.streamer().hasActiveStream());

    PlaybackSnapshotContext ctx{};
    ctx.dimensionId   = 0;
    ctx.x             = 12.5f;
    ctx.y             = 70.0f;
    ctx.z             = -8.25f;
    ctx.yaw           = 45.0f;
    ctx.pitch         = -10.0f;
    ctx.fov           = 75.0f;
    ctx.dimensionName = "overworld";

    MinimalAddPlayerSpec localSpec;
    localSpec.x    = 12.5f;
    localSpec.y    = 70.0f;
    localSpec.z    = -8.25f;
    localSpec.name = "Recorder";

    backend.beginSnapshot(0, ctx);
    backend.applyLocalPlayerPayload(encodeMinimalAddPlayer(localSpec));
    backend.applyGamePacket(PacketIds::SubChunkPacket, makeSingleEntrySubChunkPacket(0, 4, 0, "\x09\x00\x01\x02"));
    backend.endSnapshot(0);

    EXPECT_GT(backend.streamer().pendingNormalCount(), 0u);
    EXPECT_EQ(backend.streamer().deferredSnapshotSubChunkCount(), 1u);

    backend.clearPendingDispatches();
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 0u);

    // Apply entity moves for both the recorded player and a spawned mob.
    std::array<EntityMoveSample, 2> const moves{
        {
         EntityMoveSample{
                .actorUniqueId = kRecordedPlayerUniqueId,
                .x             = 15.0f,
                .y             = 71.0f,
                .z             = -6.0f,
                .pitch         = 0.0f,
                .yaw           = 90.0f,
                .headYaw       = 90.0f,
                .onGround      = true,
            }, EntityMoveSample{
                .actorUniqueId = 9001,
                .x             = 20.0f,
                .y             = 70.0f,
                .z             = -4.0f,
                .pitch         = 0.0f,
                .yaw           = 180.0f,
                .headYaw       = 180.0f,
                .onGround      = true,
            }, }
    };
    backend.applyEntityMoves(moves);
    EXPECT_GT(backend.streamer().pendingNormalCount(), 0u);

    backend.clearPendingDispatches();

    // Bulk seek mode drops transient sound packets; normal mode allows them.
    constexpr uint16_t kPlaySoundPacketId = 86;
    backend.setBulkSeekMode(true);
    backend.applyGamePacket(kPlaySoundPacketId, "sound_drop");
    backend.applyGamePacket(PacketIds::LevelSoundEvent, "level_sound_drop");
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 0u);

    backend.setBulkSeekMode(false);
    backend.applyGamePacket(kPlaySoundPacketId, "sound_keep");
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 1u);

    backend.leaveReplayWorld();
    EXPECT_FALSE(backend.streamer().hasActiveStream());
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 0u);
}

TEST(GameRuntimeReplayBackendTest, ClearsTrackedObjectivesBeforeNextSnapshot) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch  = true;
    runtime.caps.packetReplay = true;
    runtime.inWorld           = true;

    GameRuntimeReplayBackend backend(runtime);

    ReplayWorldSpec spec{};
    spec.levelName        = "Scoreboard Tracker Test";
    spec.useVoidGenerator = true;

    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));

    auto makeSetDisplayObjective = [](std::string_view displaySlot, std::string_view objectiveName) {
        ByteBuffer buf;
        buf.writeString(displaySlot);
        buf.writeString(objectiveName);
        return std::move(buf.mBuffer);
    };

    PlaybackSnapshotContext ctx{};
    ctx.dimensionId = 0;

    // Track two objectives across snapshot and live packets, then remove one before the next snapshot.
    backend.beginSnapshot(0, ctx);
    backend.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objAlpha"));
    backend.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("list", "objBeta"));
    backend.endSnapshot(0);
    backend.applyGamePacket(PacketIds::RemoveObjective, playback::core::protocol::encodeRemoveObjective("objAlpha"));

    backend.clearPendingDispatches();
    runtime.injectedPackets.clear();

    // Starting the next snapshot must emit RemoveObjective for the surviving objective before new snapshot packets.
    backend.beginSnapshot(1, ctx);
    backend.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objGamma"));
    backend.endSnapshot(1);

    backend.streamer().dispatchInjectBatch(runtime, true);

    ASSERT_EQ(runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(runtime.injectedPackets[0].first, PacketIds::RemoveObjective);
    EXPECT_EQ(
        playback::core::protocol::parseRemoveObjectiveName(runtime.injectedPackets[0].second),
        std::optional<std::string>{"objBeta"}
    );
    EXPECT_EQ(runtime.injectedPackets[1].first, PacketIds::SetDisplayObjective);
    auto const secondHeader =
        playback::core::protocol::parseSetDisplayObjectiveHeader(runtime.injectedPackets[1].second);
    ASSERT_TRUE(secondHeader.has_value());
    EXPECT_EQ(secondHeader->objectiveName, "objGamma");

    // Leaving the replay world clears tracked objectives so a fresh session emits no stale removals.
    backend.leaveReplayWorld();
    runtime.injectedPackets.clear();

    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    backend.beginSnapshot(0, ctx);
    backend.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objDelta"));
    backend.endSnapshot(0);

    backend.streamer().dispatchInjectBatch(runtime, true);

    ASSERT_EQ(runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(runtime.injectedPackets[0].first, PacketIds::SetDisplayObjective);
    auto const freshHeader =
        playback::core::protocol::parseSetDisplayObjectiveHeader(runtime.injectedPackets[0].second);
    ASSERT_TRUE(freshHeader.has_value());
    EXPECT_EQ(freshHeader->objectiveName, "objDelta");

    backend.leaveReplayWorld();
}

// --- Export dispatch contract ---

class CountingReplayBackend final : public ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override { return true; }
    void               leaveReplayWorld() override {}
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return {}; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}

    void beginSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const&) override {
        ++snapshotCount;
        lastSnapshotChunk = chunkIndex;
    }
    void onTickAdvanced(int32_t currentTick, bool) override { lastTick = currentTick; }

    int     snapshotCount{0};
    int32_t lastSnapshotChunk{-1};
    int32_t lastTick{-1};
};

// Writes a one-chunk archive whose ticks sit past the snapshot, so a plain forward seek is InPlaceForward.
[[nodiscard]] bool writeForwardSeekArchive(FakeZipArchive& zip, std::filesystem::path const& path, std::string* error) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "ExportSeek",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        PlaybackSnapshotContext{}
    );
    writer.recordPacket(PacketIds::SetTime, "tick-marker");
    writer.recordTick();
    writer.recordTick();
    writer.recordTick();
    writer.recordTick();
    return writer.finishAndSave(zip, path, error);
}

// Two recorded-player moves, at the tick that lands on 1 and the tick that lands on 2.
[[nodiscard]] bool
writeRecordedPlayerMotionArchive(FakeZipArchive& zip, std::filesystem::path const& path, std::string* error) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "RecordedMotion",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        PlaybackSnapshotContext{
            .x         = 100.0f,
            .y         = 80.0f,
            .z         = 0.0f,
            .yaw       = 180.0f,
            .pitch     = 0.0f,
            .fov       = 70.0f,
            .hasView   = true,
            .viewX     = 100.0f,
            .viewY     = 80.0f,
            .viewZ     = 0.0f,
            .viewYaw   = 180.0f,
            .viewPitch = 0.0f,
        }
    );
    EntityMoveSample const first{
        .actorUniqueId = kRecordedPlayerUniqueId,
        .x             = 0.0f,
        .y             = 64.0f,
        .z             = 0.0f,
        .pitch         = 0.0f,
        .yaw           = 0.0f,
        .headYaw       = 0.0f,
        .bodyYaw       = 0.0f,
        .onGround      = true,
        .isPlayer      = true,
    };
    EntityMoveSample const second{
        .actorUniqueId = kRecordedPlayerUniqueId,
        .x             = 10.0f,
        .y             = 64.0f,
        .z             = 0.0f,
        .pitch         = 0.0f,
        .yaw           = 90.0f,
        .headYaw       = 90.0f,
        .bodyYaw       = 90.0f,
        .onGround      = true,
        .isPlayer      = true,
    };
    writer.recordMoveEntities(std::span{&first, 1});
    writer.recordTick();
    writer.recordMoveEntities(std::span{&second, 1});
    writer.recordTick();
    writer.recordTick();
    return writer.finishAndSave(zip, path, error);
}

TEST(ReplayArchiveDispatchTest, SubTickTimeInterpolatesBetweenRecordedPoses) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(zip, "memory/recorded_motion.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_motion.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(2, backend, false, &err)) << err;

    // ReplaySession.cpp:916 — pose history spans [appliedTick - 1, appliedTick], and
    // ReplayPlaybackClock.cpp:117 samples appliedTick - 1 plus the partial. After two steps the
    // applied tick is 2, so the open interval is [1, 2] and a half partial is {3, 2}.
    auto const midway = dispatch.sampleEntityAnchor(ReplaySampleTime{3, 2}, {});
    ASSERT_TRUE(midway.has_value());
    EXPECT_NEAR(midway->x, 5.0f, 1e-3f);
    EXPECT_NEAR(midway->yaw, 45.0f, 1e-2f);
    EXPECT_NEAR(midway->y, 64.0f, 1e-3f);
}

TEST(ReplayArchiveDispatchTest, SeekClearsPoseHistory) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(zip, "memory/recorded_seek.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_seek.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(2, backend, false, &err)) << err;
    auto const beforeSeek = dispatch.sampleEntityAnchor(ReplaySampleTime{3, 2}, {});
    ASSERT_TRUE(beforeSeek.has_value());
    EXPECT_NEAR(beforeSeek->x, 5.0f, 1e-3f);

    // ReplaySession.cpp:1446 clears the interpolator at the start of a real seek. The reload then
    // reseeds from the snapshot (ReplaySessionWorld.cpp:473) and the one-tick catch-up commits it,
    // so the pre-seek [1, 2] blend cannot survive and the landing sample is the snapshot view.
    ASSERT_TRUE(dispatch.seekToTick(1, backend, &err)) << err;
    auto const afterSeek = dispatch.sampleEntityAnchor(ReplaySampleTime{1, 2}, {});
    ASSERT_TRUE(afterSeek.has_value());
    // ReplaySession.cpp:1495 fast-forwards a forward seek in the same chunk. The snapshot view stays the
    // previous sample and the landing tick has none, so the half partial is halfway from that view to the move.
    EXPECT_NEAR(afterSeek->x, 75.0f, 1e-3f);
    EXPECT_NEAR(afterSeek->yaw, 135.0f, 1e-2f);
    EXPECT_GT(std::abs(afterSeek->x - beforeSeek->x), 1.0f);
}

TEST(ReplayArchiveDispatchTest, EmptyHistoryFallsBackToLatestPose) {
    FakeZipArchive        zip;
    std::string           err;
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "LatestOnly",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        PlaybackSnapshotContext{
            .x         = 4.0f,
            .y         = 70.0f,
            .z         = -2.0f,
            .yaw       = 15.0f,
            .pitch     = -5.0f,
            .fov       = 80.0f,
            .hasView   = true,
            .viewX     = 4.0f,
            .viewY     = 70.0f,
            .viewZ     = -2.0f,
            .viewYaw   = 15.0f,
            .viewPitch = -5.0f,
        }
    );
    writer.recordTick();
    ASSERT_TRUE(writer.finishAndSave(zip, "memory/latest_only.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/latest_only.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    auto const seeded = dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {});
    ASSERT_TRUE(seeded.has_value());
    EXPECT_FLOAT_EQ(seeded->x, 4.0f);

    // ReplaySession.cpp:545 clears the interpolator when a replay stops, and ReplaySession.cpp:675
    // returns the stored fallback when that history has no entry for the subject. A second sample of
    // the same time must still resolve, from the latest pose rather than the history.
    dispatch.close();
    auto const fallback = dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {});
    ASSERT_TRUE(fallback.has_value());
    EXPECT_FLOAT_EQ(fallback->x, 4.0f);
    EXPECT_FLOAT_EQ(fallback->y, 70.0f);
    EXPECT_FLOAT_EQ(fallback->z, -2.0f);
    EXPECT_FLOAT_EQ(fallback->fov, 80.0f);
}

TEST(ReplayEngineTest, SampleRecordedPlayerViewInterpolatesBetweenTicks) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive       zip;
    ScopedFakeZipArchive scopedZip(zip);
    std::string          err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(zip, "memory/engine_recorded_view.playback", &err)) << err;

    PackStatusReplayBackend backend;
    ReplayEngine            engine(backend);
    ASSERT_TRUE(engine.start("memory/engine_recorded_view.playback")) << "start failed";
    // ReplayClock.cpp:139-140: one tick is 1/20 s at speed 1, so 0.075 s lands on tick 1 with a half partial.
    // ReplaySession.cpp:916 and ReplayPlaybackClock.cpp:117 then sample appliedTick - 1 plus that partial,
    // which is the open [1, 2] interval the dispatch blends (replay_engine_core_test.cpp:1346).
    engine.tickFrame(0.075f);

    auto const time = engine.getEntityRenderSampleTime();
    ASSERT_TRUE(time.has_value());
    auto const view = engine.sampleRecordedPlayerView(*time);
    ASSERT_TRUE(view.has_value());
    // entitySample trails one tick (ReplayPlaybackClock.cpp:117), so 0.075 s is the open [0, 1] interval.
    // Stage 1 (EntityPoseInterpolation.cpp:434, 124): the committed interval blends the snapshot seed
    // (100, 80, yaw 180) into the tick-1 move (0, 64, yaw 0) at half, giving (50, 72, yaw 90).
    // Stage 2 (EntityPoseInterpolation.cpp:180-183, 533-538): the camera interval fades that pose toward
    // the snapshot view (100, 80, yaw 180) at viewWeight 0.5, so the sample is (75, 76, yaw 135).
    EXPECT_NEAR(view->x, 75.0f, 1e-3f);
    EXPECT_NEAR(view->y, 76.0f, 1e-3f);
    EXPECT_NEAR(view->z, 0.0f, 1e-3f);
    EXPECT_NEAR(view->yaw, 135.0f, 1e-2f);
    EXPECT_NEAR(view->pitch, 0.0f, 1e-3f);
    // RecordedPlayerView.cpp:23 falls back to 70 when the tick has no usable recorded FOV.
    EXPECT_FLOAT_EQ(view->fov, 70.0f);
    engine.requestStop();
}

TEST(ReplayEngineTest, SampleRecordedPlayerViewEmptyWithoutRecordedPose) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive        zip;
    ScopedFakeZipArchive  scopedZip(zip);
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "NoPose",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        PlaybackSnapshotContext{}
    );
    writer.recordTick();
    writer.recordTick();
    std::string err;
    ASSERT_TRUE(writer.finishAndSave(zip, "memory/engine_no_pose.playback", &err)) << err;

    PackStatusReplayBackend backend;
    ReplayEngine            engine(backend);
    ASSERT_TRUE(engine.start("memory/engine_no_pose.playback")) << "start failed";
    engine.tickFrame(0.075f);

    auto const time = engine.getEntityRenderSampleTime();
    ASSERT_TRUE(time.has_value());
    // FirstPersonView.cpp:22 and RecordedPlayerView.cpp:9 return nullopt when the subject has no pose.
    // sampleEntityAnchor falls back to the latest pose when the history has no sample at this time.
    EXPECT_TRUE(engine.sampleRecordedPlayerView(*time).has_value());
    engine.requestStop();
}

TEST(ReplayArchiveDispatchTest, TimeBeforeFirstSampleClampsToSeed) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(zip, "memory/recorded_before.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_before.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;

    // EntityPoseInterpolation.cpp:99 returns the interval's previous sample when time is at or before it.
    // The snapshot view is still pending, so the time is ignored and that seeded view is returned.
    auto const before = dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {});
    ASSERT_TRUE(before.has_value());
    EXPECT_NEAR(before->x, 100.0f, 1e-3f);
    EXPECT_NEAR(before->y, 80.0f, 1e-3f);
    EXPECT_NEAR(before->yaw, 180.0f, 1e-2f);
}

TEST(ReplayArchiveDispatchTest, ForceSnapshotRebuildsWhereDefaultSeekStepsForward) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeForwardSeekArchive(zip, "memory/export_seek.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, "memory/export_seek.playback", "1.26.60", 944, &err)) << err;
    EXPECT_FALSE(dispatch.readersExhausted());

    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 1);
    EXPECT_EQ(backend.snapshotCount, 1);

    // Same tick, already loaded: a plain seek is a no-op, a forced one rebuilds the snapshot.
    ASSERT_TRUE(dispatch.seekToTick(1, backend, &err)) << err;
    EXPECT_EQ(backend.snapshotCount, 1);
    ASSERT_TRUE(dispatch.seekToTick(1, backend, ReplayArchiveDispatch::SeekOptions{.forceSnapshot = true}, &err))
        << err;
    EXPECT_EQ(backend.snapshotCount, 2);
    EXPECT_EQ(backend.lastSnapshotChunk, 0);
    EXPECT_EQ(dispatch.currentTick(), 1);

    // Forward within the chunk: the default steps in place, the forced seek reloads and catches up.
    ASSERT_TRUE(dispatch.seekToTick(3, backend, &err)) << err;
    EXPECT_EQ(backend.snapshotCount, 2);
    EXPECT_EQ(dispatch.currentTick(), 3);
    // The callback reports the cursor after the tick, matching the session tick after onNextTick.
    EXPECT_EQ(backend.lastTick, 3);

    ASSERT_TRUE(dispatch.seekToTick(1, backend, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 2);
    ASSERT_TRUE(dispatch.seekToTick(4, backend, ReplayArchiveDispatch::SeekOptions{.forceSnapshot = true}, &err))
        << err;
    EXPECT_EQ(backend.snapshotCount, 4);
    EXPECT_EQ(dispatch.currentTick(), 4);
    // The reloaded snapshot occupies tick 0, and the catch-up cursor stops on the landing tick.
    EXPECT_EQ(backend.lastTick, 4);
    EXPECT_TRUE(dispatch.readersExhausted());

    dispatch.close();
    EXPECT_FALSE(dispatch.readersExhausted());
}

TEST(ReplayBackendExportContractTest, ReportsSettledOnlyWhenBothQueuesDrain) {
    PackStatusReplayBackend const defaults;
    EXPECT_TRUE(defaults.isReplaySettled());
    EXPECT_FALSE(defaults.replayReadersExhausted());

    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend(runtime);
    EXPECT_TRUE(backend.isReplaySettled());
    EXPECT_FALSE(backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(backend.replayReadersExhausted());

    backend.applyGamePacket(PacketIds::SetTime, "pending");
    EXPECT_FALSE(backend.isReplaySettled());
    backend.clearPendingDispatches();
    EXPECT_TRUE(backend.isReplaySettled());

    keyframe::CameraRenderState const pose{1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 0.0f, 60.0f};
    backend.moveExportObserver(pose);
    backend.onExportTimeline(true);
    ASSERT_TRUE(runtime.cameraOverride.has_value());
    EXPECT_FLOAT_EQ(runtime.cameraOverride->x, 1.0f);
    EXPECT_FLOAT_EQ(runtime.cameraOverride->fov, 60.0f);
    EXPECT_EQ(runtime.cameraOverrideCalls, 1);
}

class SpawnCaptureReplayBackend final : public ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const& entered, std::string*) override {
        spec         = entered;
        world.active = true;
        world.joined = true;
        world.ready  = true;
        return true;
    }

    void                                  leaveReplayWorld() override { world = {}; }
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}
    void setObserverPose(keyframe::CameraRenderState const& entered) override { observer = entered; }

    ReplayWorldSpec                            spec{};
    ports::ReplayWorldState                    world{};
    std::optional<keyframe::CameraRenderState> observer;
};

[[nodiscard]] bool startSpawnArchive(
    ReplayEngine&                     engine,
    FakeZipArchive&                   zip,
    std::filesystem::path const&      path,
    PlaybackSnapshotContext const&    context,
    std::span<EntityMoveSample const> moves,
    std::string*                      error
) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "SpawnBlock",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        context
    );
    if (!moves.empty()) {
        writer.recordMoveEntities(moves);
    }
    writer.recordTick();
    writer.recordTick();
    return writer.finishAndSave(zip, path, error) && engine.start(path);
}

TEST(ReplayEngineTest, SpawnBlockUsesFloorOfRecordedPosition) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    // BlockPos(Vec3) floors toward -inf. 0.5 stays in block 0; -0.5 belongs to block -1, not 0.
    PlaybackSnapshotContext positive{};
    positive.x       = 0.5f;
    positive.y       = 64.5f;
    positive.z       = 0.5f;
    positive.hasView = true;
    positive.viewX   = 0.5f;
    positive.viewY   = 66.12f;
    positive.viewZ   = 0.5f;

    SpawnCaptureReplayBackend positiveBackend;
    ReplayEngine              positiveEngine(positiveBackend);
    std::string               err;
    ASSERT_TRUE(startSpawnArchive(positiveEngine, zip, "memory/spawn_positive.playback", positive, {}, &err)) << err;
    EXPECT_EQ(positiveBackend.spec.spawnX, 0);
    EXPECT_EQ(positiveBackend.spec.spawnZ, 0);
    // initialCameraPose returns the recorded view when hasView is set, so the spawn floors that view.
    EXPECT_EQ(positiveBackend.spec.spawnY, 66);
    positiveEngine.requestStop();

    PlaybackSnapshotContext negative{};
    negative.x       = -0.5f;
    negative.y       = 64.0f;
    negative.z       = -1.1f;
    negative.hasView = true;
    negative.viewX   = -0.5f;
    negative.viewY   = 65.62f;
    negative.viewZ   = -1.1f;

    SpawnCaptureReplayBackend negativeBackend;
    ReplayEngine              negativeEngine(negativeBackend);
    ASSERT_TRUE(startSpawnArchive(negativeEngine, zip, "memory/spawn_negative.playback", negative, {}, &err)) << err;
    EXPECT_EQ(negativeBackend.spec.spawnX, -1);
    EXPECT_EQ(negativeBackend.spec.spawnZ, -2);
    negativeEngine.requestStop();
}

TEST(ReplayEngineTest, SpawnYUsesSnapshotHeightRange) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    PlaybackSnapshotContext context{};
    context.x                  = 8.2f;
    context.y                  = 400.0f;
    context.z                  = 3.2f;
    context.hasView            = true;
    context.viewX              = 8.2f;
    context.viewY              = 80.0f;
    context.viewZ              = 3.2f;
    context.dimensionMinHeight = -64;
    context.dimensionMaxHeight = 320;

    SpawnCaptureReplayBackend backend;
    ReplayEngine              engine(backend);
    std::string               err;
    ASSERT_TRUE(startSpawnArchive(engine, zip, "memory/spawn_range.playback", context, {}, &err)) << err;
    // The snapshot range replaces the historical 300 ceiling. 400 floors into block 320.
    // The view is inside the range, so the spawn floors the view rather than the position above the range.
    EXPECT_EQ(backend.spec.spawnY, 80);
    EXPECT_EQ(backend.spec.spawnX, 8);
    engine.requestStop();

    // An unset range is not a dimension. The historical 300 ceiling stays.
    PlaybackSnapshotContext unrecorded = context;
    unrecorded.dimensionMinHeight      = 0;
    unrecorded.dimensionMaxHeight      = 0;
    SpawnCaptureReplayBackend unrecordedBackend;
    ReplayEngine              unrecordedEngine(unrecordedBackend);
    ASSERT_TRUE(startSpawnArchive(unrecordedEngine, zip, "memory/spawn_unrecorded.playback", unrecorded, {}, &err))
        << err;
    EXPECT_EQ(unrecordedBackend.spec.spawnY, 80);
    unrecordedEngine.requestStop();
}

TEST(ReplayEngineTest, FreeCameraStaysAtInitialSeedWhenAnchorAppearsLater) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    // No view and a placeholder position: the initial seed has no usable anchor.
    PlaybackSnapshotContext context{};
    context.y                  = 32769.6f;
    context.hasView            = false;
    context.dimensionMinHeight = -64;
    context.dimensionMaxHeight = 320;

    EntityMoveSample const move{
        .actorUniqueId = kRecordedPlayerUniqueId,
        .x             = 40.0f,
        .y             = 70.0f,
        .z             = -12.0f,
        .pitch         = 5.0f,
        .yaw           = 90.0f,
        .headYaw       = 90.0f,
        .bodyYaw       = 90.0f,
        .onGround      = true,
        .isPlayer      = true,
    };

    SpawnCaptureReplayBackend backend;
    ReplayEngine              engine(backend);
    std::string               err;
    ASSERT_TRUE(startSpawnArchive(engine, zip, "memory/anchor_later.playback", context, std::span{&move, 1}, &err))
        << err;
    engine.tickFrame(0.075f);

    // PC does not re-seed the free camera when the anchor appears after open
    // (ReplaySessionObserver.cpp:1558 teleports only while following or after an explicit request).
    ASSERT_TRUE(backend.observer.has_value());
    EXPECT_NEAR(backend.observer->y, 73.62f, 1e-3f);
    EXPECT_NEAR(backend.observer->x, 0.0f, 1e-3f);
    engine.requestStop();
}

} // namespace
} // namespace playback::core::replay
