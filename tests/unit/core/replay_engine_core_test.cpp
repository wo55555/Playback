#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/PacketCodec.h"
#include "playback/state/editing/models/Track.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_replay_backend.h"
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
namespace PacketIds = playback::core::protocol::PacketIds;
using playback::core::protocol::formatUuidString;
using playback::core::protocol::kRecordedPlayerRuntimeId;
using playback::core::protocol::kRecordedPlayerUniqueId;
using playback::core::protocol::kSyntheticRecordedPlayerUuid;
using playback::core::recording::PassiveWorldCache;
using playback::testing::fakes::FakeGameRuntime;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::FakeZipArchive;
using playback::testing::fakes::ScopedFakePlatformHost;
using playback::testing::fakes::ScopedFakeZipArchive;
using ports::MinimalAddPlayerSpec;
using ports::SubChunkCoord;
using ports::SubChunkEntryData;
using ports::SubChunkRequestOffset;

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

[[nodiscard]] std::string makeActorSpawn(uint16_t packetId, int64_t uniqueId, uint64_t runtimeId) {
    ByteBuffer buf;
    buf.writeVarInt64(uniqueId);
    buf.writeUnsignedVarInt64(runtimeId);
    if (packetId == PacketIds::AddActor) {
        buf.writeString("minecraft:pig");
        buf.writeFloat(5.0f);
        buf.writeFloat(64.0f);
        buf.writeFloat(6.0f);
        for (int i = 0; i < 6; ++i) buf.writeFloat(0.0f);
    }
    return std::move(buf.mBuffer);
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
    roster.observePacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(aliceSpec), false);

    MinimalAddPlayerSpec recSpec;
    recSpec.uuid      = kSyntheticRecordedPlayerUuid;
    recSpec.name      = "Recorder";
    recSpec.runtimeId = kRecordedPlayerRuntimeId;
    recSpec.uniqueId  = kRecordedPlayerUniqueId;
    recSpec.x         = 1.0f;
    recSpec.y         = 70.0f;
    recSpec.z         = 2.0f;
    roster.observePacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(recSpec), true);

    roster.observePacket(PacketIds::AddActor, makeActorSpawn(PacketIds::AddActor, -3001, 6001));
}

// --- ReplayClock tests ---

TEST(ReplayClockTest, AdvancesPausesAtEndAndSamplesRenderTimes) {
    EXPECT_NEAR(ReplayClock::snapPlaybackSpeed(1.05f), 1.0f, 1e-3f);
    EXPECT_NEAR(ReplayClock::stepPlaybackSpeed(1.0f, 1), 2.0f, 1e-3f);
    EXPECT_NEAR(ReplayClock::stepPlaybackSpeed(1.0f, -1), 0.5f, 1e-3f);

    ReplayClock clock;
    clock.reset(10, false);
    auto const adv1 = clock.advanceFrame(0.15f);
    EXPECT_EQ(adv1.steps, 3);
    EXPECT_FALSE(adv1.reachedEnd);
    EXPECT_EQ(clock.currentTick(), 3);

    clock.setPaused(true);
    auto const advPaused = clock.advanceFrame(0.5f);
    EXPECT_EQ(advPaused.steps, 0);
    EXPECT_EQ(clock.currentTick(), 3);

    clock.setPaused(false);
    // advanceFrame clamps dtSeconds to 0.25s (5 ticks at 1x) to guard against frame hitches.
    auto const advMid = clock.advanceFrame(0.25f);
    auto const advEnd = clock.advanceFrame(0.25f);
    EXPECT_EQ(advMid.steps, 5);
    EXPECT_FALSE(advMid.reachedEnd);
    EXPECT_EQ(advEnd.steps, 2);
    EXPECT_TRUE(advEnd.reachedEnd);
    EXPECT_FALSE(advEnd.worldSeekTarget.has_value());
    EXPECT_TRUE(clock.isPaused());
    EXPECT_EQ(clock.currentTick(), 10);

    auto const inactiveSample = clock.entityRenderSampleTime(false);
    EXPECT_FALSE(inactiveSample.has_value());

    clock.seek(4);
    auto const activeCamSample = clock.cameraRenderSampleTime(true);
    ASSERT_TRUE(activeCamSample.has_value());
    EXPECT_EQ(activeCamSample->floorTick(), 4);
}

state::editing::model::FreezeTrack freezeFromTickTwoUntilFive() {
    state::editing::model::FreezeTrack track;
    track.present       = true;
    track.enabled       = true;
    track.keysByTick[2] = {.frozen = true, .frozenDelay = 0};
    track.keysByTick[5] = {.frozen = false, .frozenDelay = 0};
    return track;
}

TEST(ReplayClockTest, HoldsWorldDuringFreezeAndSeeksOnRelease) {
    ReplayClock clock;
    clock.reset(6, false);
    clock.setFreezeTrack(freezeFromTickTwoUntilFive());
    EXPECT_EQ(clock.worldTargetTickForPlayhead(1), 1);
    EXPECT_EQ(clock.worldTargetTickForPlayhead(4), 2);
    EXPECT_EQ(clock.worldTargetTickForPlayhead(5), 5);
    EXPECT_EQ(clock.advanceFrame(0.1f).steps, 2);

    auto const frozen = clock.advanceFrame(0.1f);
    EXPECT_EQ(frozen.steps, 0);
    EXPECT_FALSE(frozen.worldSeekTarget.has_value());
    EXPECT_EQ(clock.currentTick(), 4);
    EXPECT_EQ(clock.appliedTick(), 2);

    auto const release = clock.advanceFrame(0.05f);
    EXPECT_EQ(release.worldSeekTarget, std::optional<int>{5});
    EXPECT_EQ(release.steps, 0);
    EXPECT_FALSE(release.reachedEnd);
    EXPECT_FALSE(clock.isPaused());
    EXPECT_EQ(clock.currentTick(), 5);
    EXPECT_TRUE(clock.advanceFrame(0.05f).reachedEnd);
    EXPECT_TRUE(clock.isPaused());
    EXPECT_EQ(clock.currentTick(), 6);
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

// A3-P1-11: ReplayClock cursor range is [0, totalTicks].
TEST(ReplayClockTest, CursorRangeIncludesTotalTicksEndpoint) {
    ReplayClock clock;
    clock.reset(5, false);
    clock.seek(5);
    EXPECT_EQ(clock.currentTick(), 5);
    clock.seek(99);
    EXPECT_EQ(clock.currentTick(), 5);
    clock.setCurrentAndAppliedTick(5);
    EXPECT_EQ(clock.currentTick(), 5);
    EXPECT_EQ(clock.appliedTick(), 5);

    clock.reset(5, false);
    auto const adv = clock.advanceFrame(0.25f);
    EXPECT_EQ(adv.steps, 5);
    EXPECT_TRUE(adv.reachedEnd);
    EXPECT_TRUE(clock.isPaused());
    EXPECT_EQ(clock.currentTick(), 5);
    EXPECT_EQ(clock.appliedTick(), 5);

    clock.setPaused(false);
    auto const advAtEnd = clock.advanceFrame(0.05f);
    EXPECT_EQ(advAtEnd.steps, 0);
    EXPECT_TRUE(advAtEnd.reachedEnd);
    EXPECT_TRUE(clock.isPaused());
    EXPECT_EQ(clock.currentTick(), 5);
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

TEST(ReplayCameraControllerTest, FollowExitAndTeleportClearThirdPersonAndOrbit) {
    for (bool teleport : {false, true}) {
        ReplayCameraController cam;
        cam.setFollowRecordedPlayer(true);
        cam.setFollowThirdPerson(true);
        cam.adjustThirdPersonOrbit(35.0f, 12.0f, 3.0f);
        ASSERT_GT(cam.thirdPersonOrbitSnapshot().distance, 4.0f);
        if (teleport) {
            cam.teleportToAnchor({10.0f, 72.0f, 5.0f, 45.0f, 8.0f, 0.0f, 83.0f});
            EXPECT_FLOAT_EQ(cam.freeCamera().fov, 83.0f);
        } else {
            cam.setFollowRecordedPlayer(false);
        }
        EXPECT_FALSE(cam.isFollowingRecordedPlayer());
        EXPECT_FALSE(cam.isFollowThirdPerson());
        auto const orbit = cam.thirdPersonOrbitSnapshot();
        EXPECT_FLOAT_EQ(orbit.yaw, 0.0f);
        EXPECT_FLOAT_EQ(orbit.pitch, 15.0f);
        EXPECT_FLOAT_EQ(orbit.distance, 4.0f);
    }
}

TEST(ReplayCameraControllerTest, SubjectChoiceAndResolvedIdChangesReseedThirdPersonOrbit) {
    ReplayCameraController      cam;
    keyframe::CameraRenderState anchor{10.0f, 72.0f, 5.0f, 30.0f, 8.0f, 0.0f, 81.0f};
    auto const                  frame = [&](int64_t id) {
        return cam.evaluateFrame(true, false, std::nullopt, anchor, {}, {}, {}, {}, id);
    };
    cam.setSubjectChoice("alice");
    cam.setFollowRecordedPlayer(true);
    cam.setFollowThirdPerson(true);
    ASSERT_TRUE(frame(100).applyOverride);
    cam.adjustThirdPersonOrbit(25.0f, 12.0f, 3.0f);
    cam.setSubjectChoice("alice");
    ASSERT_TRUE(frame(100).applyOverride);
    ASSERT_GT(cam.thirdPersonOrbitSnapshot().distance, 4.0f);

    cam.setSubjectChoice("bob");
    EXPECT_FLOAT_EQ(cam.thirdPersonOrbitSnapshot().distance, 4.0f);
    anchor.yaw = -45.0f;
    ASSERT_TRUE(frame(100).applyOverride);
    EXPECT_FLOAT_EQ(cam.thirdPersonOrbitSnapshot().yaw, -45.0f);

    cam.adjustThirdPersonOrbit(20.0f, 10.0f, 2.0f);
    anchor.yaw   = 90.0f;
    anchor.pitch = -12.0f;
    ASSERT_TRUE(frame(200).applyOverride);
    auto const orbit = cam.thirdPersonOrbitSnapshot();
    EXPECT_FLOAT_EQ(orbit.yaw, 90.0f);
    EXPECT_FLOAT_EQ(orbit.pitch, -12.0f);
    EXPECT_FLOAT_EQ(orbit.distance, 4.0f);
}

TEST(ReplayCameraControllerTest, OrbitSnapshotAndFollowExitUseSanitizedAnchorFov) {
    for (float fov : {85.0f, 0.0f}) {
        ReplayCameraController cam;
        cam.seedFreeCamera(0.0f, 70.0f, 0.0f, 0.0f, 0.0f, 53.0f);
        cam.setFollowRecordedPlayer(true);
        cam.setFollowThirdPerson(true);
        keyframe::CameraRenderState const anchor{10.0f, 72.0f, 5.0f, 30.0f, 8.0f, 0.0f, fov};
        auto const                        frame = cam.evaluateFrame(true, false, std::nullopt, anchor, {}, {});
        ASSERT_TRUE(frame.applyOverride);
        float const expected = fov == 0.0f ? 53.0f : 85.0f;
        EXPECT_FLOAT_EQ(frame.fov, expected);
        EXPECT_FLOAT_EQ(cam.thirdPersonOrbitSnapshot().fov, expected);
        EXPECT_FLOAT_EQ(cam.captureClientCamera(anchor, {}).fov, expected);
        cam.setFollowRecordedPlayer(false);
        EXPECT_FLOAT_EQ(cam.freeCamera().x, frame.x);
        EXPECT_FLOAT_EQ(cam.freeCamera().fov, expected);
    }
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

TEST(ReplayCameraControllerTest, UsesPreSampledPreviewAndReportsTimelineWant) {
    ReplayCameraController cam;
    EXPECT_TRUE(cam.wantsPreviewTimelineSample());
    cam.setFollowRecordedPlayer(true);
    EXPECT_FALSE(cam.wantsPreviewTimelineSample());
    cam.setFollowRecordedPlayer(false);
    cam.setFullscreenNativeControl(true, true);
    EXPECT_FALSE(cam.wantsPreviewTimelineSample());
    cam.setFullscreenNativeControl(true, false);
    EXPECT_TRUE(cam.wantsPreviewTimelineSample());

    auto const timeline = makeSingleKeyframeTimeline();
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplaySampleTime const                          sampleTick{20, 1};
    playback::ports::LivePose const                 live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};
    ReplayCameraController::PreSampledPreview const preSampled{
        true,
        playback::keyframe::CameraRenderState{12.0f, 88.0f, -34.0f, 45.0f, 10.0f, 0.0f, 65.0f},
    };

    auto const out = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, live, preSampled);
    EXPECT_TRUE(out.applyOverride);
    EXPECT_NEAR(out.x, 12.0f, 1e-3f);
    EXPECT_NEAR(out.y, 88.0f, 1e-3f);
    EXPECT_NEAR(out.z, -34.0f, 1e-3f);
    EXPECT_NEAR(out.yaw, 45.0f, 1e-3f);
    EXPECT_NEAR(out.pitch, 10.0f, 1e-3f);
    EXPECT_NEAR(out.fov, 65.0f, 1e-3f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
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

TEST(ReplayEntityRosterTest, RemoteAddPlayerWithSameUuidCannotReplaceRecorder) {
    ReplayEntityRoster   roster;
    MinimalAddPlayerSpec player{};
    player.uuid      = kAliceUuid;
    player.runtimeId = 5001;
    player.uniqueId  = 5001;
    player.name      = "Original";
    roster.observePacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(player), true);
    ASSERT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    EXPECT_FALSE(roster.resolveRuntimeId(5001).has_value());

    player.runtimeId = 5002;
    player.uniqueId  = 5002;
    player.name      = "Other";
    roster.observePacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(player), false);
    EXPECT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    auto const entities = roster.toWorldEntities();
    ASSERT_FALSE(entities.empty());
    EXPECT_TRUE(entities.front().recorder);
    EXPECT_TRUE(entities.front().choice.empty());
    EXPECT_EQ(entities.front().label, "Original");
}

TEST(ReplayPacketStreamerTest, FailedAddPlayerPreservesRegisteredUuidAndRejectsNewIdentity) {
    FakeGameRuntime      runtime;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    MinimalAddPlayerSpec player{};
    player.uuid      = kAliceUuid;
    player.runtimeId = 5001;
    player.uniqueId  = 5001;
    player.name      = "Alice";
    auto inject      = [&](bool local) {
        auto const payload = ports::packetCodec().encodeMinimalAddPlayer(player);
        streamer.pushExternalPacket(PacketIds::AddPlayer, payload, false, local, false);
        streamer.dispatchInjectBatch(runtime, true);
        runtime.drainGameThreadTasks();
    };
    inject(false);
    auto const alice = formatUuidString(kAliceUuid);
    ASSERT_EQ(streamer.injectedOkCount(), 1u);
    ASSERT_EQ(streamer.resolveSubjectRawId(alice), std::optional<int64_t>{5001});
    ASSERT_EQ(streamer.snapshotWorldEntities().size(), 1u);

    runtime.injectPacketResult = false;
    player.name                = "Rejected";
    player.runtimeId           = kRecordedPlayerRuntimeId;
    player.uniqueId            = kRecordedPlayerUniqueId;
    inject(true);
    EXPECT_EQ(streamer.injectedFailCount(), 1u);
    EXPECT_EQ(streamer.resolveSubjectRawId(alice), std::optional<int64_t>{5001});
    EXPECT_EQ(streamer.snapshotWorldEntities().size(), 1u);

    player.uuid[0]   ^= 1;
    player.runtimeId  = 5002;
    player.uniqueId   = 5002;
    inject(false);
    EXPECT_EQ(streamer.injectedFailCount(), 2u);
    EXPECT_FALSE(streamer.resolveSubjectRawId(formatUuidString(player.uuid)).has_value());
    auto const entities = streamer.snapshotWorldEntities();
    ASSERT_EQ(entities.size(), 1u);
    EXPECT_EQ(entities.front().choice, alice);
    EXPECT_EQ(entities.front().label, "Alice");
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

TEST(EntityVisibilityDiffTest, BindingRevisionReresolvesUnchangedUuidAndDeduplicatesSameId) {
    EntityVisibilityDiff                   diff;
    state::editing::model::SceneVisibility vis;
    auto const                             alice = formatUuidString(kAliceUuid);
    vis.hiddenEntities                           = {alice};
    int64_t    id                                = 5001;
    auto const resolver                          = [&](std::string_view key) -> std::optional<int64_t> {
        if (key == alice) return id;
        return std::nullopt;
    };
    auto const initial = diff.computeUpdate(vis, 10, resolver);
    ASSERT_TRUE(initial.has_value());
    EXPECT_TRUE(initial->hiddenUniqueIds.contains(5001));
    id = 5002;
    EXPECT_FALSE(diff.computeUpdate(vis, 10, resolver).has_value());
    auto const rebound = diff.computeUpdate(vis, 11, resolver);
    ASSERT_TRUE(rebound.has_value());
    EXPECT_EQ(rebound->hiddenUniqueIds.size(), 1u);
    EXPECT_TRUE(rebound->hiddenUniqueIds.contains(5002));
    EXPECT_FALSE(diff.computeUpdate(vis, 12, resolver).has_value());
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

TEST(ReplayWorldSpecTest, GeneratesReplayWorldIds) {
    std::string const id1 = createReplayWorldId();
    std::string const id2 = createReplayWorldId();
    EXPECT_TRUE(isReplayWorldId(id1));
    EXPECT_TRUE(isReplayWorldId(id2));
    EXPECT_NE(id1, id2);
    EXPECT_FALSE(isReplayWorldId("MyWorld"));
}

TEST(ReplayWorldSpecTest, RequiresCanonicalUuidAfterReplayWorldPrefix) {
    EXPECT_TRUE(isReplayWorldId(createReplayWorldId()));
    EXPECT_FALSE(isReplayWorldId("__playback_replay_world__backup"));
    EXPECT_FALSE(isReplayWorldId("__playback_replay_world__12345678-1234-1234-1234-123456789abz"));
    EXPECT_FALSE(isReplayWorldId("__playback_replay_world__12345678_1234-1234-1234-123456789abc"));
}

TEST(ReplayWorldLifecycleTest, RejectsExistingWorldWhenLaunchOrWorldsRootUnavailable) {
    ReplayWorldSpec spec{};
    spec.levelName        = "Unit Test Void";
    spec.useVoidGenerator = true;

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch = false;
    runtime.inWorld          = true;
    runtime.worldsRoot       = "memory/worlds";

    ReplayWorldLifecycle lifecycle;
    EXPECT_EQ(lifecycle.phase(), ReplayWorldPhase::Idle);
    auto const notReady = lifecycle.beginReplayWorld(runtime, spec);
    EXPECT_FALSE(notReady.ok);
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());
    EXPECT_FALSE(notReady.error.empty());

    runtime.caps.worldLaunch = true;
    runtime.worldsRoot.clear();
    auto const missingRoot = lifecycle.beginReplayWorld(runtime, spec);
    EXPECT_FALSE(missingRoot.ok);
    EXPECT_FALSE(missingRoot.error.empty());
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());
    EXPECT_FALSE(lifecycle.hasLaunchedReplayWorld());
    EXPECT_FALSE(lifecycle.isTransitioning());
    EXPECT_TRUE(runtime.launchedWorlds.empty());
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
    cache.observePacket(
        PacketIds::SubChunkPacket,
        makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );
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
    EXPECT_FALSE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket));
    EXPECT_FALSE(ReplayPacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket, /*isSnapshot=*/true));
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
    cache.observePacket(
        PacketIds::SubChunkPacket,
        makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );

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
    writer.recordCreateLocalPlayer(ports::packetCodec().encodeMinimalAddPlayer(localSpec));
    writer.recordPacket(PacketIds::SetTime, "set_time_1");
    writer.recordTick();
    writer.recordTick();

    std::filesystem::path const archivePath("memory/streamer_test.playback");
    std::string                 err;
    ASSERT_TRUE(writer.finishAndSave(fakeZip, archivePath, &err)) << err;
    ASSERT_TRUE(fakeZip.hasEntry(archivePath, "metadata.json"));

    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend(runtime);
    ReplayArchiveDispatch    dispatch;
    auto&                    streamer = backend.streamer();
    streamer.beginExternalStream();
    ASSERT_TRUE(dispatch.open(fakeZip, archivePath, host.gameVersion, host.protocolVersion, &err)) << err;
    EXPECT_TRUE(dispatch.isOpen());
    EXPECT_EQ(dispatch.schedule().totalTicks(), 2);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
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
    std::vector<SubChunkEntryData> replyEntries;
    ASSERT_TRUE(ports::packetCodec().parseSubChunkPacketEntries(subChunkReply, replyEntries));
    ASSERT_EQ(replyEntries.size(), 2u);
    EXPECT_TRUE((replyEntries[0].coord == SubChunkCoord{0, 0, 4, 0}));
    EXPECT_EQ(replyEntries[0].result, 1u);
    EXPECT_EQ(replyEntries[0].serializedSubChunk, std::optional<std::string>{std::string("\x09\x00\x01\x02", 4)});
    EXPECT_TRUE((replyEntries[1].coord == SubChunkCoord{0, 1, 4, 0}));
    EXPECT_EQ(replyEntries[1].result, 6u);
    EXPECT_FALSE(replyEntries[1].serializedSubChunk.has_value());

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(streamer.appliedTick(), 1);
    ASSERT_TRUE(dispatch.seekToTick(2, backend, &err)) << err;
    EXPECT_EQ(streamer.appliedTick(), 2);
    EXPECT_FALSE(streamer.replayPlayers().empty());
    EXPECT_FALSE(streamer.snapshotWorldEntities().empty());
    streamer.endExternalStream();
    dispatch.close();
    EXPECT_FALSE(streamer.hasActiveStream());
    EXPECT_FALSE(dispatch.isOpen());
}

TEST(ReplayPacketStreamerTest, DrainTracksPhaseOneAndDiscardsUnserviceableSubChunkRequests) {
    FakeGameRuntime      runtime;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    EXPECT_TRUE(streamer.drainState().phase1Pending);
    EXPECT_FALSE(streamer.isSettled());
    streamer.pushExternalPacket(PacketIds::FullChunkData, "full", false, false, false);
    auto const subChunk = makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4));
    streamer.pushExternalPacket(PacketIds::SubChunkPacket, subChunk, false, false, false);
    std::array const requests{
        makeSubChunkRequestPacket(0, 0, 4, 0, {{0, 0, 0}}
            ),
        makeSubChunkRequestPacket(0, 9, 4, 0, {{0, 0, 0}}
            ),
    };
    streamer.tickSubChunkWaves(0.0f, 2, requests);
    streamer.endExternalSnapshot();
    EXPECT_EQ(streamer.discardedSubChunkRequestCount(), 1u);
    EXPECT_TRUE(streamer.drainState().phase1Pending);
    EXPECT_TRUE(streamer.drainState().queuedSubChunkRequestsPending);
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);

    streamer.dispatchInjectBatch(runtime, true);
    streamer.tickSubChunkWaves(0.0f, 2);
    EXPECT_FALSE(streamer.drainState().phase1Pending);
    EXPECT_FALSE(streamer.drainState().queuedSubChunkRequestsPending);
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    EXPECT_FALSE(streamer.isSettled());
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_TRUE(streamer.isSettled());

    // Neither an already answered request nor an unknown coordinate can produce another wave.
    streamer.tickSubChunkWaves(0.0f, 4, requests);
    EXPECT_EQ(streamer.discardedSubChunkRequestCount(), 3u);
    EXPECT_TRUE(streamer.isSettled());
    streamer.endExternalStream();
}

TEST(ReplayPacketStreamerTest, SnapshotWithoutSubChunkIndexDiscardsRequestsAndSettles) {
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    auto const request = makeSubChunkRequestPacket(
        0,
        0,
        4,
        0,
        {
            {0, 0, 0}
    }
    );
    streamer.tickSubChunkWaves(0.0f, 1, std::span{&request, 1});
    streamer.endExternalSnapshot();
    EXPECT_EQ(streamer.discardedSubChunkRequestCount(), 1u);
    EXPECT_FALSE(streamer.drainState().queuedSubChunkRequestsPending);
    streamer.tickSubChunkWaves(0.0f, 2, std::span{&request, 1});
    EXPECT_EQ(streamer.discardedSubChunkRequestCount(), 2u);
    EXPECT_TRUE(streamer.isSettled());
    streamer.endExternalStream();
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
    legacyWriter.recordCreateLocalPlayer(ports::packetCodec().encodeMinimalAddPlayer(originSpec));
    legacyWriter.recordPacket(PacketIds::SubChunkPacket, "unparseable_legacy_subchunk");
    legacyWriter.recordTick();

    std::filesystem::path const legacyPath("memory/legacy_origin.playback");
    std::string                 err;
    ASSERT_TRUE(legacyWriter.finishAndSave(fakeZip, legacyPath, &err));

    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend(runtime);
    ReplayArchiveDispatch    dispatch;
    auto&                    legacyStreamer = backend.streamer();
    legacyStreamer.beginExternalStream();
    ASSERT_TRUE(dispatch.open(fakeZip, legacyPath, host.gameVersion, host.protocolVersion, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    EXPECT_EQ(legacyStreamer.indexedSubChunkCount(), 0u);

    legacyStreamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(runtime.injectedPackets[0].first, PacketIds::AddPlayer);
    EXPECT_EQ(runtime.injectedPackets[1].first, PacketIds::MovePlayer);

    // Unparseable SubChunk fallback waits >= 1.5s and dispatches once.
    legacyStreamer.tickSubChunkWaves(1.25f, 0);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    EXPECT_FALSE(legacyStreamer.isSettled());
    legacyStreamer.tickSubChunkWaves(0.25f, 0);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 1u);
    legacyStreamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.injectedPackets.size(), 3u);
    EXPECT_EQ(runtime.injectedPackets.back().first, PacketIds::SubChunkPacket);
    EXPECT_EQ(runtime.injectedPackets.back().second, "unparseable_legacy_subchunk");
    EXPECT_TRUE(legacyStreamer.isSettled());
    legacyStreamer.tickSubChunkWaves(2.0f, 5);
    legacyStreamer.tickSubChunkWaves(2.0f, 5);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    EXPECT_EQ(legacyStreamer.subChunkWaveCount(), 1);
    legacyStreamer.endExternalStream();
    dispatch.close();
}

TEST(ReplayPacketStreamerTest, ClearPendingQueuesInvalidatesInFlightGameThreadBatch) {
    FakeGameRuntime runtime;
    runtime.autoRunGameThreadTasks = false;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    streamer.pushExternalPacket(PacketIds::UpdateBlock, "block", false, false, false);
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.pendingGameThreadTasks.size(), 1u);
    EXPECT_FALSE(streamer.isSettled());
    streamer.clearPendingQueues();
    runtime.drainGameThreadTasks();
    EXPECT_TRUE(runtime.injectedPackets.empty());
    EXPECT_EQ(streamer.injectedOkCount(), 0u);
    EXPECT_TRUE(streamer.isSettled());
}

TEST(ReplayPacketStreamerTest, BeginExternalSnapshotRemovesOnlyAcceptedEntitiesBeforeNewPackets) {
    FakeGameRuntime runtime;
    runtime.autoRunGameThreadTasks = false;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    auto const player = ports::packetCodec().encodeMinimalAddPlayer(MinimalAddPlayerSpec{});
    streamer.pushExternalPacket(PacketIds::AddPlayer, player, false, true, false);
    streamer.dispatchInjectBatch(runtime, true);
    runtime.drainGameThreadTasks();
    ASSERT_FALSE(runtime.injectedPackets.empty());
    EXPECT_EQ(runtime.injectedPackets.front().first, PacketIds::AddPlayer);
    ASSERT_EQ(streamer.entityRoster().spawnedEntityUniqueIds(), std::vector<int64_t>{kRecordedPlayerUniqueId});

    auto const pending = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.pushExternalPacket(PacketIds::AddActor, pending, false, false, false);
    ASSERT_TRUE(streamer.entityRoster().resolveRuntimeId(-3001).has_value());
    streamer.beginExternalSnapshot(0, {});
    EXPECT_FALSE(streamer.entityRoster().resolveRuntimeId(-3001).has_value());
    EXPECT_FALSE(streamer.entityRoster().resolveRuntimeId(kRecordedPlayerUniqueId).has_value());
    streamer.pushExternalPacket(PacketIds::FullChunkData, "new_chunk", false, false, false);
    streamer.endExternalSnapshot();
    auto const batch = streamer.popNextInjectBatch();
    ASSERT_EQ(batch.size(), 2u);
    EXPECT_EQ(batch[0].packetId, PacketIds::RemoveActor);
    EXPECT_GT(batch[0].rosterTicket, 0u);
    EXPECT_EQ(ports::packetCodec().parseRemoveActorUniqueId(batch[0].payload), kRecordedPlayerUniqueId);
    EXPECT_EQ(batch[1].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch[1].payload, "new_chunk");
}

TEST(ReplayPacketStreamerTest, CancelledRemoveActorStillRequiresSnapshotCleanup) {
    FakeGameRuntime      runtime;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    auto const spawn = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.pushExternalPacket(PacketIds::AddActor, spawn, false, false, false);
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(streamer.injectedOkCount(), 1u);

    runtime.autoRunGameThreadTasks = false;
    auto const removal             = ports::packetCodec().encodeRemoveActor(-3001);
    streamer.pushExternalPacket(PacketIds::RemoveActor, removal, false, false, false);
    ASSERT_FALSE(streamer.entityRoster().resolveRuntimeId(-3001).has_value());
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.pendingGameThreadTasks.size(), 1u);
    streamer.clearPendingQueues();
    runtime.drainGameThreadTasks();
    ASSERT_EQ(runtime.injectedPackets.size(), 1u);

    streamer.beginExternalSnapshot(0, {});
    streamer.endExternalSnapshot();
    auto const batch = streamer.popNextInjectBatch();
    ASSERT_EQ(batch.size(), 1u);
    EXPECT_EQ(batch.front().packetId, PacketIds::RemoveActor);
    EXPECT_EQ(batch.front().payload, removal);
    EXPECT_GT(batch.front().rosterTicket, 0u);
}

TEST(ReplayPacketStreamerTest, FailedActorItemAndPaintingSpawnsLeaveNoPhantomCleanup) {
    for (auto packetId : {PacketIds::AddActor, PacketIds::AddItemActor, PacketIds::AddPainting}) {
        FakeGameRuntime      runtime;
        ReplayPacketStreamer streamer;
        streamer.beginExternalStream();
        runtime.injectPacketResult = false;
        auto const spawn           = makeActorSpawn(packetId, -3001, 6001);
        streamer.pushExternalPacket(packetId, spawn, false, false, false);
        ASSERT_EQ(streamer.entityRoster().spawnedEntityUniqueIds(), std::vector<int64_t>{-3001});
        streamer.dispatchInjectBatch(runtime, true);
        ASSERT_EQ(streamer.injectedFailCount(), 1u);
        EXPECT_EQ(streamer.entityRoster().size(), 0u);
        streamer.beginExternalSnapshot(0, {});
        streamer.endExternalSnapshot();
        EXPECT_TRUE(streamer.popNextInjectBatch().empty());
    }
}

TEST(ReplayPacketStreamerTest, AcceptedItemsAndPaintingsRetryTicketedCleanupUntilConfirmedOrCleared) {
    for (auto packetId : {PacketIds::AddItemActor, PacketIds::AddPainting}) {
        FakeGameRuntime      runtime;
        ReplayPacketStreamer streamer;
        streamer.beginExternalStream();
        auto const spawn = makeActorSpawn(packetId, -3001, 6001);
        streamer.pushExternalPacket(packetId, spawn, false, false, false);
        streamer.dispatchInjectBatch(runtime, true);
        ASSERT_EQ(streamer.injectedOkCount(), 1u);
        auto const snapshot = [&] {
            streamer.beginExternalSnapshot(0, {});
            streamer.endExternalSnapshot();
        };
        snapshot();
        // Raw dequeue rejects the ticket; the next snapshot must retry the native removal.
        auto const batch = streamer.popNextInjectBatch();
        ASSERT_EQ(batch.size(), 1u);
        EXPECT_EQ(batch.front().packetId, PacketIds::RemoveActor);
        EXPECT_EQ(ports::packetCodec().parseRemoveActorUniqueId(batch.front().payload), -3001);
        EXPECT_GT(batch.front().rosterTicket, 0u);
        snapshot();
        runtime.injectPacketResult = false;
        streamer.dispatchInjectBatch(runtime, true);
        ASSERT_EQ(streamer.injectedFailCount(), 1u);
        snapshot();
        runtime.injectPacketResult = true;
        ASSERT_EQ(streamer.pendingNormalCount(), 1u);
        streamer.dispatchInjectBatch(runtime, true);
        ASSERT_EQ(streamer.injectedOkCount(), 1u);
        snapshot();
        EXPECT_TRUE(streamer.popNextInjectBatch().empty());

        streamer.pushExternalPacket(packetId, spawn, false, false, false);
        streamer.dispatchInjectBatch(runtime, true);
        ASSERT_EQ(streamer.injectedOkCount(), 2u);
        streamer.clearAcceptedNativeEntities();
        snapshot();
        EXPECT_TRUE(streamer.popNextInjectBatch().empty());
    }
}

TEST(ReplayPacketStreamerTest, BindingRevisionAdvancesOnChangesRollbacksAndResetsButNotMovement) {
    FakeGameRuntime      runtime;
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    auto const initial = streamer.bindingRevision();
    auto const spawn   = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.pushExternalPacket(PacketIds::AddActor, spawn, false, false, false);
    auto const pending = streamer.bindingRevision();
    EXPECT_GT(pending, initial);
    streamer.dispatchInjectBatch(runtime, true);
    auto const accepted = streamer.bindingRevision();
    EXPECT_GT(accepted, pending);

    EntityMoveSample const move{.actorUniqueId = -3001, .x = 15.0f, .y = 65.0f, .z = 8.0f};
    streamer.pushExternalEntityMoves(std::span{&move, 1}, 1, false);
    streamer.dispatchInjectBatch(runtime, true);
    EXPECT_EQ(streamer.bindingRevision(), accepted);

    auto const removal = ports::packetCodec().encodeRemoveActor(-3001);
    streamer.pushExternalPacket(PacketIds::RemoveActor, removal, false, false, false);
    auto const removing = streamer.bindingRevision();
    EXPECT_GT(removing, accepted);
    runtime.injectPacketResult = false;
    streamer.dispatchInjectBatch(runtime, true);
    auto const rolledBack = streamer.bindingRevision();
    EXPECT_GT(rolledBack, removing);
    EXPECT_TRUE(streamer.entityRoster().resolveRuntimeId(-3001).has_value());
    streamer.resetDimensionScopedState(0);
    auto const reset = streamer.bindingRevision();
    EXPECT_GT(reset, rolledBack);
    streamer.endExternalStream();
    EXPECT_GT(streamer.bindingRevision(), reset);
}

TEST(ReplayPacketStreamerTest, PushExternalPacketBulkSeekRespectsAllowSeekParticlesFlag) {
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    for (bool const allowSeekParticles : {false, true}) {
        streamer.pushExternalPacket(PacketIds::SpawnParticleEffect, "particle", false, false, true, allowSeekParticles);
        streamer.pushExternalPacket(PacketIds::PlaySound, "sound", false, false, true, allowSeekParticles);
        auto const batch = streamer.popNextInjectBatch();
        ASSERT_EQ(batch.size(), allowSeekParticles ? 1u : 0u);
        if (allowSeekParticles) EXPECT_EQ(batch.front().packetId, PacketIds::SpawnParticleEffect);
    }
}

TEST(ReplayMemorySoundPolicyTest, DispatchRequiresAllBlockingFlagsClear) {
    EXPECT_TRUE(shouldDispatchReplayMemorySounds({}));
    EXPECT_FALSE(shouldDispatchReplayMemorySounds({.seekPending = true}));
    EXPECT_FALSE(shouldDispatchReplayMemorySounds({.processingSnapshot = true}));
    EXPECT_FALSE(shouldDispatchReplayMemorySounds({.paused = true}));
    EXPECT_TRUE(shouldDispatchReplayMemorySounds({.paused = true, .continuousExport = true}));
    EXPECT_FALSE(
        shouldDispatchReplayMemorySounds({.paused = true, .continuousExport = true, .dropNewPreviewSounds = true})
    );
    EXPECT_FALSE(shouldDispatchReplayMemorySounds({.dropNewPreviewSounds = true}));
}

TEST(ReplayMemorySoundPolicyTest, EffectiveVolumeAttenuatesNon3DSoundsOutsideFirstPersonFollow) {
    constexpr float baseVolume = 0.8f;
    EXPECT_EQ(resolveMemorySoundEffectiveVolume(baseVolume, true, false, 2, 16, 17), baseVolume);
    EXPECT_EQ(resolveMemorySoundEffectiveVolume(baseVolume, false, true, 2, 16, 17), baseVolume);
    EXPECT_EQ(resolveMemorySoundEffectiveVolume(baseVolume, false, false, 2, 16, 17), baseVolume * 0.25f);
    EXPECT_EQ(
        resolveMemorySoundEffectiveVolume(kMinAudibleMemorySoundVolume, false, false, 2, 16, 2),
        kMinAudibleMemorySoundVolume
    );
    EXPECT_EQ(resolveMemorySoundEffectiveVolume(kMinAudibleMemorySoundVolume, false, false, 2, 16, 17), std::nullopt);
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

class PackStatusReplayBackend final : public playback::testing::StubReplayBackend {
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
    void applyGamePacket(uint16_t, std::string_view) override {}

    ports::ReplayWorldState world{};
};

class SpecCapturingReplayBackend final : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const& entered, std::string*) override {
        spec         = entered;
        world.active = true;
        world.joined = true;
        world.ready  = true;
        return true;
    }

    void                                  leaveReplayWorld() override { world = {}; }
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }
    void                                  applyConfigurationPacket(uint16_t, std::string_view) override {}
    void                                  applyGamePacket(uint16_t, std::string_view) override {}

    ReplayWorldSpec         spec{};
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

// Manual StartGame body. The unsigned-int64 after the player pose is the world seed.
[[nodiscard]] std::string seededStartGamePayload() {
    ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1);
    buf.writeVarInt(1);
    for (int index = 0; index < 5; ++index) {
        buf.writeFloat(0.0f);
    }
    buf.writeUnsignedInt64(7);
    buf.writeByte(0);
    buf.writeByte(0);
    buf.writeString("minecraft:plains");
    buf.writeVarInt(0);
    buf.writeVarInt(1);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(2);
    buf.writeVarInt(0);
    buf.writeVarInt(64);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeVarInt(-1);
    buf.writeUnsignedVarInt(0);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedVarInt(0);
    return std::move(buf.mBuffer);
}

TEST(ReplayEngineTest, DetectsEmbeddedPacksWhenCerealOnlyInfoOmitsPackList) {
    FakePlatformHost host;
    host.gameVersion                                  = "1.26.60";
    host.protocolVersion                              = 944;
    host.hostConfig.replay.disableServerResourcePacks = false;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive             zip;
    ScopedFakeZipArchive       scopedZip(zip);
    SpecCapturingReplayBackend backend;
    ReplayEngine               engine(backend);

    std::filesystem::path const path = "memory/cereal_index_packs.playback";
    PlaybackArchiveWriter       writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "PackStatus",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
        },
        PlaybackSnapshotContext{}
    );
    ByteBuffer info;
    info.writeByte(5u);
    writer.recordPacket(PacketIds::ResourcePacksInfo, std::move(info.mBuffer));
    writer.recordTick();
    std::string err;
    ASSERT_TRUE(writer.finishAndSave(zip, path, &err)) << err;
    ASSERT_TRUE(zip.replaceEntry(
        path,
        "resource_packs/index.json",
        R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})",
        err
    )) << err;
    ASSERT_TRUE(engine.start(path));
    EXPECT_TRUE(engine.replayHasServerResourcePacks());
    EXPECT_EQ(backend.spec.replayFile, path);
    engine.requestStop();
}

TEST(ReplayEngineTest, CopiesNonZeroStartGameSeedIntoWorldSpec) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive             zip;
    ScopedFakeZipArchive       scopedZip(zip);
    SpecCapturingReplayBackend backend;
    ReplayEngine               engine(backend);

    std::filesystem::path const path = "memory/seeded_start_game.playback";
    PlaybackArchiveWriter       writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "SeededStart",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
        },
        PlaybackSnapshotContext{}
    );
    writer.recordPacket(PacketIds::StartGame, seededStartGamePayload());
    writer.recordTick();
    std::string err;
    ASSERT_TRUE(writer.finishAndSave(zip, path, &err)) << err;
    ASSERT_TRUE(engine.start(path));
    EXPECT_NE(backend.spec.randomSeed, 0);
    EXPECT_EQ(backend.spec.randomSeed, 7);
    engine.requestStop();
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
    runtime.inWorld           = false;
    runtime.worldsRoot        = "memory/worlds";

    GameRuntimeReplayBackend backend(runtime);

    ReplayWorldSpec spec{};
    spec.levelName        = "Backend Push Test";
    spec.useVoidGenerator = true;

    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    runtime.inWorld = true;
    backend.tickWorldLifecycle(0.25f);
    backend.tickWorldLifecycle(0.25f);
    ASSERT_TRUE(backend.worldState().joined);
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
    backend.applyLocalPlayerPayload(ports::packetCodec().encodeMinimalAddPlayer(localSpec));
    backend.applyGamePacket(
        PacketIds::SubChunkPacket,
        makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );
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
    runtime.inWorld           = false;
    runtime.worldsRoot        = "memory/worlds";

    GameRuntimeReplayBackend backend(runtime);

    ReplayWorldSpec spec{};
    spec.levelName        = "Scoreboard Tracker Test";
    spec.useVoidGenerator = true;

    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    runtime.inWorld = true;
    backend.tickWorldLifecycle(0.25f);
    backend.tickWorldLifecycle(0.25f);
    ASSERT_TRUE(backend.worldState().joined);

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
    backend.applyGamePacket(PacketIds::RemoveObjective, ports::packetCodec().encodeRemoveObjective("objAlpha"));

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
        ports::packetCodec().parseRemoveObjectiveName(runtime.injectedPackets[0].second),
        std::optional<std::string>{"objBeta"}
    );
    EXPECT_EQ(runtime.injectedPackets[1].first, PacketIds::SetDisplayObjective);
    auto const secondHeader = ports::packetCodec().parseSetDisplayObjectiveHeader(runtime.injectedPackets[1].second);
    ASSERT_TRUE(secondHeader.has_value());
    EXPECT_EQ(secondHeader->objectiveName, "objGamma");

    // Leaving the replay world clears tracked objectives so a fresh session emits no stale removals.
    backend.leaveReplayWorld();
    runtime.inWorld        = false;
    runtime.leaveWorldDone = true;
    for (int i = 0; i < 20 && backend.worldState().active; ++i) {
        backend.tickWorldLifecycle(0.25f);
    }
    ASSERT_FALSE(backend.worldState().active);
    runtime.injectedPackets.clear();

    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    runtime.inWorld = true;
    backend.tickWorldLifecycle(0.25f);
    backend.tickWorldLifecycle(0.25f);
    ASSERT_TRUE(backend.worldState().joined);
    backend.beginSnapshot(0, ctx);
    backend.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objDelta"));
    backend.endSnapshot(0);

    backend.streamer().dispatchInjectBatch(runtime, true);

    ASSERT_EQ(runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(runtime.injectedPackets[0].first, PacketIds::SetDisplayObjective);
    auto const freshHeader = ports::packetCodec().parseSetDisplayObjectiveHeader(runtime.injectedPackets[0].second);
    ASSERT_TRUE(freshHeader.has_value());
    EXPECT_EQ(freshHeader->objectiveName, "objDelta");

    backend.leaveReplayWorld();
}

// --- Export dispatch contract ---

class CountingReplayBackend final : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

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
    ASSERT_TRUE(engine.setPaused(false));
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
    ASSERT_TRUE(engine.setPaused(false));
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

    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend(runtime);
    EXPECT_TRUE(backend.isReplaySettled());
    EXPECT_FALSE(backend.worldState().dimensionTransitionPending);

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

class SpawnCaptureReplayBackend final : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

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
    ASSERT_TRUE(engine.setPaused(false));
    engine.tickFrame(0.075f);

    // PC does not re-seed the free camera when the anchor appears after open
    // (ReplaySessionObserver.cpp:1558 teleports only while following or after an explicit request).
    ASSERT_TRUE(backend.observer.has_value());
    EXPECT_NEAR(backend.observer->y, 73.62f, 1e-3f);
    EXPECT_NEAR(backend.observer->x, 0.0f, 1e-3f);
    engine.requestStop();
}

// --- R2 PlaybackArchiveReader & ReplayArchiveDispatch contract tests ---

[[nodiscard]] std::vector<uint8_t> toByteVector(std::string_view sv) {
    return std::vector<uint8_t>(
        reinterpret_cast<uint8_t const*>(sv.data()),
        reinterpret_cast<uint8_t const*>(sv.data()) + sv.size()
    );
}

class R2ContractReplayBackend : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override {
        ports::ReplayBackendCapabilities caps;
        caps.supportsPersistentChunks = supportsPersistentChunks;
        return caps;
    }
    void setUsingPersistentChunks(bool enabled) override { usingPersistentChunksCalls.push_back(enabled); }
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override { return true; }
    void               leaveReplayWorld() override {}
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return {}; }

    void applyConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        configPackets.emplace_back(packetId, std::string(payload));
    }
    void applyGamePacket(uint16_t packetId, std::string_view payload) override {
        gamePackets.emplace_back(packetId, std::string(payload));
    }
    void applyEntityMoves(std::span<EntityMoveSample const> moves) override {
        entityMoveBatchCount  += 1;
        entityMoveSampleCount += static_cast<int>(moves.size());
    }
    void applyPersistentChunk(std::string_view payload) override {
        persistentChunks.emplace_back(payload);
        auto const column = format::decodePersistentChunkColumn(payload);
        ASSERT_TRUE(column.has_value());
        acknowledgePersistentColumn(
            *this,
            column->dimensionId,
            column->chunkX,
            column->chunkZ,
            !column->subChunks.empty()
        );
    }
    void applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) override {
        persistentBlockUpdateBatches.push_back(batch);
    }
    void applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) override {
        persistentItemUpdates.push_back(entry);
    }

    [[nodiscard]] ports::SnapshotPrepareResult
    prepareSnapshot(int32_t, format::PlaybackSnapshotContext const&) override {
        if (deferNextSnapshot) {
            deferNextSnapshot = false;
            return ports::SnapshotPrepareResult::Deferred;
        }
        return ports::SnapshotPrepareResult::Ready;
    }

    void beginSnapshot(int32_t, format::PlaybackSnapshotContext const&) override { ++beginSnapshotCount; }
    void endSnapshot(int32_t) override { ++endSnapshotCount; }

    void onMemorySound(ports::ReplayMemorySoundEvent const& event) override { memorySounds.push_back(event.soundName); }
    void onModData(ports::ReplayModRecordEvent const& event) override { modRecords.push_back(event); }

    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept override {
        return interruptAfterFirstGamePacket && gamePackets.size() == 1u;
    }
    [[nodiscard]] bool shouldDispatchMemorySounds() const noexcept override { return dispatchMemorySounds; }

    void onTickAdvanced(int32_t currentTick, bool) override {
        ++tickAdvancedCount;
        lastAdvancedTick = currentTick;
    }

    bool              supportsPersistentChunks{false};
    bool              deferNextSnapshot{false};
    bool              interruptAfterFirstGamePacket{false};
    bool              dispatchMemorySounds{true};
    std::vector<bool> usingPersistentChunksCalls;

    int                                            beginSnapshotCount{0};
    int                                            endSnapshotCount{0};
    int                                            tickAdvancedCount{0};
    int32_t                                        lastAdvancedTick{-1};
    int                                            entityMoveBatchCount{0};
    int                                            entityMoveSampleCount{0};
    std::vector<std::pair<uint16_t, std::string>>  configPackets;
    std::vector<std::pair<uint16_t, std::string>>  gamePackets;
    std::vector<std::string>                       persistentChunks;
    std::vector<format::PersistentBlockUpdates>    persistentBlockUpdateBatches;
    std::vector<format::PersistentItemUpdateEntry> persistentItemUpdates;
    std::vector<std::string>                       memorySounds;
    std::vector<ports::ReplayModRecordEvent>       modRecords;
};

TEST(ReplayArchiveDispatchTest, EmptyChunkMapFallsBackToSingleChunkForBackwardSeek) {
    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "fallback-seek";
    meta.name            = "FallbackSeek";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 4;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;

    format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    writer.endSnapshot();
    for (int tick = 0; tick < meta.totalTicks; ++tick) writer.writeNextTick();

    FakeZipArchive zip;
    std::string    err;
    auto const     path = "memory/fallback_seek.playback";
    ASSERT_TRUE(zip.writeArchive(
        path,
        {
            ports::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())     },
            ports::ZipWriteEntry{"chunk_0.bin",   toByteVector(writer.popBuffer())},
    },
        err
    )) << err;
    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(3, backend, false, &err)) << err;
    ASSERT_EQ(dispatch.currentTick(), 3);
    ASSERT_EQ(backend.snapshotCount, 1);

    ASSERT_TRUE(dispatch.seekToTick(1, backend, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 1);
    EXPECT_EQ(backend.snapshotCount, 2);
    EXPECT_EQ(backend.lastSnapshotChunk, 0);
    EXPECT_EQ(backend.lastTick, 1);
    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 2);
}

TEST(ReplayArchiveDispatchTest, DropsDuplicateLocalPlayerAndRejectsCorruptSnapshotWithoutReplacingRoster) {
    struct Backend final : R2ContractReplayBackend {
        std::vector<std::string> localPlayers;
        void applyLocalPlayerPayload(std::string_view payload) override { localPlayers.emplace_back(payload); }
    } backend;
    auto const player = ports::packetCodec().encodeMinimalAddPlayer(MinimalAddPlayerSpec{});
    auto const chunk  = [&](std::string_view secondPlayer) {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
        writer.writeCreateLocalPlayer(player);
        writer.writeCreateLocalPlayer(secondPlayer);
        writer.endSnapshot();
        writer.writeNextTick();
        return toByteVector(writer.popBuffer());
    };
    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "local-player-validation";
    meta.name            = "LocalPlayerValidation";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 2;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});
    meta.chunks.insert("chunk_1.bin", format::PlaybackChunkMeta{1, true});
    FakeZipArchive zip;
    std::string    err;
    auto const     path = "memory/local_player_validation.playback";
    ASSERT_TRUE(zip.writeArchive(
        path,
        {
            ports::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())},
            ports::ZipWriteEntry{"chunk_0.bin",   chunk(player)              },
            ports::ZipWriteEntry{"chunk_1.bin",   chunk("bad")               },
    },
        err
    )) << err;
    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_EQ(backend.localPlayers, (std::vector<std::string>{player}));
    EXPECT_EQ(dispatch.compatibilityReport().droppedFrames, 1u);
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(kRecordedPlayerUniqueId));
    auto const revision = dispatch.bindingRevision();

    EXPECT_FALSE(dispatch.beginChunkSnapshot(1, backend, &err));
    EXPECT_NE(err.find("CreateLocalPlayer"), std::string::npos);
    EXPECT_EQ(dispatch.bindingRevision(), revision);
    EXPECT_TRUE(dispatch.roster().isKnownPlayer(kRecordedPlayerUniqueId));
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.localPlayers.size(), 1u);
}

TEST(ReplayArchiveDispatchTest, CrossChunkRewindReplacesEntitiesAndRestoresSnapshotInOrder) {
    namespace ActionNames = core::action::ActionNames;
    struct TraceBackend final : R2ContractReplayBackend {
        std::vector<std::string> events;
        void                     beginSnapshot(int32_t index, PlaybackSnapshotContext const&) override {
            events.push_back("begin" + std::to_string(index));
        }
        void applyGamePacket(uint16_t id, std::string_view payload) override {
            events.push_back(id == PacketIds::AddPlayer ? "player" : "unexpected");
            R2ContractReplayBackend::applyGamePacket(id, payload);
        }
        void applyPersistentChunk(std::string_view payload) override { events.emplace_back(payload); }
        void applyPersistentBlockUpdates(format::PersistentBlockUpdates const& batch) override {
            events.push_back("blocks" + std::to_string(batch.entries.size()));
        }
        void applyPersistentItemUpdate(format::PersistentItemUpdateEntry const& entry) override {
            events.push_back(entry.itemNbt);
        }
        void endSnapshot(int32_t index) override { events.push_back("end" + std::to_string(index)); }
    } backend;
    backend.supportsPersistentChunks = true;

    auto spawn = [](uint64_t id) {
        MinimalAddPlayerSpec spec{};
        spec.uuid      = kAliceUuid;
        spec.uuid[0]   = static_cast<uint8_t>(id);
        spec.runtimeId = id;
        spec.uniqueId  = static_cast<int64_t>(id);
        spec.name      = std::to_string(id);
        return ports::packetCodec().encodeMinimalAddPlayer(spec);
    };
    auto segment = [&](int index) {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
        writer.writeGamePacket(PacketIds::AddPlayer, spawn(index == 0 ? 101 : 201));
        writer.writeGamePacket(PacketIds::AddPlayer, spawn(index == 0 ? 102 : 202));
        writer.startAction(ActionNames::PersistentChunkCached);
        writer.stream().writeVarInt(index);
        writer.finishAction(ActionNames::PersistentChunkCached);
        writer.startAction(ActionNames::PersistentBlockUpdate);
        format::writePersistentBlockUpdates(
            writer.stream(),
            format::PersistentBlockUpdates{
                .dimensionId = 0,
                .entries     = {format::PersistentBlockUpdateEntry{1, 64, 2, 0u, "block"}},
            }
        );
        writer.finishAction(ActionNames::PersistentBlockUpdate);
        writer.startAction(ActionNames::PersistentItemUpdate);
        format::writePersistentItemUpdates(
            writer.stream(),
            format::PersistentItemUpdates{
                .entries = {format::PersistentItemUpdateEntry{
                    101,
                    101ULL,
                    format::PersistentItemSlotKind::MainHand,
                    true,
                    index == 0 ? "earlyItem" : "lateItem"
                }},
            }
        );
        writer.finishAction(ActionNames::PersistentItemUpdate);
        writer.endSnapshot();
        writer.writeNextTick();
        return writer.popBuffer();
    };
    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "rewind-uuid";
    meta.name            = "Rewind";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 2;
    meta.gameVersion     = "1.26.10";
    meta.protocolVersion = 900;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});
    meta.chunks.insert("chunk_1.bin", format::PlaybackChunkMeta{1, false});
    FakeZipArchive zip;
    std::string    cache, err;
    ASSERT_TRUE(format::encodeChunkCache({"earlyChunk", "lateChunk"}, cache));
    ASSERT_TRUE(zip.writeArchive(
        "memory/rewind.playback",
        {
            ports::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())},
            ports::ZipWriteEntry{"chunk_0.bin",              toByteVector(segment(0))   },
            ports::ZipWriteEntry{"chunk_1.bin",              toByteVector(segment(1))   },
            ports::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)        },
    },
        err
    )) << err;

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, "memory/rewind.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.seekToTick(1, backend, &err)) << err;
    ASSERT_EQ(dispatch.roster().size(), 2u);
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(201));
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(202));
    auto const late = dispatch.roster().toWorldEntities();
    for (auto const& player : late) {
        ASSERT_TRUE(dispatch.resolveSubjectRawId(player.choice).has_value());
    }

    backend.events.clear();
    backend.gamePackets.clear();
    ASSERT_TRUE(dispatch.seekToTick(0, backend, &err)) << err;
    std::vector<std::string> const expected{"begin0", "player", "player", "earlyChunk", "blocks1", "earlyItem", "end0"};
    EXPECT_EQ(backend.events, expected);
    ASSERT_EQ(backend.gamePackets.size(), 2u);
    EXPECT_EQ(backend.gamePackets[0].second, spawn(101));
    EXPECT_EQ(backend.gamePackets[1].second, spawn(102));
    EXPECT_EQ(dispatch.roster().size(), 2u);
    EXPECT_TRUE(dispatch.roster().isKnownPlayer(101));
    EXPECT_TRUE(dispatch.roster().isKnownPlayer(102));
    EXPECT_FALSE(dispatch.roster().resolveRuntimeId(201).has_value());
    EXPECT_FALSE(dispatch.roster().resolveRuntimeId(202).has_value());
    for (auto const& player : late) {
        EXPECT_FALSE(dispatch.resolveSubjectRawId(player.choice).has_value());
    }
}

TEST(PlaybackArchiveReaderTest, ReadsPersistentSnapshotAndTickUpdatesAndChunkMetadata) {
    namespace ActionNames = core::action::ActionNames;

    format::PersistentBlockUpdates snapBlockBatch{
        .dimensionId = 1,
        .entries     = {format::PersistentBlockUpdateEntry{1, 64, 2, 0u, "snap_blk"}},
    };
    format::PersistentItemUpdates snapItems{
        .entries = {
            format::PersistentItemUpdateEntry{10, 20ULL, format::PersistentItemSlotKind::MainHand, true, "snap_item"}
        },
    };
    format::PersistentBlockUpdates tickBlockBatch{
        .dimensionId = 2,
        .entries     = {format::PersistentBlockUpdateEntry{3, 65, 4, 1u, "tick_blk"}},
    };

    std::string chunk0Bytes;
    {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});

        writer.startAction(ActionNames::PersistentChunkCached);
        writer.stream().writeVarInt(0);
        writer.finishAction(ActionNames::PersistentChunkCached);

        writer.startAction(ActionNames::PersistentBlockUpdate);
        format::writePersistentBlockUpdates(writer.stream(), snapBlockBatch);
        writer.finishAction(ActionNames::PersistentBlockUpdate);

        writer.startAction(ActionNames::PersistentItemUpdate);
        format::writePersistentItemUpdates(writer.stream(), snapItems);
        writer.finishAction(ActionNames::PersistentItemUpdate);
        writer.endSnapshot();

        writer.startAction(ActionNames::PersistentBlockUpdate);
        format::writePersistentBlockUpdates(writer.stream(), tickBlockBatch);
        writer.finishAction(ActionNames::PersistentBlockUpdate);
        writer.writeNextTick();
        chunk0Bytes = writer.popBuffer();
    }

    std::string chunk1Bytes;
    {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 1, .dimensionName = "nether"});
        writer.endSnapshot();
        writer.writeNextTick();
        chunk1Bytes = writer.popBuffer();
    }

    std::string levelCacheCompressed;
    ASSERT_TRUE(format::encodeChunkCache({"persistent_chunk_0"}, levelCacheCompressed));

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "r2-reader-persistent-uuid";
    meta.name            = "R2ReaderPersistent";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 2;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});
    meta.chunks.insert("chunk_1.bin", format::PlaybackChunkMeta{1, false});

    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(zip.writeArchive(
        "memory/r2_reader_persistent.playback",
        {
            ports::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())       },
            ports::ZipWriteEntry{"chunk_0.bin",              toByteVector(chunk0Bytes)         },
            ports::ZipWriteEntry{"chunk_1.bin",              toByteVector(chunk1Bytes)         },
            ports::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(levelCacheCompressed)},
    },
        err
    )) << err;

    format::PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zip, "memory/r2_reader_persistent.playback", &err)) << err;
    EXPECT_EQ(reader.chunkCount(), 2);
    ASSERT_EQ(reader.snapshotContexts().size(), 2u);
    EXPECT_EQ(reader.snapshotContexts()[0].dimensionId, 0);
    EXPECT_EQ(reader.snapshotContexts()[1].dimensionId, 1);

    format::ReplaySnapshotBatch snap0;
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snap0, &err)) << err;
    EXPECT_EQ(reader.currentChunkIndex(), 0);
    EXPECT_FALSE(reader.hasPendingChunkBoundary());

    ASSERT_EQ(snap0.persistentChunks.size(), 1u);
    EXPECT_EQ(snap0.persistentChunks[0], "persistent_chunk_0");
    ASSERT_EQ(snap0.persistentBlockUpdateBatches.size(), 1u);
    EXPECT_EQ(snap0.persistentBlockUpdateBatches[0].dimensionId, 1);
    ASSERT_EQ(snap0.persistentBlockUpdateBatches[0].entries.size(), 1u);
    EXPECT_EQ(snap0.persistentBlockUpdateBatches[0].entries[0].blockNbt, "snap_blk");
    ASSERT_EQ(snap0.persistentBlockUpdates.size(), 1u);
    EXPECT_EQ(snap0.persistentBlockUpdates[0].blockNbt, "snap_blk");
    ASSERT_EQ(snap0.persistentItemUpdates.size(), 1u);
    EXPECT_EQ(snap0.persistentItemUpdates[0].itemNbt, "snap_item");

    format::ReplayTickBatch tick0;
    bool                    reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(tick0, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(tick0.persistentBlockUpdateBatches.size(), 1u);
    EXPECT_EQ(tick0.persistentBlockUpdateBatches[0].dimensionId, 2);
    ASSERT_EQ(tick0.persistentBlockUpdates.size(), 1u);
    EXPECT_EQ(tick0.persistentBlockUpdates[0].blockNbt, "tick_blk");
    EXPECT_TRUE(reader.hasPendingChunkBoundary());

    format::ReplaySnapshotBatch snap1;
    ASSERT_TRUE(reader.loadChunkSnapshot(1, snap1, &err)) << err;
    EXPECT_EQ(reader.currentChunkIndex(), 1);
    EXPECT_FALSE(reader.hasPendingChunkBoundary());

    format::ReplayTickBatch tick1;
    ASSERT_TRUE(reader.readNextTick(tick1, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_FALSE(reader.hasPendingChunkBoundary());
}

format::PersistentChunkColumn makeTerrainColumn(int32_t x) {
    return format::PersistentChunkColumn{
        .chunkX           = x,
        .chunkZ           = -7,
        .dimensionId      = 0,
        .biomesAndBorders = "bio",
        .subChunks        = {{.serializedSubChunk = "data"}},
    };
}

TEST(ReplayArchiveDispatchTest, SuppressesNativeChunksCrossVersionOnlyWhenBackendSupportsPersistentChunks) {
    namespace ActionNames = core::action::ActionNames;
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost(host);
    auto const             snapColumn     = makeTerrainColumn(4);
    auto const             tickColumn     = makeTerrainColumn(5);
    auto const             nativeSnap     = ports::packetCodec().encodePersistentChunkPackets(snapColumn);
    auto const             nativeTick     = ports::packetCodec().encodePersistentChunkPackets(tickColumn);
    auto const             persistentSnap = format::encodePersistentChunkColumn(snapColumn);
    auto const             persistentTick = format::encodePersistentChunkColumn(tickColumn);

    format::PersistentBlockUpdates snapBlockBatch{
        .dimensionId = -1,
        .entries     = {format::PersistentBlockUpdateEntry{1, 2, 3, 0u, "snap_block"}},
    };
    format::PersistentItemUpdates snapItems{
        .entries = {
            format::PersistentItemUpdateEntry{11, 22ULL, format::PersistentItemSlotKind::Offhand, true, "snap_item"}
        },
    };
    format::PersistentBlockUpdates tickBlockBatch{
        .dimensionId = 1,
        .entries     = {format::PersistentBlockUpdateEntry{4, 5, 6, 0u, "tick_block"}},
    };
    format::PersistentItemUpdates tickItems{
        .entries = {
            format::PersistentItemUpdateEntry{33, 44ULL, format::PersistentItemSlotKind::ArmorHead, true, "tick_item"}
        },
    };

    std::string chunk0Bytes;
    {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
        writer.writeGamePacket(PacketIds::FullChunkData, nativeSnap.levelChunkPayload);
        writer.writeGamePacket(PacketIds::SubChunkPacket, nativeSnap.subChunkPayload);

        writer.startAction(ActionNames::PersistentChunkCached);
        writer.stream().writeVarInt(0);
        writer.finishAction(ActionNames::PersistentChunkCached);

        writer.startAction(ActionNames::PersistentBlockUpdate);
        format::writePersistentBlockUpdates(writer.stream(), snapBlockBatch);
        writer.finishAction(ActionNames::PersistentBlockUpdate);

        writer.startAction(ActionNames::PersistentItemUpdate);
        format::writePersistentItemUpdates(writer.stream(), snapItems);
        writer.finishAction(ActionNames::PersistentItemUpdate);
        writer.endSnapshot();

        writer.writeGamePacket(PacketIds::FullChunkData, nativeTick.levelChunkPayload);
        writer.writeGamePacket(PacketIds::SubChunkPacket, nativeTick.subChunkPayload);
        writer.writeGamePacket(PacketIds::SetTime, "non_chunk_pkt");

        writer.startAction(ActionNames::PersistentChunkCached);
        writer.stream().writeVarInt(1);
        writer.finishAction(ActionNames::PersistentChunkCached);

        writer.startAction(ActionNames::PersistentBlockUpdate);
        format::writePersistentBlockUpdates(writer.stream(), tickBlockBatch);
        writer.finishAction(ActionNames::PersistentBlockUpdate);

        writer.startAction(ActionNames::PersistentItemUpdate);
        format::writePersistentItemUpdates(writer.stream(), tickItems);
        writer.finishAction(ActionNames::PersistentItemUpdate);
        writer.writeNextTick();
        chunk0Bytes = writer.popBuffer();
    }

    std::string levelCacheCompressed;
    ASSERT_TRUE(format::encodeChunkCache({persistentSnap, persistentTick}, levelCacheCompressed));

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "r2-cross-version-uuid";
    meta.name            = "R2CrossVersion";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.10";
    meta.protocolVersion = 900;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});

    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(zip.writeArchive(
        "memory/r2_cross_version.playback",
        {
            ports::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())       },
            ports::ZipWriteEntry{"chunk_0.bin",              toByteVector(chunk0Bytes)         },
            ports::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(levelCacheCompressed)},
    },
        err
    )) << err;

    {
        ReplayArchiveDispatch   dispatch;
        R2ContractReplayBackend backend;
        backend.supportsPersistentChunks = true;
        ASSERT_TRUE(dispatch.open(zip, "memory/r2_cross_version.playback", "1.26.60", 944, &err)) << err;
        EXPECT_TRUE(dispatch.usingPersistentChunks());
        ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
        ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;

        ASSERT_EQ(backend.gamePackets.size(), 1u);
        EXPECT_EQ(backend.gamePackets[0].first, PacketIds::SetTime);
        EXPECT_EQ(backend.gamePackets[0].second, "non_chunk_pkt");

        ASSERT_EQ(backend.persistentChunks.size(), 2u);
        EXPECT_EQ(backend.persistentChunks[0], persistentSnap);
        EXPECT_EQ(backend.persistentChunks[1], persistentTick);

        ASSERT_EQ(backend.persistentBlockUpdateBatches.size(), 2u);
        EXPECT_EQ(backend.persistentBlockUpdateBatches[0].dimensionId, -1);
        EXPECT_EQ(backend.persistentBlockUpdateBatches[1].dimensionId, 1);

        ASSERT_EQ(backend.persistentItemUpdates.size(), 2u);
        EXPECT_EQ(backend.persistentItemUpdates[0].itemNbt, "snap_item");
        EXPECT_EQ(backend.persistentItemUpdates[1].itemNbt, "tick_item");
    }

    {
        ReplayArchiveDispatch   dispatch;
        R2ContractReplayBackend backend;
        backend.supportsPersistentChunks = false;
        ASSERT_TRUE(dispatch.open(zip, "memory/r2_cross_version.playback", "1.26.60", 944, &err)) << err;
        EXPECT_TRUE(dispatch.usingPersistentChunks());
        ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
        ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;

        EXPECT_TRUE(backend.persistentChunks.empty());
        ASSERT_EQ(backend.gamePackets.size(), 5u);
        EXPECT_EQ(backend.gamePackets[0].first, PacketIds::FullChunkData);
        EXPECT_EQ(backend.gamePackets[1].first, PacketIds::SubChunkPacket);
        EXPECT_EQ(backend.gamePackets[2].first, PacketIds::FullChunkData);
        EXPECT_EQ(backend.gamePackets[3].first, PacketIds::SubChunkPacket);
        EXPECT_EQ(backend.gamePackets[4].first, PacketIds::SetTime);
    }
}

TEST(ReplayArchiveDispatchTest, PersistentSubChunkLeavesUncoveredNativeHeightInSameColumn) {
    namespace ActionNames = core::action::ActionNames;
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost(host);
    auto const             column     = makeTerrainColumn(4);
    auto const             persistent = format::encodePersistentChunkColumn(column);
    auto                   native     = column;
    native.subChunks.push_back({.offsetY = 1, .serializedSubChunk = "upper"});
    auto const packet = ports::packetCodec().encodePersistentChunkPackets(native);
    ASSERT_FALSE(packet.subChunkPayload.empty());

    format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    writer.writeGamePacket(PacketIds::SubChunkPacket, packet.subChunkPayload);
    writer.startAction(ActionNames::PersistentChunkCached);
    writer.stream().writeVarInt(0);
    writer.finishAction(ActionNames::PersistentChunkCached);
    writer.endSnapshot();
    writer.writeNextTick();

    std::string cache;
    ASSERT_TRUE(format::encodeChunkCache({persistent}, cache));
    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "partial-terrain-uuid";
    meta.name            = "PartialTerrain";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.10";
    meta.protocolVersion = 900;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});

    FakeZipArchive              zip;
    std::filesystem::path const path{"memory/partial_terrain.playback"};
    std::string                 err;
    ASSERT_TRUE(zip.writeArchive(
        path,
        {
            ports::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())     },
            ports::ZipWriteEntry{"chunk_0.bin",              toByteVector(writer.popBuffer())},
            ports::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)             },
    },
        err
    )) << err;

    ReplayArchiveDispatch   dispatch;
    R2ContractReplayBackend backend;
    backend.supportsPersistentChunks = true;
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_EQ(backend.persistentChunks, std::vector<std::string>{persistent});
    ASSERT_EQ(backend.gamePackets.size(), 1u);
    ASSERT_EQ(backend.gamePackets.front().first, PacketIds::SubChunkPacket);
    ports::DecodedSubChunkPacket remaining;
    ASSERT_TRUE(ports::packetCodec().parseSubChunkPacket(backend.gamePackets.front().second, remaining));
    ASSERT_EQ(remaining.entries.size(), 1u);
    auto const& upper = remaining.entries.front();
    EXPECT_EQ(upper.coord, (SubChunkCoord{column.dimensionId, column.chunkX, 1, column.chunkZ}));
    ASSERT_TRUE(upper.serializedSubChunk.has_value());
    EXPECT_EQ(*upper.serializedSubChunk, "upper");
}

TEST(ReplayArchiveDispatchTest, FallsBackToNativeChunksWhenCrossVersionSnapshotLacksPersistentChunks) {
    namespace ActionNames = core::action::ActionNames;
    FakePlatformHost            host;
    ScopedFakePlatformHost      scopedHost(host);
    auto const                  native = ports::packetCodec().encodePersistentChunkPackets(makeTerrainColumn(4));
    auto const                  persistentSnap = format::encodePersistentChunkColumn(makeTerrainColumn(4));
    auto const                  persistentTick = format::encodePersistentChunkColumn(makeTerrainColumn(5));
    format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    writer.writeGamePacket(PacketIds::FullChunkData, native.levelChunkPayload);
    writer.endSnapshot();
    writer.writeGamePacket(PacketIds::SubChunkPacket, native.subChunkPayload);
    writer.writeNextTick();

    format::PlaybackChunkWriter later;
    later.writeHeader();
    later.startSnapshot();
    later.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    later.startAction(ActionNames::PersistentChunkCached);
    later.stream().writeVarInt(0);
    later.finishAction(ActionNames::PersistentChunkCached);
    later.startAction(ActionNames::PersistentBlockUpdate);
    format::writePersistentBlockUpdates(
        later.stream(),
        format::PersistentBlockUpdates{
            .dimensionId = 0,
            .entries     = {format::PersistentBlockUpdateEntry{1, 64, 2, 0u, "snap_block"}},
        }
    );
    later.finishAction(ActionNames::PersistentBlockUpdate);
    later.endSnapshot();
    later.startAction(ActionNames::PersistentChunkCached);
    later.stream().writeVarInt(1);
    later.finishAction(ActionNames::PersistentChunkCached);
    later.startAction(ActionNames::PersistentItemUpdate);
    format::writePersistentItemUpdates(
        later.stream(),
        format::PersistentItemUpdates{
            .entries = {format::PersistentItemUpdateEntry{
                10,
                20ULL,
                format::PersistentItemSlotKind::MainHand,
                true,
                "tick_item"
            }},
        }
    );
    later.finishAction(ActionNames::PersistentItemUpdate);
    later.writeNextTick();
    std::string cache;
    ASSERT_TRUE(format::encodeChunkCache({persistentSnap, persistentTick}, cache));

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "native-chunk-fallback-uuid";
    meta.name            = "NativeChunkFallback";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 2;
    meta.gameVersion     = "1.26.10";
    meta.protocolVersion = 900;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});
    meta.chunks.insert("chunk_1.bin", format::PlaybackChunkMeta{1, true});

    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(zip.writeArchive(
        "memory/native_chunk_fallback.playback",
        {
            ports::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())     },
            ports::ZipWriteEntry{"chunk_0.bin",              toByteVector(writer.popBuffer())},
            ports::ZipWriteEntry{"chunk_1.bin",              toByteVector(later.popBuffer()) },
            ports::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)             },
    },
        err
    )) << err;

    ReplayArchiveDispatch   dispatch;
    R2ContractReplayBackend backend;
    backend.supportsPersistentChunks = true;
    ASSERT_TRUE(dispatch.open(zip, "memory/native_chunk_fallback.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.usingPersistentChunks());
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    ASSERT_EQ(backend.gamePackets.size(), 1u);
    EXPECT_EQ(backend.gamePackets[0].first, PacketIds::FullChunkData);
    EXPECT_EQ(backend.gamePackets[0].second, native.levelChunkPayload);

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    ASSERT_EQ(backend.gamePackets.size(), 2u);
    EXPECT_EQ(backend.gamePackets[1].first, PacketIds::SubChunkPacket);
    EXPECT_EQ(backend.gamePackets[1].second, native.subChunkPayload);
    EXPECT_TRUE(backend.persistentChunks.empty());
    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(backend.beginSnapshotCount, 2);
    EXPECT_EQ(dispatch.appliedTick(), 2);
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    EXPECT_EQ(backend.persistentChunks, (std::vector<std::string>{persistentSnap, persistentTick}));
    ASSERT_EQ(backend.persistentBlockUpdateBatches.size(), 1u);
    ASSERT_EQ(backend.persistentBlockUpdateBatches.front().entries.size(), 1u);
    EXPECT_EQ(backend.persistentBlockUpdateBatches.front().entries.front().blockNbt, "snap_block");
    ASSERT_EQ(backend.persistentItemUpdates.size(), 1u);
    EXPECT_EQ(backend.persistentItemUpdates.front().itemNbt, "tick_item");
}

TEST(ReplayArchiveDispatchTest, SetsModRecordCatchUpFlagAndRespectsShouldDispatchMemorySounds) {
    namespace ActionNames = core::action::ActionNames;

    std::array<format::ModChannelDictEntry, 1> const dictEntries{
        format::ModChannelDictEntry{1u, 0u, 1u, "test:mod"},
    };
    std::array<format::ModDataEntry, 1> const baselineEntries{
        format::ModDataEntry{1u, true, 100, {0x01}},
    };

    auto writeSound = [](format::PlaybackChunkWriter& writer, std::string_view soundName) {
        writer.startAction(ActionNames::MemorySound);
        writer.stream().writeUnsignedInt64(0x1122334455667788ULL);
        writer.stream().writeString(soundName);
        writer.stream().writeBool(false);
        writer.stream().writeFloat(0.0f);
        writer.stream().writeFloat(0.0f);
        writer.stream().writeFloat(1.0f);
        writer.stream().writeFloat(1.0f);
        writer.stream().writeBool(false);
        writer.stream().writeBool(false);
        writer.finishAction(ActionNames::MemorySound);
    };

    std::string chunk0Bytes;
    {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
        writer.startAction(ActionNames::ModChannelDict);
        format::writeModChannelDict(writer.stream(), dictEntries);
        writer.finishAction(ActionNames::ModChannelDict);
        writer.startAction(ActionNames::ModStateBaseline);
        format::writeModStateBaseline(writer.stream(), baselineEntries);
        writer.finishAction(ActionNames::ModStateBaseline);
        writer.endSnapshot();

        writer.startAction(ActionNames::ModData);
        format::writeModData(writer.stream(), format::ModDataEntry{1u, false, 100, {0x02}});
        writer.finishAction(ActionNames::ModData);
        writeSound(writer, "sound.tick0");
        writer.writeNextTick();

        writer.startAction(ActionNames::ModData);
        format::writeModData(writer.stream(), format::ModDataEntry{1u, false, 100, {0x03}});
        writer.finishAction(ActionNames::ModData);
        writeSound(writer, "sound.tick1");
        writer.writeNextTick();

        chunk0Bytes = writer.popBuffer();
    }

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "r2-mod-sound-uuid";
    meta.name            = "R2ModSound";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 2;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{2, false});

    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(zip.writeArchive(
        "memory/r2_mod_sound.playback",
        {
            ports::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())},
            ports::ZipWriteEntry{"chunk_0.bin",   toByteVector(chunk0Bytes)  },
    },
        err
    )) << err;

    ReplayArchiveDispatch   dispatch;
    R2ContractReplayBackend backend;
    backend.dispatchMemorySounds = false;
    ASSERT_TRUE(dispatch.open(zip, "memory/r2_mod_sound.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;

    ASSERT_EQ(backend.modRecords.size(), 1u);
    EXPECT_TRUE(backend.modRecords[0].isBaseline);
    EXPECT_FALSE(backend.modRecords[0].catchUp);
    EXPECT_EQ(backend.modRecords[0].payload, (std::vector<uint8_t>{0x01}));

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    ASSERT_EQ(backend.modRecords.size(), 2u);
    EXPECT_FALSE(backend.modRecords[1].isBaseline);
    EXPECT_FALSE(backend.modRecords[1].catchUp);
    EXPECT_EQ(backend.modRecords[1].payload, (std::vector<uint8_t>{0x02}));
    EXPECT_TRUE(backend.memorySounds.empty());

    ASSERT_TRUE(dispatch.stepTicks(1, backend, true, &err)) << err;
    ASSERT_EQ(backend.modRecords.size(), 3u);
    EXPECT_FALSE(backend.modRecords[2].isBaseline);
    EXPECT_TRUE(backend.modRecords[2].catchUp);
    EXPECT_EQ(backend.modRecords[2].payload, (std::vector<uint8_t>{0x03}));
    EXPECT_TRUE(backend.memorySounds.empty());
}

TEST(ReplayArchiveDispatchTest, DefersAndFlushesSnapshotWhenBackendReturnsDeferred) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeForwardSeekArchive(zip, "memory/r2_deferred_snapshot.playback", &err)) << err;

    ReplayArchiveDispatch   dispatch;
    R2ContractReplayBackend backend;
    backend.deferNextSnapshot = true;

    ASSERT_TRUE(dispatch.open(zip, "memory/r2_deferred_snapshot.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(backend.beginSnapshotCount, 0);
    EXPECT_EQ(backend.endSnapshotCount, 0);

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(backend.tickAdvancedCount, 0);
    EXPECT_EQ(dispatch.appliedTick(), 0);

    ASSERT_TRUE(dispatch.flushDeferredSnapshot(backend, &err)) << err;
    EXPECT_FALSE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.endSnapshotCount, 1);

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    EXPECT_EQ(backend.tickAdvancedCount, 1);
    EXPECT_EQ(dispatch.appliedTick(), 1);
}

TEST(ReplayArchiveDispatchTest, InterruptsAndResumesMidTickWithoutReplayingPackets) {
    FakeZipArchive zip;
    std::string    err;
    {
        PlaybackArchiveWriter writer;
        writer.begin(
            PlaybackArchiveWriteOptions{
                .displayName     = "InterruptResume",
                .gameVersion     = "1.26.60",
                .protocolVersion = 944,
                .ticksPerChunk   = 20,
            },
            PlaybackSnapshotContext{}
        );
        writer.recordPacket(PacketIds::SetTime, "pkt1");
        writer.recordPacket(PacketIds::SetTime, "pkt2");
        writer.recordPacket(PacketIds::SetTime, "pkt3");
        EntityMoveSample const move{
            .actorUniqueId = kRecordedPlayerUniqueId,
            .x             = 5.0f,
            .y             = 64.0f,
            .z             = -3.0f,
            .onGround      = true,
            .isPlayer      = true,
        };
        writer.recordMoveEntities(std::span{&move, 1});
        writer.recordTick();
        ASSERT_TRUE(writer.finishAndSave(zip, "memory/r2_interrupt_tick.playback", &err)) << err;
    }

    ReplayArchiveDispatch   dispatch;
    R2ContractReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/r2_interrupt_tick.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;

    backend.interruptAfterFirstGamePacket = true;
    bool reachedEnd                       = false;
    ASSERT_TRUE(dispatch.stepOneTick(backend, false, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(backend.gamePackets.size(), 1u);
    EXPECT_EQ(backend.gamePackets[0].second, "pkt1");
    EXPECT_EQ(backend.tickAdvancedCount, 0);
    EXPECT_EQ(backend.entityMoveBatchCount, 0);
    EXPECT_TRUE(dispatch.hasInterruptedTick());
    EXPECT_EQ(dispatch.appliedTick(), 0);

    backend.interruptAfterFirstGamePacket = false;
    ASSERT_TRUE(dispatch.stepOneTick(backend, false, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(backend.gamePackets.size(), 3u);
    EXPECT_EQ(backend.gamePackets[0].second, "pkt1");
    EXPECT_EQ(backend.gamePackets[1].second, "pkt2");
    EXPECT_EQ(backend.gamePackets[2].second, "pkt3");
    EXPECT_EQ(backend.tickAdvancedCount, 1);
    EXPECT_EQ(backend.lastAdvancedTick, 1);
    EXPECT_EQ(backend.entityMoveBatchCount, 1);
    EXPECT_EQ(backend.entityMoveSampleCount, 1);
    EXPECT_FALSE(dispatch.hasInterruptedTick());
    EXPECT_EQ(dispatch.appliedTick(), 1);
}

// --- R2 ReplayEngine hooks & tickClientTick contract tests ---

class R2EngineHooksReplayBackend final : public playback::testing::StubReplayBackend {
public:
    ports::ReplayBackendCapabilities caps{};
    ports::ReplayWorldState          world{};

    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return caps; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override {
        callOrder.emplace_back("enterReplayWorld");
        return true;
    }
    void leaveReplayWorld() override { callOrder.emplace_back("leaveReplayWorld"); }
    void tickWorldLifecycle(float) override {
        if (onLifecycle) onLifecycle();
    }
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t id, std::string_view payload) override {
        gamePackets.emplace_back(id, std::string(payload));
    }
    [[nodiscard]] bool shouldInterruptCurrentTick() const noexcept override {
        return interruptAfterGamePacketCount > 0 && gamePackets.size() >= interruptAfterGamePacketCount;
    }

    [[nodiscard]] bool
    onArchiveOpened(ports::ReplayArchiveContext const& context, std::string* error = nullptr) override {
        ++archiveOpenedCount;
        lastArchiveContext = context;
        if (failNextArchiveOpen) {
            failNextArchiveOpen = false;
            if (error != nullptr) {
                *error = "injected archive open failure";
            }
            return false;
        }
        return true;
    }
    [[nodiscard]] bool hasPendingReload() const noexcept override { return pendingReload; }
    [[nodiscard]] bool schedulePendingReload(
        std::filesystem::path const& filePath,
        int                          restoreTick,
        std::string*                 error = nullptr
    ) override {
        callOrder.emplace_back("schedulePendingReload");
        if (failNextScheduleReload) {
            failNextScheduleReload = false;
            if (error != nullptr) {
                *error = "injected schedule reload failure";
            }
            return false;
        }
        pendingReload  = true;
        lastReloadPath = filePath;
        lastReloadTick = restoreTick;
        return true;
    }
    void mergeCompatibilityStats(format::ReplayCompatibilityReport& report) const override {
        report.droppedPackets  += mergeDroppedPackets;
        report.droppedEntities += mergeDroppedEntities;
    }
    void enforceReplayWorldTime(std::optional<float> partialTickOverride) override {
        ++enforceWorldTimeCount;
        lastPartialTickOverride = partialTickOverride;
    }
    void publishCompatSnapshot() const override { ++publishCompatSnapshotCount; }

    [[nodiscard]] ports::MutationGateStatus prepareMutationForSnapshot() override {
        ++snapshotGateCalls;
        return snapshotGate;
    }
    [[nodiscard]] ports::SnapshotPrepareResult
    prepareSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const&) override {
        if (chunkIndex == failingSnapshotChunk) {
            return ports::SnapshotPrepareResult::Failed;
        }
        if (deferNextSnapshot) {
            deferNextSnapshot                = false;
            world.dimensionTransitionPending = true;
            return ports::SnapshotPrepareResult::Deferred;
        }
        return ports::SnapshotPrepareResult::Ready;
    }
    void beginSnapshot(int32_t chunkIndex, format::PlaybackSnapshotContext const&) override {
        ++beginSnapshotCount;
        lastSnapshotChunk = chunkIndex;
    }
    void endSnapshot(int32_t) override { ++endSnapshotCount; }
    void onTickAdvanced(int32_t currentTick, bool bulkSeek) override {
        tickAdvancedCalls.emplace_back(currentTick, bulkSeek);
    }

    [[nodiscard]] bool beginClientTick() override { return beginClientTickResult; }
    void               endClientTick(bool freezeLevel) override {
        ++endClientTickCount;
        lastFreezeLevel = freezeLevel;
    }
    void onWorldReady() override { ++onWorldReadyCount; }
    [[nodiscard]] ports::InjectionDrainStatus
    drainPendingInjection(std::optional<std::chrono::steady_clock::time_point>, bool) override {
        return drainResult;
    }
    [[nodiscard]] bool chunkInjectionHoldsReplay() const noexcept override {
        return drainResult == ports::InjectionDrainStatus::HoldsReplay;
    }
    [[nodiscard]] bool isSeekDrainPending() const noexcept override { return seekDrainPending; }
    void               cancelSeekDrain() noexcept override {
        ++cancelSeekDrainCalls;
        seekDrainPending = false;
    }
    void beforePreviewTickAdvance(int nextTick) override { beforePreviewTickCalls.push_back(nextTick); }
    void afterReplayTickAdvanced(bool bulkCatchUp) override { afterReplayTickAdvancedCalls.push_back(bulkCatchUp); }

    void onSeekRequested(int targetTick, bool exportSeek, bool forceSnapshot) override {
        seekRequestedCalls.emplace_back(targetTick, exportSeek, forceSnapshot);
    }
    [[nodiscard]] bool flushSeekLandingChunks() override {
        ++flushSeekLandingChunksCount;
        return true;
    }
    void onSeekFinished(int landedTick, bool resumeAfterSeek) override {
        seekFinishedCalls.emplace_back(landedTick, resumeAfterSeek);
    }
    void setBulkSeekMode(bool active) override { bulkSeekCalls.push_back(active); }
    void syncPreviewAfterSeek() override { ++previewSyncCalls; }
    void onPausedChanged(bool paused) override { pausedChanges.push_back(paused); }
    void onSessionFailure(std::string_view reason) override { failures.emplace_back(reason); }
    [[nodiscard]] bool
    reloadReplayResourcePacks(std::filesystem::path const& path, std::string* error = nullptr) override {
        packReloads.push_back(path);
        if (failNextPackReload) {
            failNextPackReload = false;
            if (error != nullptr) {
                *error = "injected pack reload failure";
            }
            return false;
        }
        return true;
    }

    void invalidateEntityVisibility() noexcept override { ++invalidateEntityVisibilityCount; }
    void setObserverPose(keyframe::CameraRenderState const&) override { ++observerPoseCalls; }

    // Recorded state
    std::function<void()>                         onLifecycle;
    ports::MutationGateStatus                     snapshotGate{ports::MutationGateStatus::Ready};
    int                                           snapshotGateCalls{0};
    int                                           failingSnapshotChunk{-1};
    int                                           previewSyncCalls{0};
    std::vector<bool>                             bulkSeekCalls;
    std::vector<bool>                             pausedChanges;
    std::vector<std::string>                      failures;
    std::vector<std::filesystem::path>            packReloads;
    std::vector<std::string>                      callOrder;
    int                                           archiveOpenedCount{0};
    ports::ReplayArchiveContext                   lastArchiveContext{};
    bool                                          failNextArchiveOpen{false};
    bool                                          failNextPackReload{false};
    bool                                          failNextScheduleReload{false};
    bool                                          pendingReload{false};
    std::filesystem::path                         lastReloadPath;
    int                                           lastReloadTick{-1};
    uint32_t                                      mergeDroppedPackets{0};
    uint32_t                                      mergeDroppedEntities{0};
    int                                           enforceWorldTimeCount{0};
    std::optional<float>                          lastPartialTickOverride;
    mutable int                                   publishCompatSnapshotCount{0};
    bool                                          deferNextSnapshot{false};
    int                                           beginSnapshotCount{0};
    int                                           endSnapshotCount{0};
    int32_t                                       lastSnapshotChunk{-1};
    std::vector<std::pair<int32_t, bool>>         tickAdvancedCalls;
    bool                                          beginClientTickResult{true};
    int                                           endClientTickCount{0};
    bool                                          lastFreezeLevel{false};
    int                                           onWorldReadyCount{0};
    ports::InjectionDrainStatus                   drainResult{ports::InjectionDrainStatus::Idle};
    bool                                          seekDrainPending{false};
    int                                           cancelSeekDrainCalls{};
    std::vector<int>                              beforePreviewTickCalls;
    std::vector<bool>                             afterReplayTickAdvancedCalls;
    std::vector<std::tuple<int, bool, bool>>      seekRequestedCalls;
    int                                           flushSeekLandingChunksCount{0};
    std::vector<std::pair<int, bool>>             seekFinishedCalls;
    std::size_t                                   interruptAfterGamePacketCount{0};
    std::vector<std::pair<uint16_t, std::string>> gamePackets;

    int invalidateEntityVisibilityCount{0};
    int observerPoseCalls{0};
};

[[nodiscard]] bool writeMultiChunkR2Archive(
    FakeZipArchive&              zip,
    std::filesystem::path const& path,
    int                          ticksPerChunk,
    int                          chunkCount,
    bool                         includeConfigPacket,
    std::string*                 error,
    bool                         forceChunkSnapshots = false,
    bool                         includePlayer       = false
) {
    std::vector<ports::ZipWriteEntry> entries;
    format::PlaybackMeta              meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "r2-engine-hooks-uuid";
    meta.name            = "R2EngineHooks";
    meta.worldName       = "R2World";
    meta.totalTicks      = ticksPerChunk * chunkCount;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;

    for (int chunk = 0; chunk < chunkCount; ++chunk) {
        format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(
            PlaybackSnapshotContext{
                .dimensionId   = chunk % 2,
                .dimensionName = (chunk % 2 == 0) ? "overworld" : "nether",
                .x             = 12.0f + static_cast<float>(chunk),
                .y             = 65.0f,
                .z             = -4.0f,
            }
        );
        if (chunk == 0 && includeConfigPacket) {
            writer.writeConfigurationPacket(PacketIds::SetTime, "cfg_pkt");
        }
        if (includePlayer) {
            MinimalAddPlayerSpec player{};
            player.uuid      = kAliceUuid;
            player.name      = "Alice";
            player.uniqueId  = 2001;
            player.runtimeId = 5001;
            writer.writeGamePacket(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(player));
        }
        writer.endSnapshot();
        for (int t = 0; t < ticksPerChunk; ++t) {
            writer.writeGamePacket(PacketIds::SetTime, "tick_pkt");
            writer.writeNextTick();
        }
        std::string const chunkName = "chunk_" + std::to_string(chunk) + ".bin";
        meta.chunks.insert(chunkName, format::PlaybackChunkMeta{ticksPerChunk, forceChunkSnapshots && chunk > 0});
        entries.push_back(ports::ZipWriteEntry{chunkName, toByteVector(writer.popBuffer())});
    }
    entries.push_back(ports::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())});
    std::string localErr;
    bool const  ok = zip.writeArchive(path, entries, localErr);
    if (!ok && error != nullptr) *error = std::move(localErr);
    return ok;
}

TEST(ReplayArchiveDispatchTest, ChunkStartSeekSkipsCatchUpAndDeferredSeekResumesAfterFlush) {
    FakeZipArchive zip;
    std::string    err;
    auto const     path = "memory/seek_catch_up.playback";
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, 4, 2, false, &err)) << err;
    ReplayArchiveDispatch      dispatch;
    R2EngineHooksReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;

    ASSERT_TRUE(dispatch.seekToTick(4, backend, &err)) << err;
    EXPECT_EQ(dispatch.appliedTick(), 4);
    EXPECT_EQ(backend.lastSnapshotChunk, 1);
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());
    EXPECT_TRUE(backend.bulkSeekCalls.empty());
    EXPECT_EQ(backend.previewSyncCalls, 0);

    backend.deferNextSnapshot = true;
    ASSERT_TRUE(dispatch.seekToTick(2, backend, &err)) << err;
    ASSERT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(backend.beginSnapshotCount, 2);
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());
    EXPECT_TRUE(backend.bulkSeekCalls.empty());
    EXPECT_EQ(backend.previewSyncCalls, 0);

    backend.world.dimensionTransitionPending = false;
    ASSERT_TRUE(dispatch.flushDeferredSnapshot(backend, &err)) << err;
    ASSERT_FALSE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(dispatch.appliedTick(), 0);
    ASSERT_TRUE(dispatch.resumeSeekToTick(2, backend, &err)) << err;
    EXPECT_EQ(dispatch.appliedTick(), 2);
    EXPECT_EQ(
        backend.tickAdvancedCalls,
        (std::vector<std::pair<int32_t, bool>>{
            {1, false},
            {2, false}
    })
    );
    for (bool bulk : backend.bulkSeekCalls) {
        EXPECT_FALSE(bulk);
    }
}

void checkLongSeekCatchUp(bool exportSeek) {
    struct SeekBackend final : R2ContractReplayBackend {
        bool                                expectedExport{false};
        bool                                bulk{false};
        bool                                enteredBulk{false};
        std::vector<std::pair<int, bool>>   before;
        std::vector<std::pair<int, bool>>   advanced;
        std::vector<std::pair<float, bool>> moves;

        void setBulkSeekMode(bool active) override {
            if (bulk && !active) {
                EXPECT_EQ(advanced.size(), 2u);
                EXPECT_EQ(moves.size(), 1u);
            }
            enteredBulk |= active;
            bulk         = active;
        }
        void beforeSeekCatchUpTick(int tick, int target, bool exporting, bool catchUp) override {
            EXPECT_EQ(target, 42);
            EXPECT_EQ(exporting, expectedExport);
            EXPECT_EQ(catchUp, bulk);
            before.emplace_back(tick, catchUp);
        }
        void onTickAdvanced(int32_t tick, bool catchUp) override {
            EXPECT_EQ(catchUp, bulk);
            advanced.emplace_back(tick, catchUp);
        }
        void applyEntityMoves(std::span<EntityMoveSample const> samples) override {
            for (auto const& sample : samples) moves.emplace_back(sample.x, bulk);
        }
    } backend;
    backend.expectedExport = exportSeek;
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "LongSeek",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 60,
        },
        PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"}
    );
    for (int tick = 1; tick <= 42; ++tick) {
        EntityMoveSample const move{.actorUniqueId = -3001, .x = static_cast<float>(tick), .y = 64.0f};
        writer.recordMoveEntities(std::span{&move, 1});
        writer.recordTick();
    }
    FakeZipArchive        zip;
    std::string           err;
    auto const            path = "memory/long_seek.playback";
    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(writer.finishAndSave(zip, path, &err)) << err;
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    ASSERT_TRUE(dispatch.seekToTick(42, backend, ReplayArchiveDispatch::SeekOptions{.exportSeek = exportSeek}, &err))
        << err;
    EXPECT_EQ(backend.enteredBulk, !exportSeek);
    EXPECT_FALSE(backend.bulk);
    ASSERT_EQ(backend.before.size(), 42u);
    ASSERT_EQ(backend.advanced.size(), 42u);
    for (int i = 0; i < 42; ++i) {
        bool const expectedBulk = !exportSeek && i < 2;
        EXPECT_EQ(backend.before[i], std::make_pair(i, expectedBulk));
        EXPECT_EQ(backend.advanced[i], std::make_pair(i + 1, expectedBulk));
    }
    // Preview coalesces ticks 1 and 2 into a single move delivered while bulk mode is still active.
    int const firstMove = exportSeek ? 1 : 2;
    ASSERT_EQ(backend.moves.size(), exportSeek ? 42u : 41u);
    for (int tick = firstMove; tick <= 42; ++tick) {
        EXPECT_EQ(backend.moves[tick - firstMove], std::make_pair(static_cast<float>(tick), !exportSeek && tick == 2));
    }
}

TEST(ReplayArchiveDispatchTest, PreviewSeekFlushesBulkMovesBeforeFinalFortyTicks) { checkLongSeekCatchUp(false); }

TEST(ReplayArchiveDispatchTest, LongExportSeekNeverEntersBulkMode) { checkLongSeekCatchUp(true); }

TEST(ReplayEngineTest, ControlPlaneAllowsSynchronousStartFromPendingReload) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost      scopedHost(host);
    FakeZipArchive              zip;
    ScopedFakeZipArchive        scopedZip(zip);
    std::filesystem::path const path{"memory/control_plane_reload.playback"};
    std::string                 err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, 3, 1, false, &err)) << err;

    // Keep the engine and backend on the worker so a recursive lock cannot hang test teardown.
    std::packaged_task<bool()> reload([path] {
        R2EngineHooksReplayBackend backend;
        backend.caps.supportsAsyncWorldReload = true;
        ReplayEngine engine(backend);
        if (!engine.start(path) || !engine.requestReloadCurrentReplay(0) || !engine.hasPendingReload()) return false;
        bool restarted      = false;
        backend.onLifecycle = [&] {
            if (std::exchange(backend.pendingReload, false)) restarted = engine.start(backend.lastReloadPath);
        };
        engine.updateControlPlane();
        return restarted && engine.isActive() && !engine.hasPendingReload() && backend.archiveOpenedCount == 2;
    });
    auto                       finished = reload.get_future();
    std::thread                worker(std::move(reload));
    if (finished.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
        worker.detach();
        FAIL() << "Control plane stalled during synchronous replay restart";
    }
    worker.join();
    EXPECT_TRUE(finished.get());
}

TEST(ReplayEngineTest, LiveWorldExitStopsActiveSessionOnNextControlPlaneTick) {
    FakePlatformHost                     host;
    ScopedFakePlatformHost               scopedHost(host);
    playback::testing::StubReplayBackend backend;
    ReplayEngine                         engine(backend);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    engine.notifyLiveWorldExited();
    EXPECT_TRUE(engine.isActive());
    engine.updateControlPlane();
    EXPECT_FALSE(engine.isActive());
}

TEST(ReplayEngineTest, NewLiveSessionIgnoresStaleWorldExit) {
    FakePlatformHost                     host;
    ScopedFakePlatformHost               scopedHost(host);
    playback::testing::StubReplayBackend backend;
    ReplayEngine                         engine(backend);
    engine.notifyLiveWorldExited();
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    engine.updateControlPlane();
    EXPECT_TRUE(engine.isActive());
    engine.exitLiveSession();
}

TEST(ReplayEngineTest, SynchronousLiveSeekAndExportCutNeverArmBackendDrain) {
    struct Backend final : playback::testing::StubReplayBackend {
        bool drain{};
        void onSeekRequested(int, bool, bool) override { drain = true; }
        bool isSeekDrainPending() const noexcept override { return drain; }
        bool isReplaySettled() const override { return !drain; }
    } backend;
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost(host);
    ReplayEngine           engine(backend);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    engine.requestSeek(17);
    EXPECT_EQ(engine.getAppliedReplayTick(), 17);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_FALSE(engine.isSeekDrainPending());
    ASSERT_TRUE(engine.beginExportTimeline(17));
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_TRUE(engine.beginExportCutSeek(31, true));
    EXPECT_EQ(engine.getAppliedReplayTick(), 31);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_FALSE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.prepareExportTick(31), ports::ReplayExportTickState::Ready);
    engine.endExportTimeline();
    engine.exitLiveSession();
}

TEST(ReplayEngineTest, ContinuousLiveExportAdvancesPausedClockSynchronously) {
    FakePlatformHost                     host;
    ScopedFakePlatformHost               scopedHost(host);
    playback::testing::StubReplayBackend backend;
    ReplayEngine                         engine(backend);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.beginExportTimeline(17));
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_EQ(engine.getAppliedReplayTick(), 17);
    EXPECT_EQ(engine.prepareExportTick(18), ports::ReplayExportTickState::Ready);
    EXPECT_EQ(engine.getCurrentTick(), 18);
    EXPECT_EQ(engine.getAppliedReplayTick(), 18);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_TRUE(engine.isPaused());
    engine.endExportTimeline();
    engine.exitLiveSession();
}

TEST(ReplayEngineTest, ControlPlaneMeasuresElapsedTimeAndRefreshesBaselineOnFrame) {
    struct Backend final : playback::testing::StubReplayBackend {
        std::vector<float> deltas;
        void               tickWorldLifecycle(float dtSeconds) override { deltas.push_back(dtSeconds); }
    } backend;
    ReplayEngine engine{backend};
    using Clock = std::chrono::steady_clock;
    engine.updateControlPlane();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    engine.updateControlPlane();
    ASSERT_EQ(backend.deltas.size(), 2u);
    EXPECT_GT(backend.deltas.back(), 0.0f);

    // Bound the next delta by measured wall time so scheduling delays cannot cause a false failure.
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    auto const beforeFrame = Clock::now();
    engine.tickFrame(0.05f);
    engine.updateControlPlane();
    auto const sinceFrame = std::chrono::duration<float>(Clock::now() - beforeFrame).count();
    ASSERT_EQ(backend.deltas.size(), 4u);
    EXPECT_FLOAT_EQ(backend.deltas[2], 0.05f);
    EXPECT_GE(backend.deltas[3], 0.0f);
    EXPECT_LE(backend.deltas[3], sinceFrame);
}

struct FrameReplayTestSession {
    FakePlatformHost           host;
    ScopedFakePlatformHost     scopedHost{host};
    FakeZipArchive             zip;
    ScopedFakeZipArchive       scopedZip{zip};
    R2EngineHooksReplayBackend backend;
    ReplayEngine               engine{backend};
    std::filesystem::path      path{"memory/frame_replay.playback"};

    FrameReplayTestSession() {
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        backend.world        = {.active = true, .joined = true, .ready = true};
    }

    void start(int ticksPerChunk, int chunkCount, bool forceChunkSnapshots = false) {
        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, ticksPerChunk, chunkCount, false, &err, forceChunkSnapshots))
            << err;
        ASSERT_TRUE(engine.start(path));
    }
};

TEST(ReplayEngineTest, CancellingPendingArchiveCutClearsBackendDrainWithoutRestoreSeek) {
    FrameReplayTestSession session;
    auto&                  engine  = session.engine;
    auto&                  backend = session.backend;
    backend.world.networkReady     = true;
    session.start(8, 1);
    ASSERT_TRUE(engine.beginExportTimeline(0));
    engine.tickFrame(0.0f);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    backend.seekRequestedCalls.clear();
    ASSERT_TRUE(engine.beginExportCutSeek(5, true));
    ASSERT_EQ(backend.seekRequestedCalls.size(), 1u);
    ASSERT_EQ(backend.seekRequestedCalls.front(), std::make_tuple(5, true, true));
    backend.seekDrainPending = true;
    ASSERT_TRUE(engine.isSeekPending());
    auto const cancellations = backend.cancelSeekDrainCalls;

    engine.endExportTimeline();
    EXPECT_EQ(backend.cancelSeekDrainCalls, cancellations + 1);
    EXPECT_FALSE(backend.isSeekDrainPending());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_EQ(backend.seekRequestedCalls.size(), 1u);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
}

TEST(ReplayEngineTest, ExportCapturesCommittedBoundaryBeforeNextChunkSnapshotIsReady) {
    using TickState = ports::ReplayExportTickState;
    FrameReplayTestSession session;
    auto&                  engine      = session.engine;
    session.backend.world.networkReady = true;
    session.start(2, 2, true);
    ASSERT_TRUE(engine.beginExportTimeline(0));
    engine.tickFrame(0.0f);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_EQ(engine.prepareExportTick(1), TickState::Ready);
    session.backend.snapshotGate = ports::MutationGateStatus::Wait;
    EXPECT_EQ(engine.prepareExportTick(2), TickState::Ready);
    ASSERT_EQ(engine.getAppliedReplayTick(), 2);
    ASSERT_TRUE(engine.hasPendingChunkBoundary());
    EXPECT_TRUE(engine.isReadyForExport());
    EXPECT_EQ(engine.prepareExportTick(2), TickState::Ready);

    EXPECT_EQ(engine.prepareExportTick(3), TickState::Waiting);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    session.backend.snapshotGate = ports::MutationGateStatus::Ready;
    EXPECT_EQ(engine.prepareExportTick(3), TickState::Ready);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    engine.endExportTimeline();
}

TEST(ReplayEngineTest, FrameWaitsAtForcedSnapshotBoundaryUntilMutationReady) {
    FrameReplayTestSession session;
    auto&                  backend = session.backend;
    auto&                  engine  = session.engine;
    session.start(2, 2, true);
    ASSERT_TRUE(engine.setPaused(false));
    engine.tickFrame(0.10f);
    ASSERT_TRUE(engine.hasPendingChunkBoundary());
    ASSERT_EQ(engine.getCurrentTick(), 2);
    backend.snapshotGateCalls = 0;
    backend.snapshotGate      = ports::MutationGateStatus::Wait;
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.snapshotGateCalls, 1);
    EXPECT_TRUE(engine.hasPendingChunkBoundary());
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.tickAdvancedCalls.size(), 2u);

    backend.snapshotGate = ports::MutationGateStatus::Ready;
    engine.tickFrame(0.05f);
    EXPECT_GT(backend.snapshotGateCalls, 1);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    EXPECT_EQ(backend.beginSnapshotCount, 2);
    EXPECT_EQ(backend.lastSnapshotChunk, 1);
    EXPECT_EQ(backend.tickAdvancedCalls.size(), 3u);
    EXPECT_TRUE(backend.failures.empty());
}

TEST(ReplayEngineTest, FrameReportsFailedForcedSnapshotMutation) {
    FrameReplayTestSession session;
    session.start(2, 2, true);
    ASSERT_TRUE(session.engine.setPaused(false));
    session.engine.tickFrame(0.10f);
    ASSERT_TRUE(session.engine.hasPendingChunkBoundary());
    session.backend.snapshotGateCalls = 0;
    session.backend.snapshotGate      = ports::MutationGateStatus::Failed;
    session.engine.tickFrame(0.05f);
    EXPECT_EQ(session.backend.snapshotGateCalls, 1);
    ASSERT_EQ(session.backend.failures.size(), 1u);
    EXPECT_FALSE(session.backend.failures.front().empty());
    EXPECT_EQ(session.backend.beginSnapshotCount, 1);
    EXPECT_EQ(session.backend.tickAdvancedCalls.size(), 2u);
}

TEST(ReplayEngineTest, FrameSeekFinishesOnceAfterDimensionTransitionAndCatchUp) {
    FrameReplayTestSession session;
    auto&                  backend = session.backend;
    auto&                  engine  = session.engine;
    session.start(4, 2);
    backend.deferNextSnapshot = true;
    engine.requestSeek(6);
    engine.tickFrame(0.0f);
    ASSERT_TRUE(backend.world.dimensionTransitionPending);
    engine.tickFrame(0.05f);
    EXPECT_TRUE(engine.isSeekPending());
    EXPECT_EQ(backend.endSnapshotCount, 1);
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());
    EXPECT_TRUE(backend.seekFinishedCalls.empty());
    EXPECT_EQ(backend.previewSyncCalls, 0);

    backend.world.dimensionTransitionPending = false;
    engine.tickFrame(0.0f);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_EQ(engine.getAppliedReplayTick(), 6);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(backend.endSnapshotCount, 2);
    EXPECT_EQ(
        backend.tickAdvancedCalls,
        (std::vector<std::pair<int32_t, bool>>{
            {5, false},
            {6, false}
    })
    );
    EXPECT_EQ(
        backend.seekFinishedCalls,
        (std::vector<std::pair<int, bool>>{
            {6, false}
    })
    );
    EXPECT_EQ(backend.previewSyncCalls, 1);
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.seekFinishedCalls.size(), 1u);
    EXPECT_EQ(backend.previewSyncCalls, 1);
}

TEST(ReplayEngineTest, FrameWorldFailureStopsSessionAndReportsOnce) {
    FrameReplayTestSession session;
    session.start(4, 1);
    session.engine.requestSeek(2);
    session.backend.world.failed = true;
    session.engine.tickFrame(0.05f);
    EXPECT_FALSE(session.engine.isActive());
    EXPECT_FALSE(session.engine.isSeekPending());
    session.engine.tickFrame(0.05f);
    ASSERT_EQ(session.backend.failures.size(), 1u);
    EXPECT_FALSE(session.backend.failures.front().empty());
    EXPECT_TRUE(session.backend.tickAdvancedCalls.empty());
}

TEST(ReplayEngineTest, FramePausesAtFinalTickAndNotifiesBackendOnce) {
    FrameReplayTestSession session;
    session.start(4, 1);
    ASSERT_TRUE(session.engine.setPaused(false));
    session.backend.pausedChanges.clear();
    session.engine.tickFrame(0.25f);
    EXPECT_TRUE(session.engine.isPaused());
    session.engine.tickFrame(0.25f);
    EXPECT_EQ(session.engine.getCurrentTick(), 4);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 4);
    EXPECT_EQ(session.backend.pausedChanges, std::vector<bool>{true});
}

TEST(ReplayEngineTest, FrameFreezeAdvancesPlayheadThenSeeksWorldOnRelease) {
    FrameReplayTestSession session;
    session.start(8, 1);
    auto& engine = session.engine;
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.setPaused(false));
    engine.tickFrame(0.1f);
    engine.tickFrame(0.1f);
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(session.backend.tickAdvancedCalls.size(), 2u);
    EXPECT_TRUE(session.backend.seekFinishedCalls.empty());
    engine.tickFrame(0.05f);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
    EXPECT_EQ(
        session.backend.seekFinishedCalls,
        (std::vector<std::pair<int, bool>>{
            {5, true}
    })
    );
}

TEST(ReplayEngineTest, InPlaceReloadMountsAndUnmountsServerPacks) {
    FrameReplayTestSession session;
    session.backend.caps.supportsResourcePacks                = true;
    session.host.hostConfig.replay.disableServerResourcePacks = false;
    std::string err;
    ASSERT_TRUE(startArchiveWithPackPackets(
        session.engine,
        session.zip,
        session.path,
        makeResourcePacksInfoPayload(1),
        {},
        &err
    )) << err;
    ASSERT_TRUE(session.engine.replayHasServerResourcePacks());
    session.backend.packReloads.clear();
    ASSERT_TRUE(session.engine.requestReloadCurrentReplay(0));
    EXPECT_EQ(session.backend.packReloads, std::vector<std::filesystem::path>{session.path});
    session.host.hostConfig.replay.disableServerResourcePacks = true;
    ASSERT_TRUE(session.engine.requestReloadCurrentReplay(0));
    EXPECT_EQ(session.backend.packReloads, (std::vector<std::filesystem::path>{session.path, {}}));
}

TEST(ReplayEngineTest, InPlaceReloadReturnsFailureWhenInitialOrLandingSnapshotFails) {
    for (int failingChunk : {0, 1}) {
        FrameReplayTestSession session;
        session.start(4, 2);
        session.backend.failingSnapshotChunk = failingChunk;
        EXPECT_FALSE(session.engine.requestReloadCurrentReplay(6)) << failingChunk;
        EXPECT_EQ(session.backend.endSnapshotCount, 1 + failingChunk);
    }
}

TEST(ReplayEngineTest, R2ArchiveOpenCompatStatsAndPassThroughHooks) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/r2_hooks.playback", 5, 1, true, &err)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.supportsAsyncWorldReload = true;
    backend.caps.usesFreeCameraViewpoint  = true;
    backend.world                         = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};
    backend.mergeDroppedPackets           = 3;
    backend.mergeDroppedEntities          = 2;

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/r2_hooks.playback"));

    // onArchiveOpened payload
    EXPECT_EQ(backend.archiveOpenedCount, 1);
    EXPECT_EQ(backend.lastArchiveContext.filePath, std::filesystem::path("memory/r2_hooks.playback"));
    EXPECT_EQ(backend.lastArchiveContext.meta.name, "R2EngineHooks");
    EXPECT_EQ(backend.lastArchiveContext.meta.totalTicks, 5);
    EXPECT_EQ(backend.lastArchiveContext.compatibilityReport.mode, format::ReplayCompatibilityMode::SameProtocol);
    ASSERT_EQ(backend.lastArchiveContext.snapshotContexts.size(), 1u);
    EXPECT_FLOAT_EQ(backend.lastArchiveContext.snapshotContexts[0].x, 12.0f);
    ASSERT_EQ(backend.lastArchiveContext.initialConfigPackets.size(), 1u);
    EXPECT_EQ(backend.lastArchiveContext.initialConfigPackets[0].packetId, PacketIds::SetTime);
    EXPECT_EQ(backend.lastArchiveContext.initialConfigPackets[0].payload, "cfg_pkt");

    // compatibilityReport merges backend stats
    auto const report = engine.compatibilityReport();
    EXPECT_EQ(report.mode, format::ReplayCompatibilityMode::SameProtocol);
    EXPECT_EQ(report.droppedPackets, 3u);
    EXPECT_EQ(report.droppedEntities, 2u);

    // Pass-through hooks
    engine.enforceReplayWorldTime(0.25f);
    EXPECT_EQ(backend.enforceWorldTimeCount, 1);
    ASSERT_TRUE(backend.lastPartialTickOverride.has_value());
    EXPECT_FLOAT_EQ(*backend.lastPartialTickOverride, 0.25f);

    engine.publishCompatSnapshot();
    EXPECT_EQ(backend.publishCompatSnapshotCount, 1);

    // Core camera state and visibility invalidation
    engine.setFollowRecordedPlayer(true);
    EXPECT_TRUE(engine.isFollowingRecordedPlayer());

    engine.setFollowThirdPerson(true);
    EXPECT_TRUE(engine.isFollowThirdPerson());
    auto const initialDistance = engine.thirdPersonOrbitSnapshot().distance;
    engine.adjustThirdPersonOrbit(0.0f, 0.0f, 2.5f);
    EXPECT_GT(engine.thirdPersonOrbitSnapshot().distance, initialDistance);

    auto const viewpoint = engine.currentCameraViewpoint();
    ASSERT_TRUE(viewpoint.has_value());
    EXPECT_TRUE(std::isfinite(viewpoint->fov));

    int const previousInvalidations = backend.invalidateEntityVisibilityCount;
    engine.setShotSubject(std::string("ent-1"));
    EXPECT_GT(backend.invalidateEntityVisibilityCount, previousInvalidations);

    // Async reload: leaveReplayWorld must run before schedulePendingReload, and tick is clamped
    backend.callOrder.clear();
    EXPECT_FALSE(engine.hasPendingReload());
    ASSERT_TRUE(engine.requestReloadCurrentReplay(999));
    EXPECT_TRUE(engine.hasPendingReload());
    EXPECT_EQ(backend.lastReloadPath, std::filesystem::path("memory/r2_hooks.playback"));
    EXPECT_EQ(backend.lastReloadTick, 5);
    ASSERT_GE(backend.callOrder.size(), 2u);
    EXPECT_EQ(backend.callOrder[0], "leaveReplayWorld");
    EXPECT_EQ(backend.callOrder[1], "schedulePendingReload");
}

TEST(ReplayEngineTest, StartsPausedAndHoldsFirstSnapshotAtTickZeroUntilResumed) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/start_paused.playback", 3, 2, false, &err)) << err;
    R2EngineHooksReplayBackend backend;
    backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = false};
    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/start_paused.playback"));
    EXPECT_TRUE(engine.isPaused());
    EXPECT_EQ(backend.beginSnapshotCount, 0);

    backend.world.ready = true;
    engine.tickFrame(0.075f);
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.endSnapshotCount, 1);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());

    ASSERT_TRUE(engine.setPaused(false));
    engine.tickFrame(0.075f);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    engine.requestStop();
}

TEST(ReplayEngineTest, R2TickClientTickWorldReadyInjectionHoldAndDeferredSnapshot) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/r2_client_tick_wait.playback", 3, 2, false, &err)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = true;
    backend.world                   = ports::ReplayWorldState{.active = true, .joined = true, .ready = false};

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/r2_client_tick_wait.playback"));

    // World not ready yet -> no onWorldReady or initial snapshot prime
    engine.tickClientTick();
    EXPECT_EQ(backend.onWorldReadyCount, 0);
    EXPECT_EQ(backend.beginSnapshotCount, 0);

    // World becomes ready -> onWorldReady() and primes initial snapshot
    backend.world.ready = true;
    engine.tickClientTick();
    EXPECT_EQ(backend.onWorldReadyCount, 1);
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.endSnapshotCount, 1);

    // Chunk injection hold prevents tick advance until Completed
    ASSERT_TRUE(engine.setPaused(false));
    backend.drainResult = ports::InjectionDrainStatus::HoldsReplay;
    engine.tickClientTick();
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());

    backend.drainResult = ports::InjectionDrainStatus::Completed;
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);

    // Deferred snapshot on cross-chunk seek sets dimensionTransitionPending == true and waits
    backend.deferNextSnapshot = true;
    engine.requestSeek(4);
    engine.tickClientTick();
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.endSnapshotCount, 1);
    EXPECT_TRUE(backend.world.dimensionTransitionPending);

    // Still waits while dimensionTransitionPending == true
    engine.tickClientTick();
    EXPECT_EQ(backend.beginSnapshotCount, 1);
    EXPECT_EQ(backend.endSnapshotCount, 1);

    // Once dimensionTransitionPending clears, deferred snapshot flushes and seek completes
    backend.world.dimensionTransitionPending = false;
    engine.tickClientTick();
    EXPECT_EQ(backend.beginSnapshotCount, 2);
    EXPECT_EQ(backend.endSnapshotCount, 2);
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 4);

    engine.requestStop();
}

TEST(ReplayEngineTest, TickFrameHoldsClockAndPacketsUntilSeekDrainCompletes) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/seek_drain.playback", 8, 1, false, &err)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = false;
    backend.world                   = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};
    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/seek_drain.playback"));
    ASSERT_TRUE(engine.setPaused(false));
    ASSERT_FALSE(engine.isPaused());

    backend.seekDrainPending = true;
    engine.tickFrame(0.075f);
    engine.tickFrame(0.05f);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_FLOAT_EQ(engine.previewPartialTick(), 0.0f);
    EXPECT_TRUE(backend.gamePackets.empty());
    EXPECT_TRUE(backend.tickAdvancedCalls.empty());

    backend.seekDrainPending = false;
    engine.tickFrame(0.075f);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    ASSERT_EQ(backend.gamePackets.size(), 1u);
    EXPECT_EQ(backend.gamePackets[0].second, "tick_pkt");
    ASSERT_EQ(backend.tickAdvancedCalls.size(), 1u);
    EXPECT_EQ(backend.tickAdvancedCalls[0].first, 1);
    engine.requestStop();
}

TEST(ReplayEngineTest, R2TickClientTickSteppingSeekAndFreezeTrack) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/r2_client_tick_step.playback", 8, 1, false, &err)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = true;
    backend.caps.supportsSeekFreeze = true;
    backend.world                   = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/r2_client_tick_step.playback"));
    ASSERT_TRUE(engine.setPaused(false));
    EXPECT_EQ(backend.beginSnapshotCount, 1);

    // Normal 20Hz stepping
    engine.tickClientTick();
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    ASSERT_EQ(backend.beforePreviewTickCalls.size(), 2u);
    EXPECT_EQ(backend.beforePreviewTickCalls[0], 1);
    EXPECT_EQ(backend.beforePreviewTickCalls[1], 2);
    EXPECT_EQ(backend.afterReplayTickAdvancedCalls.size(), 2u);
    EXPECT_FALSE(backend.lastFreezeLevel);

    // Paused -> ticks do not advance and endClientTick(true) freezes level
    ASSERT_TRUE(engine.setPaused(true));
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_TRUE(backend.lastFreezeLevel);

    // Seek via requestSeek + tickClientTick
    ASSERT_TRUE(engine.setPaused(false));
    engine.requestSeek(6);
    ASSERT_FALSE(backend.seekRequestedCalls.empty());
    EXPECT_EQ(std::get<0>(backend.seekRequestedCalls.back()), 6);

    engine.tickClientTick();
    EXPECT_GE(backend.flushSeekLandingChunksCount, 1);
    ASSERT_FALSE(backend.seekFinishedCalls.empty());
    EXPECT_EQ(backend.seekFinishedCalls.back().first, 6);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.getAppliedReplayTick(), 6);

    // FreezeTrack: playhead advances across [2, 5) while world tick stays anchored at 2
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());

    engine.requestSeek(2);
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    ASSERT_TRUE(engine.setPaused(false));

    engine.tickClientTick();
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_TRUE(backend.lastFreezeLevel);

    engine.requestStop();
}

TEST(ReplayEngineTest, R3PrepClientTickContinuousExportAndCutSeek) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/r3_export_contract.playback", 8, 1, false, &err)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = true;
    backend.caps.supportsSeekFreeze = true;
    backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/r3_export_contract.playback"));
    ASSERT_TRUE(engine.setPaused(false));
    engine.tickClientTick();
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    EXPECT_FALSE(engine.hasDeferredSnapshot());

    ASSERT_TRUE(engine.beginExportTimeline(2));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(engine.isExportSeekRequested());

    engine.tickClientTick();
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Continuous);
    EXPECT_FALSE(engine.isExportSeekRequested());

    // Continuous export must not step synchronously inside prepareExportTick when usesClientTickLoop is true.
    EXPECT_EQ(engine.prepareExportTick(3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(engine.getCurrentTick(), 2);

    EXPECT_TRUE(engine.setPaused(false));
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.prepareExportTick(3), ports::ReplayExportTickState::Ready);

    // Cut seek notifies backend.onSeekRequested(target, true, forceSnapshot) and lands via tickClientTick().
    backend.seekRequestedCalls.clear();
    ASSERT_TRUE(engine.beginExportCutSeek(5, true));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(engine.isExportSeekRequested());
    ASSERT_EQ(backend.seekRequestedCalls.size(), 1u);
    EXPECT_EQ(backend.seekRequestedCalls[0], std::make_tuple(5, true, true));

    engine.tickClientTick();
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    EXPECT_EQ(engine.prepareExportTick(5), ports::ReplayExportTickState::Ready);

    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    engine.requestStop();
}

TEST(ReplayEngineTest, R3PrepClientTickMidTickInterruptSkipsAfterAdvanceUntilResumed) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    {
        PlaybackArchiveWriter writer;
        writer.begin(
            PlaybackArchiveWriteOptions{
                .displayName     = "R3MidTickInterrupt",
                .gameVersion     = "1.26.60",
                .protocolVersion = 944,
                .ticksPerChunk   = 20,
            },
            PlaybackSnapshotContext{}
        );
        for (int t = 0; t < 4; ++t) {
            writer.recordPacket(PacketIds::SetTime, "p1");
            writer.recordPacket(PacketIds::SetTime, "p2");
            writer.recordTick();
        }
        ASSERT_TRUE(writer.finishAndSave(zip, "memory/r3_mid_tick_interrupt.playback", &err)) << err;
    }

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = true;
    backend.caps.supportsSeekFreeze = true;
    backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/r3_mid_tick_interrupt.playback"));
    ASSERT_TRUE(engine.setPaused(false));
    engine.tickClientTick();
    backend.gamePackets.clear();
    backend.afterReplayTickAdvancedCalls.clear();

    // Preview mid-tick interrupt: afterReplayTickAdvanced is skipped until the resumed tick finishes.
    backend.interruptAfterGamePacketCount = 1;
    engine.tickClientTick();
    EXPECT_EQ(backend.gamePackets.size(), 1u);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_TRUE(backend.afterReplayTickAdvancedCalls.empty());

    backend.interruptAfterGamePacketCount = 0;
    engine.tickClientTick();
    EXPECT_EQ(backend.gamePackets.size(), 2u);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(backend.afterReplayTickAdvancedCalls.size(), 1u);

    // Seek mid-tick interrupt: afterReplayTickAdvanced is skipped until the resumed tick finishes.
    backend.gamePackets.clear();
    backend.afterReplayTickAdvancedCalls.clear();
    backend.interruptAfterGamePacketCount = 1;
    engine.requestSeek(3);
    engine.tickClientTick();
    EXPECT_EQ(backend.gamePackets.size(), 1u);
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.activeSeekTarget(), 3);
    EXPECT_TRUE(backend.afterReplayTickAdvancedCalls.empty());

    backend.interruptAfterGamePacketCount = 0;
    engine.tickClientTick();
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    EXPECT_EQ(backend.afterReplayTickAdvancedCalls.size(), 1u);

    engine.requestStop();
}

class PreviewAndExportCameraReplayBackend final : public playback::testing::StubReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override {
        ports::ReplayBackendCapabilities caps;
        caps.usesClientTickLoop      = false;
        caps.usesFreeCameraViewpoint = usesFreeCameraViewpoint;
        return caps;
    }
    void                                          setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override {
        world.active       = true;
        world.joined       = true;
        world.ready        = true;
        world.networkReady = true;
        return true;
    }

    void                                  leaveReplayWorld() override { world = {}; }
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return world; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}

    [[nodiscard]] ports::LivePose readLivePose() const noexcept override { return livePose; }
    void                          clearCameraOverride() noexcept override {
        observer.reset();
        ++clearOverrideCalls;
    }

    void setObserverPose(keyframe::CameraRenderState const& pose) override {
        observer = pose;
        ++observerPoseCalls;
    }

    void moveExportObserver(keyframe::CameraRenderState const& pose) override {
        exportObserver = pose;
        ++exportObserverCalls;
    }

    void onExportTimeline(bool active) override { exportTimelineActive = active; }

    bool                                       usesFreeCameraViewpoint{false};
    ports::LivePose                            livePose{};
    int                                        clearOverrideCalls{0};
    ports::ReplayWorldState                    world{};
    std::optional<keyframe::CameraRenderState> observer;
    int                                        observerPoseCalls{0};
    std::optional<keyframe::CameraRenderState> exportObserver;
    int                                        exportObserverCalls{0};
    bool                                       exportTimelineActive{false};
};

[[nodiscard]] bool
writeMultiTickRecordedMotionArchive(FakeZipArchive& zip, std::filesystem::path const& path, std::string* error) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "PreviewSamplerMotion",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        PlaybackSnapshotContext{
            .dimensionId = 0,
            .x           = 0.0f,
            .y           = 64.0f,
            .z           = 0.0f,
            .hasView     = true,
            .viewX       = 0.0f,
            .viewY       = 65.62f,
            .viewZ       = 0.0f,
            .viewYaw     = 0.0f,
            .viewPitch   = 0.0f,
        }
    );
    for (int t = 0; t < 6; ++t) {
        EntityMoveSample const move{
            .actorUniqueId = kRecordedPlayerUniqueId,
            .x             = static_cast<float>(t) * 10.0f,
            .y             = 64.0f,
            .z             = static_cast<float>(t) * 5.0f,
            .pitch         = 0.0f,
            .yaw           = 45.0f,
            .headYaw       = 45.0f,
            .bodyYaw       = 45.0f,
            .onGround      = true,
            .isPlayer      = true,
        };
        writer.recordMoveEntities(std::span{&move, 1});
        writer.recordTick();
    }
    return writer.finishAndSave(zip, path, error);
}

TEST(ReplayEngineTest, NativeEditReleasesCameraAfterSyncWhilePausedAndPlaying) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);
    std::string            err;
    auto const             path = "memory/native_edit_motion.playback";
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(zip, path, &err)) << err;

    for (bool const freeViewpoint : {false, true}) {
        PreviewAndExportCameraReplayBackend backend;
        backend.usesFreeCameraViewpoint = freeViewpoint;
        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start(path));
        ASSERT_TRUE(engine.isPaused());
        engine.setFullscreenNativeControl(true, true);

        // Acknowledge the initial observer placement with the same pose on the next frame.
        engine.tickFrame(0.05f);
        ASSERT_TRUE(backend.observer.has_value());
        auto const seed  = *backend.observer;
        backend.livePose = {seed.x, seed.y, seed.z, seed.yaw, seed.pitch, seed.fov, true};
        engine.tickFrame(0.05f);
        EXPECT_EQ(backend.clearOverrideCalls, 1);
        EXPECT_FALSE(backend.observer.has_value());

        for (bool const paused : {true, false}) {
            if (!paused) {
                ASSERT_TRUE(engine.setPaused(false));
            }
            for (int frame = 0; frame < 3; ++frame) {
                backend.livePose.x += 4.0f;
                backend.livePose.yaw += 10.0f;
                engine.tickFrame(0.05f);
                EXPECT_EQ(engine.isPaused(), paused);
                EXPECT_EQ(engine.getCurrentTick(), paused ? 0 : frame + 1);
                EXPECT_EQ(engine.getAppliedReplayTick(), paused ? 0 : frame + 1);
                EXPECT_EQ(backend.observerPoseCalls, 1) << freeViewpoint << ": paused=" << paused;
                EXPECT_EQ(backend.clearOverrideCalls, 1);
                EXPECT_FALSE(engine.observerRenderSnapshot().evaluatedCamera.has_value());
                auto const pose = engine.captureClientCamera();
                ASSERT_TRUE(pose.has_value());
                EXPECT_FLOAT_EQ(pose->x, backend.livePose.x);
                EXPECT_FLOAT_EQ(pose->yaw, backend.livePose.yaw);
                if (freeViewpoint) {
                    auto const viewpoint = engine.currentCameraViewpoint();
                    ASSERT_TRUE(viewpoint.has_value());
                    EXPECT_FLOAT_EQ(viewpoint->x, backend.livePose.x);
                }
            }
        }
        engine.requestStop();
    }
}

TEST(ReplayEngineTest, PreviewFollowAndExportRetainCameraOwnershipDuringNativeEdit) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);
    std::string            err;
    auto const             path = "memory/native_edit_owners.playback";
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(zip, path, &err)) << err;

    for (bool const freeViewpoint : {false, true}) {
        PreviewAndExportCameraReplayBackend backend;
        backend.usesFreeCameraViewpoint = freeViewpoint;
        backend.livePose                = {500.0f, 70.0f, 10.0f, 0.0f, 0.0f, 70.0f, true};
        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start(path));
        ASSERT_TRUE(engine.setPaused(false));
        engine.setFullscreenNativeControl(true, false);
        auto const timeline = makeSingleKeyframeTimeline();
        keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
        for (int frame = 0; frame < 2; ++frame) {
            engine.tickFrame(0.05f);
            EXPECT_EQ(backend.observerPoseCalls, frame + 1);
            EXPECT_TRUE(keyframe::wasPreviewCameraApplied());
            EXPECT_TRUE(backend.observer.has_value());
            if (backend.observer) {
                EXPECT_FLOAT_EQ(backend.observer->x, 100.0f);
            }
        }
        engine.setFullscreenNativeControl(true, true);
        engine.tickFrame(0.0f);
        EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
        EXPECT_FALSE(backend.observer.has_value());
        EXPECT_EQ(backend.clearOverrideCalls, 1);
        keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
        keyframe::setPreviewCameraApplied(false);

        engine.setFollowRecordedPlayer(true);
        for (int frame = 0; frame < 2; ++frame) {
            engine.tickFrame(0.05f);
            auto const render = engine.observerRenderSnapshot();
            EXPECT_TRUE(render.followViewActive);
            ASSERT_TRUE(render.eyeAnchor.has_value());
            ASSERT_TRUE(backend.observer.has_value());
            EXPECT_FLOAT_EQ(backend.observer->x, render.eyeAnchor->x);
            EXPECT_EQ(backend.observerPoseCalls, frame + 3);
            EXPECT_EQ(backend.clearOverrideCalls, 1);
        }

        ASSERT_TRUE(engine.beginExportTimeline(2));
        engine.tickFrame(0.0f);
        ASSERT_TRUE(engine.finishExportTimelineInitialization());
        keyframe::CameraRenderState const exportPose{123.0f, 120.0f, -300.0f, 33.0f, -12.0f, 0.0f, 50.0f};
        engine.setExportCameraViewpoint(exportPose);
        engine.updateExportObserver(exportPose);
        engine.tickFrame(0.05f);
        auto const render = engine.observerRenderSnapshot();
        ASSERT_TRUE(render.evaluatedCamera.has_value());
        EXPECT_FLOAT_EQ(render.evaluatedCamera->x, exportPose.x);
        ASSERT_TRUE(backend.exportObserver.has_value());
        EXPECT_FLOAT_EQ(backend.exportObserver->x, exportPose.x);
        EXPECT_EQ(backend.observerPoseCalls, 4);
        EXPECT_EQ(backend.clearOverrideCalls, 1);
        engine.endExportTimeline();
        engine.requestStop();
    }
}

[[nodiscard]] std::shared_ptr<playback::keyframe::CameraTimelineEvaluator>
makeCustomThirdPersonAndLookAtTimeline(ReplayEngine const& engine, int& entitySamplerCalls, int& validAnchorCalls) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 200;

    // Checked first by shotAt(): covers ticks >= 2 with Interpolated + LookAt.
    state::editing::model::CameraEntity lookAtTrack;
    lookAtTrack.id   = "cam_lookat";
    lookAtTrack.name = "LookAt";
    lookAtTrack.clips.push_back(
        state::editing::model::Clip{
            .id      = "clip_lookat",
            .inTick  = 2,
            .outTick = 10,
        }
    );
    state::editing::model::CameraKeyframe lookAtKf;
    lookAtKf.mode          = state::editing::model::CameraKeyframeMode::Interpolated;
    lookAtKf.position      = {0.0f, 75.0f, 0.0f};
    lookAtKf.fov           = 60.0f;
    lookAtKf.lookAtEnabled = true;
    lookAtKf.lookAtTarget  = "";
    lookAtTrack.keysByTick.emplace(2, lookAtKf);

    // Fallback for ticks < 2: CustomThirdPerson sampling the recorded player.
    state::editing::model::CameraEntity customTpTrack;
    customTpTrack.id   = "cam_custom_tp";
    customTpTrack.name = "CustomTP";
    customTpTrack.clips.push_back(
        state::editing::model::Clip{
            .id      = "clip_custom_tp",
            .inTick  = 0,
            .outTick = 10,
        }
    );
    state::editing::model::CameraKeyframe customTpKf;
    customTpKf.mode                     = state::editing::model::CameraKeyframeMode::ThirdPerson;
    customTpKf.thirdPersonCustom        = true;
    customTpKf.thirdPersonDistance      = 6.0f;
    customTpKf.thirdPersonYaw           = 0.0f;
    customTpKf.thirdPersonPitch         = 15.0f;
    customTpKf.thirdPersonFov           = 70.0f;
    customTpKf.thirdPersonCollideBlocks = false;
    customTpKf.subject                  = "";
    customTpTrack.keysByTick.emplace(0, customTpKf);

    project.cameras.push_back(std::move(lookAtTrack));
    project.cameras.push_back(std::move(customTpTrack));

    return std::make_shared<playback::keyframe::CameraTimelineEvaluator>(
        project,
        std::nullopt,
        false,
        std::vector<int>{},
        keyframe::SubjectViewSampler{},
        [&engine, &entitySamplerCalls, &validAnchorCalls](ReplaySampleTime const& sampleTime, std::string const& choice)
            -> std::optional<keyframe::CameraRenderState> {
            ++entitySamplerCalls;
            auto const renderTime = engine.getEntityRenderSampleTime();
            auto const anchor     = engine.sampleEntityAnchor(renderTime.value_or(sampleTime), choice);
            if (anchor.has_value()) {
                ++validAnchorCalls;
            }
            return anchor;
        }
    );
}

TEST(ReplayEngineTest, TickFramePreviewSamplesCustomThirdPersonAndLookAtWithoutDeadlock) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(zip, "memory/android_preview_deadlock.playback", &err)) << err;

    PreviewAndExportCameraReplayBackend backend;
    ASSERT_FALSE(backend.capabilities().usesClientTickLoop);

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/android_preview_deadlock.playback"));
    ASSERT_TRUE(engine.setPaused(false));

    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);

    // Tick 1: CustomThirdPerson samples getEntityRenderSampleTime() + sampleEntityAnchor() outside mMutex.
    engine.tickFrame(0.075f);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_GE(entitySamplerCalls, 1);
    EXPECT_GE(validAnchorCalls, 1);
    EXPECT_EQ(backend.observerPoseCalls, 1);
    ASSERT_TRUE(backend.observer.has_value());

    int const callsAfterCustomTp = entitySamplerCalls;
    int const anchorsAfterCustom = validAnchorCalls;

    // Tick 2: Interpolated + LookAt samples getEntityRenderSampleTime() + sampleEntityAnchor() outside mMutex.
    engine.tickFrame(0.05f);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_GT(entitySamplerCalls, callsAfterCustomTp);
    EXPECT_GT(validAnchorCalls, anchorsAfterCustom);
    EXPECT_EQ(backend.observerPoseCalls, 2);
    ASSERT_TRUE(backend.observer.has_value());
    EXPECT_NEAR(backend.observer->x, 0.0f, 1e-3f);
    EXPECT_NEAR(backend.observer->y, 75.0f, 1e-3f);
    EXPECT_NEAR(backend.observer->z, 0.0f, 1e-3f);

    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.requestStop();
}

TEST(ReplayEngineTest, TickFrameSkipsPreviewCameraAndSamplingDuringActiveExport) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(zip, "memory/android_export_camera_guard.playback", &err)) << err;

    PreviewAndExportCameraReplayBackend backend;
    ASSERT_FALSE(backend.capabilities().usesClientTickLoop);

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/android_export_camera_guard.playback"));
    ASSERT_TRUE(engine.setPaused(false));

    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);

    engine.tickFrame(0.075f);
    EXPECT_GE(backend.observerPoseCalls, 1);

    ASSERT_TRUE(engine.beginExportTimeline(2));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(backend.exportTimelineActive);

    keyframe::CameraRenderState const exportPose{500.0f, 120.0f, -300.0f, 33.0f, -12.0f, 0.0f, 50.0f};
    engine.updateExportObserver(exportPose);
    ASSERT_TRUE(backend.exportObserver.has_value());

    backend.observer.reset();
    backend.observerPoseCalls          = 0;
    int const samplerCallsBeforeExport = entitySamplerCalls;

    // Initializing export tick: must not deadlock and must not overwrite export camera with preview.
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.observerPoseCalls, 0);
    EXPECT_FALSE(backend.observer.has_value());
    EXPECT_EQ(entitySamplerCalls, samplerCallsBeforeExport);
    ASSERT_TRUE(backend.exportObserver.has_value());
    EXPECT_FLOAT_EQ(backend.exportObserver->x, 500.0f);
    EXPECT_FLOAT_EQ(backend.exportObserver->y, 120.0f);
    EXPECT_FLOAT_EQ(backend.exportObserver->z, -300.0f);

    // Continuous export tick: preview remains suppressed.
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.observerPoseCalls, 0);
    EXPECT_FALSE(backend.observer.has_value());
    EXPECT_EQ(entitySamplerCalls, samplerCallsBeforeExport);
    EXPECT_FLOAT_EQ(backend.exportObserver->x, 500.0f);

    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.requestStop();
}

// A3-P2-26: Staged reload failure propagation preserves active session or rejects async reload.
TEST(ReplayEngineTest, StagedReloadPropagatesPackAndScheduleFailures) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/staged_reload_failure.playback", 5, 1, false, &err)) << err;

    // (a) Sync reload: pack reload failure returns false and leaves the active session/totalTicks intact.
    R2EngineHooksReplayBackend syncBackend;
    syncBackend.caps.supportsAsyncWorldReload = false;
    syncBackend.caps.supportsResourcePacks    = true;
    syncBackend.world                         = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};

    ReplayEngine syncEngine(syncBackend);
    ASSERT_TRUE(syncEngine.start("memory/staged_reload_failure.playback"));
    ASSERT_TRUE(syncEngine.isActive());
    ASSERT_EQ(syncEngine.getTotalTicks(), 5);

    syncBackend.failNextPackReload = true;
    EXPECT_FALSE(syncEngine.requestReloadCurrentReplay(2));
    EXPECT_TRUE(syncEngine.isActive());
    EXPECT_EQ(syncEngine.getTotalTicks(), 5);
    syncEngine.requestStop();

    // (b) Async reload: schedulePendingReload failure returns false.
    R2EngineHooksReplayBackend asyncBackend;
    asyncBackend.caps.supportsAsyncWorldReload = true;
    asyncBackend.world                         = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};

    ReplayEngine asyncEngine(asyncBackend);
    ASSERT_TRUE(asyncEngine.start("memory/staged_reload_failure.playback"));
    ASSERT_TRUE(asyncEngine.isActive());

    asyncBackend.failNextScheduleReload = true;
    EXPECT_FALSE(asyncEngine.requestReloadCurrentReplay(2));
    EXPECT_FALSE(asyncEngine.hasPendingReload());
    asyncEngine.requestStop();
}

// A3-P1-14: Concurrent snapshot/state reads remain consistent while another thread ticks and seeks.
TEST(ReplayEngineTest, SnapshotQueriesRemainConsistentUnderConcurrentReads) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    auto const  path = "memory/concurrent_snapshot_reads.playback";
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, 6, 3, false, &err, false, true)) << err;

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = false;
    backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start(path));
    engine.tickFrame(0.05f);
    auto const playerCount = engine.replayPlayers().size();
    auto const entityCount = engine.replayEntities().size();
    ASSERT_GE(playerCount, 1u);
    ASSERT_GE(entityCount, 1u);
    ASSERT_TRUE(engine.resolveReplaySubjectRawId(formatUuidString(kAliceUuid)).has_value());
    ASSERT_TRUE(engine.setPaused(false));

    std::atomic<bool> writerDone{false};
    std::thread       writer([&]() {
        for (int i = 0; i < 200; ++i) {
            engine.tickFrame(0.05f);
            if (i % 25 == 0) {
                engine.requestSeek((i * 3) % 18);
            }
            if (i % 40 == 0) {
                (void)engine.setPaused((i % 80) == 0);
            }
        }
        writerDone.store(true, std::memory_order_release);
    });

    std::thread reader([&]() {
        int iterations = 0;
        while (!writerDone.load(std::memory_order_acquire) || iterations < 200) {
            ++iterations;
            int const chunk = engine.currentChunkIndex();
            EXPECT_GE(chunk, -1);
            EXPECT_LT(chunk, 3);
            (void)engine.hasPendingChunkBoundary();
            (void)engine.hasDeferredSnapshot();

            auto const transitions = engine.getDimensionTransitionTicks();
            for (int tick : transitions) {
                EXPECT_GE(tick, 0);
                EXPECT_LT(tick, 18);
            }

            auto const players = engine.replayPlayers();
            EXPECT_EQ(players.size(), playerCount);
            auto const entities = engine.replayEntities();
            EXPECT_EQ(entities.size(), entityCount);

            auto const report = engine.compatibilityReport();
            EXPECT_EQ(report.mode, format::ReplayCompatibilityMode::SameProtocol);

            float const partial = engine.previewPartialTick();
            EXPECT_TRUE(std::isfinite(partial));
            EXPECT_GE(partial, 0.0f);
            EXPECT_LE(partial, 1.0f);

            (void)engine.getEntityRenderSampleTime();
            (void)engine.getCameraRenderSampleTime();
        }
    });

    writer.join();
    reader.join();

    EXPECT_TRUE(engine.isActive());
    engine.requestStop();
}

// A3-P1-07: Failed initial snapshot prime notifies failure, leaves mSnapshotPrimed false, and does not advance.
TEST(ReplayEngineTest, FailedInitialSnapshotPrimeNotifiesAndRetriesWithoutAdvancing) {
    FrameReplayTestSession session;
    session.backend.world.ready          = false;
    session.backend.failingSnapshotChunk = 0;
    session.start(4, 1);
    ASSERT_TRUE(session.engine.setPaused(false));

    session.backend.world.ready = true;
    session.engine.tickFrame(0.10f);
    EXPECT_EQ(session.backend.failures.size(), 1u);
    EXPECT_EQ(session.backend.endSnapshotCount, 0);
    EXPECT_EQ(session.backend.observerPoseCalls, 0);
    EXPECT_TRUE(session.backend.tickAdvancedCalls.empty());
    EXPECT_EQ(session.engine.getCurrentTick(), 0);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 0);

    // Retry once snapshot preparation recovers: initial snapshot primes and playback advances from tick 0.
    session.backend.failingSnapshotChunk = -1;
    session.engine.tickFrame(0.05f);
    EXPECT_EQ(session.backend.failures.size(), 1u);
    EXPECT_EQ(session.backend.endSnapshotCount, 1);
    EXPECT_EQ(session.backend.observerPoseCalls, 1);
    EXPECT_EQ(session.engine.getCurrentTick(), 1);
    EXPECT_EQ(session.engine.getAppliedReplayTick(), 1);
    session.engine.requestStop();
}

// A3-P1-07: Failed seek and failed frame step notify failure and keep the last committed tick.
TEST(ReplayEngineTest, FailedSeekAndFailedStepKeepLastCommittedTickAndNotifyFailure) {
    {
        FrameReplayTestSession session;
        session.start(4, 2);
        ASSERT_TRUE(session.engine.setPaused(false));
        session.engine.tickFrame(0.10f);
        ASSERT_EQ(session.engine.getCurrentTick(), 2);
        ASSERT_EQ(session.engine.getAppliedReplayTick(), 2);

        session.backend.failingSnapshotChunk = 1;
        session.engine.requestSeek(6);
        session.engine.tickFrame(0.05f);
        EXPECT_EQ(session.backend.failures.size(), 1u);
        EXPECT_FALSE(session.engine.isSeekPending());
        EXPECT_EQ(session.engine.getCurrentTick(), 2);
        EXPECT_EQ(session.engine.getAppliedReplayTick(), 2);
        session.engine.requestStop();
    }

    {
        FakePlatformHost host;
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        ScopedFakePlatformHost scopedHost(host);
        FakeZipArchive         zip;
        ScopedFakeZipArchive   scopedZip(zip);

        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/fail_step.playback", 3, 2, false, &err, true)) << err;

        R2EngineHooksReplayBackend backend;
        backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};
        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start("memory/fail_step.playback"));
        ASSERT_TRUE(engine.setPaused(false));
        engine.tickFrame(0.10f);
        ASSERT_EQ(engine.getCurrentTick(), 2);
        ASSERT_EQ(engine.getAppliedReplayTick(), 2);

        // Tick 3 commits cleanly; the next frame gates chunk 1's forced snapshot before tick 4.
        backend.failingSnapshotChunk = 1;
        engine.tickFrame(0.10f);
        ASSERT_TRUE(engine.hasPendingChunkBoundary());
        ASSERT_TRUE(backend.failures.empty());
        engine.tickFrame(0.05f);
        EXPECT_EQ(backend.failures.size(), 1u);
        EXPECT_EQ(engine.getCurrentTick(), 3);
        EXPECT_EQ(engine.getAppliedReplayTick(), 3);
        engine.requestStop();
    }
}

// A3-P1-08: Multi-tick frame advance commits only dispatched ticks when mid-tick interrupt triggers.
TEST(ReplayEngineTest, FrameMidTickInterruptAdvancesPlayheadOnlyByCommittedTicks) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);

    std::string err;
    {
        PlaybackArchiveWriter writer;
        writer.begin(
            PlaybackArchiveWriteOptions{
                .displayName     = "FrameMidTickInterrupt",
                .gameVersion     = "1.26.60",
                .protocolVersion = 944,
                .ticksPerChunk   = 20,
            },
            PlaybackSnapshotContext{}
        );
        for (int t = 0; t < 4; ++t) {
            writer.recordPacket(PacketIds::SetTime, "p1");
            writer.recordPacket(PacketIds::SetTime, "p2");
            writer.recordTick();
        }
        ASSERT_TRUE(writer.finishAndSave(zip, "memory/frame_mid_tick_interrupt.playback", &err)) << err;
    }

    R2EngineHooksReplayBackend backend;
    backend.caps.usesClientTickLoop = false;
    backend.world                   = ports::ReplayWorldState{.active = true, .joined = true, .ready = true};
    ReplayEngine engine(backend);
    ASSERT_TRUE(engine.start("memory/frame_mid_tick_interrupt.playback"));
    ASSERT_TRUE(engine.setPaused(false));

    // Tick 1 consumes packets 1-2; tick 2 interrupts on packet 3 out of a 3-tick frame plan.
    backend.interruptAfterGamePacketCount = 3;
    engine.tickFrame(0.15f);
    EXPECT_EQ(backend.gamePackets.size(), 3u);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_FALSE(engine.isPaused());

    backend.interruptAfterGamePacketCount = 0;
    engine.tickFrame(0.05f);
    EXPECT_EQ(backend.gamePackets.size(), 4u);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    engine.requestStop();
}

// A3-P1-11: Seeking and advancing to totalTicks works cleanly on ReplayEngine in both loops.
TEST(ReplayEngineTest, SeekAndAdvanceToTotalTicksWorkCleanly) {
    {
        FrameReplayTestSession session;
        session.start(4, 1);
        auto& engine = session.engine;

        engine.requestSeek(4);
        engine.tickFrame(0.0f);
        EXPECT_FALSE(engine.isSeekPending());
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);

        engine.requestSeek(99);
        engine.tickFrame(0.0f);
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);

        engine.requestSeek(0);
        engine.tickFrame(0.0f);
        ASSERT_EQ(engine.getCurrentTick(), 0);
        ASSERT_TRUE(engine.setPaused(false));
        engine.tickFrame(0.20f);
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);
        EXPECT_TRUE(session.backend.failures.empty());
        engine.requestStop();
    }

    {
        FakePlatformHost host;
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        ScopedFakePlatformHost scopedHost(host);
        FakeZipArchive         zip;
        ScopedFakeZipArchive   scopedZip(zip);

        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/client_tick_total.playback", 4, 1, false, &err)) << err;

        R2EngineHooksReplayBackend backend;
        backend.caps.usesClientTickLoop = true;
        backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};
        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start("memory/client_tick_total.playback"));

        engine.requestSeek(4);
        engine.tickClientTick();
        EXPECT_EQ(engine.activeSeekTarget(), -1);
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);

        engine.requestSeek(99);
        engine.tickClientTick();
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);

        engine.requestSeek(0);
        engine.tickClientTick();
        ASSERT_EQ(engine.getCurrentTick(), 0);
        ASSERT_TRUE(engine.setPaused(false));
        for (int i = 0; i < 5; ++i) {
            engine.tickClientTick();
        }
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);
        EXPECT_TRUE(backend.failures.empty());
        engine.requestStop();
    }
}

// A3-P2-15: Ordinary requestSeek (including no-op while playing) lands paused; freeze jump resumes.
TEST(ReplayEngineTest, OrdinarySeekLandsPausedWhileFreezeJumpResumesPlayback) {
    {
        FrameReplayTestSession session;
        session.start(8, 1);
        auto& engine  = session.engine;
        auto& backend = session.backend;

        ASSERT_TRUE(engine.setPaused(false));
        engine.tickFrame(0.10f);
        ASSERT_EQ(engine.getCurrentTick(), 2);
        ASSERT_FALSE(engine.isPaused());

        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.requestSeek(2);
        engine.tickFrame(0.0f);
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {2, false}
        })
        );

        ASSERT_TRUE(engine.setPaused(false));
        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.requestSeek(4);
        engine.tickFrame(0.0f);
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {4, false}
        })
        );

        engine.requestSeek(0);
        engine.tickFrame(0.0f);
        engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
        ASSERT_TRUE(engine.setPaused(false));
        engine.tickFrame(0.10f);
        engine.tickFrame(0.10f);
        ASSERT_EQ(engine.getCurrentTick(), 4);
        ASSERT_EQ(engine.getAppliedReplayTick(), 2);

        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.tickFrame(0.05f);
        EXPECT_FALSE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 5);
        EXPECT_EQ(engine.getAppliedReplayTick(), 5);
        EXPECT_EQ(backend.pausedChanges, (std::vector<bool>{true, false}));
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {5, true}
        })
        );
        engine.requestStop();
    }

    {
        FakePlatformHost host;
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        ScopedFakePlatformHost scopedHost(host);
        FakeZipArchive         zip;
        ScopedFakeZipArchive   scopedZip(zip);

        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/seek_pause_client_tick.playback", 8, 1, false, &err)) << err;

        R2EngineHooksReplayBackend backend;
        backend.caps.usesClientTickLoop = true;
        backend.caps.supportsSeekFreeze = true;
        backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start("memory/seek_pause_client_tick.playback"));
        ASSERT_TRUE(engine.setPaused(false));
        engine.tickClientTick();
        engine.tickClientTick();
        ASSERT_EQ(engine.getCurrentTick(), 2);
        ASSERT_FALSE(engine.isPaused());

        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.requestSeek(2);
        engine.tickClientTick();
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {2, false}
        })
        );

        ASSERT_TRUE(engine.setPaused(false));
        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.requestSeek(4);
        engine.tickClientTick();
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {4, false}
        })
        );

        engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
        engine.requestSeek(2);
        engine.tickClientTick();
        ASSERT_TRUE(engine.setPaused(false));
        engine.tickClientTick();
        engine.tickClientTick();
        ASSERT_EQ(engine.getCurrentTick(), 4);
        ASSERT_EQ(engine.getAppliedReplayTick(), 2);

        backend.pausedChanges.clear();
        backend.seekFinishedCalls.clear();
        engine.tickClientTick();
        engine.tickClientTick();
        EXPECT_FALSE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 5);
        EXPECT_EQ(engine.getAppliedReplayTick(), 5);
        EXPECT_EQ(backend.pausedChanges, (std::vector<bool>{true, false}));
        EXPECT_EQ(
            backend.seekFinishedCalls,
            (std::vector<std::pair<int, bool>>{
                {5, true}
        })
        );
        engine.requestStop();
    }
}

// A3-P2-16: Client-tick auto-pause at reachedEnd and freeze-track hitEnd notifies onPausedChanged(true) once.
TEST(ReplayEngineTest, ClientTickAutoPauseAtEndNotifiesBackendOnce) {
    {
        FakePlatformHost host;
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        ScopedFakePlatformHost scopedHost(host);
        FakeZipArchive         zip;
        ScopedFakeZipArchive   scopedZip(zip);

        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/client_tick_reached_end.playback", 2, 1, false, &err)) << err;

        R2EngineHooksReplayBackend backend;
        backend.caps.usesClientTickLoop = true;
        backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start("memory/client_tick_reached_end.playback"));
        ASSERT_TRUE(engine.setPaused(false));
        backend.pausedChanges.clear();

        engine.tickClientTick();
        engine.tickClientTick();
        EXPECT_FALSE(engine.isPaused());
        EXPECT_TRUE(backend.pausedChanges.empty());

        engine.tickClientTick();
        engine.tickClientTick();
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 2);
        EXPECT_EQ(engine.getAppliedReplayTick(), 2);
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        engine.requestStop();
    }

    {
        FakePlatformHost host;
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
        ScopedFakePlatformHost scopedHost(host);
        FakeZipArchive         zip;
        ScopedFakeZipArchive   scopedZip(zip);

        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, "memory/client_tick_freeze_end.playback", 4, 1, false, &err)) << err;

        R2EngineHooksReplayBackend backend;
        backend.caps.usesClientTickLoop = true;
        backend.caps.supportsSeekFreeze = true;
        backend.world = ports::ReplayWorldState{.active = true, .joined = true, .ready = true, .networkReady = true};

        ReplayEngine engine(backend);
        ASSERT_TRUE(engine.start("memory/client_tick_freeze_end.playback"));
        state::editing::model::FreezeTrack freeze;
        freeze.present       = true;
        freeze.enabled       = true;
        freeze.keysByTick[2] = {.frozen = true, .frozenDelay = 0};
        engine.setPreviewFreezeTrack(freeze);
        ASSERT_TRUE(engine.setPaused(false));
        backend.pausedChanges.clear();

        for (int i = 0; i < 4; ++i) {
            engine.tickClientTick();
        }
        EXPECT_FALSE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 2);
        EXPECT_TRUE(backend.pausedChanges.empty());

        engine.tickClientTick();
        engine.tickClientTick();
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 4);
        EXPECT_EQ(engine.getAppliedReplayTick(), 2);
        EXPECT_EQ(backend.pausedChanges, std::vector<bool>{true});
        engine.requestStop();
    }
}

} // namespace
} // namespace playback::core::replay
