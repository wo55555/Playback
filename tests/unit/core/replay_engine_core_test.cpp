#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/integration/ModDataRegistry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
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
#include "playback/ports/PacketCodec.h"
#include "playback/state/editing/models/Track.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_zip_archive.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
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
namespace fake = game::fake;
using playback::testing::driveTick;
using playback::testing::driveTicks;
using playback::testing::driveUpdate;
using playback::testing::makeReadyReplayWorld;
using playback::testing::ReplayTestContext;
using Drain = game::world::ChunkDrainStatus;

void joinWorld(WorldDriver& driver, bool persistent = false) {
    ReplayArchiveContext archive;
    archive.filePath = "memory/test.playback";
    archive.compatibilityReport.mode =
        persistent ? format::ReplayCompatibilityMode::Upgrade : format::ReplayCompatibilityMode::SameProtocol;
    archive.usingPersistentChunks = persistent;
    ASSERT_TRUE(driver.onArchiveOpened(archive));
    ASSERT_TRUE(driver.enterReplayWorld({}));
    makeReadyReplayWorld(driver);
    ASSERT_TRUE(driver.worldState().ready);
}

void completeDimension(WorldDriver& driver) {
    auto& ctx    = driver.context();
    auto  status = game::world::dimensionChangeStatus(ctx);
    ASSERT_TRUE(status.pending);
    auto session        = game::client::sessionState(ctx);
    session.dimensionId = session.guard.dimensionId = status.targetDimensionId;
    fake::setSessionState(ctx, session);
    status.pending   = false;
    status.completed = true;
    fake::setDimensionChangeStatus(ctx, status);
    driver.tickWorldLifecycle(0.0f);
    driver.tickWorldLifecycle(0.0f);
    ASSERT_FALSE(driver.shouldInterruptCurrentTick());
}

void drainWorld(WorldDriver& driver) {
    for (int i = 0; i < 32 && !driver.isReplaySettled(); ++i) {
        driver.tickWorldLifecycle(0.25f);
        ASSERT_NE(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Failed);
    }
    ASSERT_TRUE(driver.isReplaySettled());
}

auto calls(game::Context& ctx, std::string_view name) { return std::ranges::count(fake::traceSnapshot(ctx), name); }

auto packets(game::Context& ctx, uint32_t id) {
    std::vector<std::string> result;
    for (auto const& packet : fake::traceSentPackets(ctx))
        if (packet.packetId == id) result.push_back(packet.payload);
    return result;
}

auto nativePackets(game::Context& ctx) {
    std::vector<game::SerializedPacketData> out;
    for (auto const& batch : fake::traceNativeChunks(ctx))
        out.insert(out.end(), batch.packets.begin(), batch.packets.end());
    return out;
}

void useStreamedChunks(game::Context& ctx) {
    auto caps                     = game::client::capabilitySnapshot(ctx);
    caps.chunkInjection.available = false;
    fake::setCapabilities(ctx, caps);
}

std::string dimensionPacket(int id) {
    ByteBuffer buf;
    buf.writeVarInt(id);
    buf.writeFloat(0.0f);
    buf.writeFloat(70.0f);
    buf.writeFloat(0.0f);
    buf.writeBool(false);
    return std::move(buf.mBuffer);
}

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
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    MinimalAddPlayerSpec player{};
    player.uuid      = kAliceUuid;
    player.runtimeId = 5001;
    player.uniqueId  = 5001;
    player.name      = "Alice";
    auto inject      = [&](bool local) {
        auto const payload = ports::packetCodec().encodeMinimalAddPlayer(player);
        streamer.enqueueTrackedPacket(PacketIds::AddPlayer, payload, false, local, false);
        streamer.pumpOnGameThread();
    };
    inject(false);
    auto const alice = formatUuidString(kAliceUuid);
    ASSERT_EQ(streamer.injectedOkCount(), 1u);
    ASSERT_EQ(streamer.resolveSubjectRawId(alice), std::optional<int64_t>{5001});
    ASSERT_EQ(streamer.roster().toWorldEntities().size(), 1u);

    fake::failNextReplayCall(gameTest.ctx, "sendPacketToClient");
    player.name      = "Rejected";
    player.runtimeId = kRecordedPlayerRuntimeId;
    player.uniqueId  = kRecordedPlayerUniqueId;
    inject(true);
    EXPECT_EQ(streamer.injectedFailCount(), 1u);
    EXPECT_EQ(streamer.resolveSubjectRawId(alice), std::optional<int64_t>{5001});
    EXPECT_EQ(streamer.roster().toWorldEntities().size(), 1u);

    player.uuid[0]   ^= 1;
    player.runtimeId  = 5002;
    player.uniqueId   = 5002;
    fake::failNextReplayCall(gameTest.ctx, "sendPacketToClient");
    inject(false);
    EXPECT_EQ(streamer.injectedFailCount(), 2u);
    EXPECT_FALSE(streamer.resolveSubjectRawId(formatUuidString(player.uuid)).has_value());
    auto const entities = streamer.roster().toWorldEntities();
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

    ReplayTestContext gameTest;
    auto&             ctx = gameTest.ctx;
    makeReadyReplayWorld(ctx);
    WorldDriver driver(ctx);
    auto        caps           = game::client::capabilitySnapshot(ctx);
    caps.worldLaunch.available = false;
    fake::setCapabilities(ctx, caps);
    std::string error;
    EXPECT_FALSE(driver.enterReplayWorld(spec, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(driver.hasJoinedReplayWorld());
    caps.worldLaunch.available = true;
    fake::setCapabilities(ctx, caps);
    fake::setStoragePaths(ctx, {});
    error.clear();
    EXPECT_FALSE(driver.enterReplayWorld(spec, &error));
    EXPECT_FALSE(error.empty());
    EXPECT_FALSE(driver.hasJoinedReplayWorld());
    EXPECT_FALSE(driver.worldState().active);
    EXPECT_FALSE(driver.worldState().transitioning);
    EXPECT_FALSE(fake::replayState(ctx).launchRequest);
    EXPECT_EQ(calls(ctx, "launchReplayWorld"), 0);
}

// --- PassiveWorldCache & PacketStreamer tests ---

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
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::FullChunkData));
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::SubChunkPacket));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/true));
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/false));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::StartGame));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket, /*isSnapshot=*/true));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::Disconnect));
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

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver);

    ReplayArchiveDispatch dispatch;
    auto&                 streamer = driver.streamer();

    ASSERT_TRUE(dispatch.open(fakeZip, archivePath, host.gameVersion, host.protocolVersion, &err)) << err;
    EXPECT_TRUE(dispatch.isOpen());
    EXPECT_EQ(dispatch.schedule().totalTicks(), 2);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_EQ(streamer.indexedSubChunkCount(), 1u);

    streamer.pumpOnGameThread();
    bool sawFullChunk = false;
    for (auto const& packet : fake::traceSentPackets(gameTest.ctx)) {
        auto const  pid     = packet.packetId;
        auto const& payload = packet.payload;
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

    streamer.pumpOnGameThread();
    std::size_t subChunkResponses = 0;
    std::string subChunkReply;
    for (auto const& packet : fake::traceSentPackets(gameTest.ctx)) {
        auto const  pid     = packet.packetId;
        auto const& payload = packet.payload;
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

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(streamer.appliedTick(), 1);
    ASSERT_TRUE(dispatch.seekToTick(2, driver, &err)) << err;
    EXPECT_EQ(streamer.appliedTick(), 2);
    EXPECT_FALSE(dispatch.replayPlayers().empty());
    EXPECT_FALSE(streamer.roster().toWorldEntities().empty());

    streamer.endExternalStream();
    dispatch.close();
    EXPECT_FALSE(streamer.hasActiveStream());
    EXPECT_FALSE(dispatch.isOpen());
}

TEST(ReplayPacketStreamerTest, DrainTracksPhaseOneAndDiscardsUnserviceableSubChunkRequests) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    EXPECT_TRUE(streamer.drainState().phase1Pending);
    EXPECT_FALSE(streamer.isSettled());
    streamer.enqueueTrackedPacket(PacketIds::FullChunkData, "full", false, false, false);
    auto const subChunk = makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4));
    streamer.enqueueTrackedPacket(PacketIds::SubChunkPacket, subChunk, false, false, false);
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

    streamer.pumpOnGameThread();
    streamer.tickSubChunkWaves(0.0f, 2);
    EXPECT_FALSE(streamer.drainState().phase1Pending);
    EXPECT_FALSE(streamer.drainState().queuedSubChunkRequestsPending);
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    EXPECT_FALSE(streamer.isSettled());
    streamer.pumpOnGameThread();
    ASSERT_TRUE(streamer.isSettled());

    // Neither an already answered request nor an unknown coordinate can produce another wave.
    streamer.tickSubChunkWaves(0.0f, 4, requests);
    EXPECT_EQ(streamer.discardedSubChunkRequestCount(), 3u);
    EXPECT_TRUE(streamer.isSettled());
    streamer.endExternalStream();
}

TEST(ReplayPacketStreamerTest, SnapshotWithoutSubChunkIndexDiscardsRequestsAndSettles) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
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

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver);

    ReplayArchiveDispatch dispatch;
    auto&                 legacyStreamer = driver.streamer();

    ASSERT_TRUE(dispatch.open(fakeZip, legacyPath, host.gameVersion, host.protocolVersion, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_EQ(legacyStreamer.indexedSubChunkCount(), 0u);

    legacyStreamer.pumpOnGameThread();
    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 2u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[0].packetId, PacketIds::AddPlayer);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[1].packetId, PacketIds::MovePlayer);

    // Unparseable SubChunk fallback waits >= 1.5s and dispatches once.
    legacyStreamer.tickSubChunkWaves(1.25f, 0);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    EXPECT_FALSE(legacyStreamer.isSettled());
    legacyStreamer.tickSubChunkWaves(0.25f, 0);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 1u);
    legacyStreamer.pumpOnGameThread();
    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 3u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx).back().packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx).back().payload, "unparseable_legacy_subchunk");
    EXPECT_TRUE(legacyStreamer.isSettled());
    legacyStreamer.tickSubChunkWaves(2.0f, 5);
    legacyStreamer.tickSubChunkWaves(2.0f, 5);
    EXPECT_EQ(legacyStreamer.pendingSubChunkCount(), 0u);
    EXPECT_EQ(legacyStreamer.subChunkWaveCount(), 1);
    legacyStreamer.endExternalStream();
    dispatch.close();
}

TEST(ReplayPacketStreamerTest, ClearPendingQueuesInvalidatesInFlightGameThreadBatch) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    streamer.enqueueTrackedPacket(PacketIds::UpdateBlock, "block", false, false, false);
    streamer.dispatchInjectBatch();
    ASSERT_TRUE(streamer.hasInFlight());

    EXPECT_FALSE(streamer.isSettled());
    streamer.discardQueuedDispatches();
    ASSERT_TRUE(fake::runNextTask(gameTest.ctx));
    EXPECT_TRUE(fake::traceSentPackets(gameTest.ctx).empty());
    EXPECT_EQ(streamer.injectedOkCount(), 0u);
    EXPECT_TRUE(streamer.isSettled());
}

TEST(ReplayPacketStreamerTest, BeginExternalSnapshotRemovesOnlyAcceptedEntitiesBeforeNewPackets) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    auto const player = ports::packetCodec().encodeMinimalAddPlayer(MinimalAddPlayerSpec{});
    streamer.enqueueTrackedPacket(PacketIds::AddPlayer, player, false, true, false);
    streamer.pumpOnGameThread();

    ASSERT_FALSE(fake::traceSentPackets(gameTest.ctx).empty());
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx).front().packetId, PacketIds::AddPlayer);
    ASSERT_EQ(streamer.roster().spawnedEntityUniqueIds(), std::vector<int64_t>{kRecordedPlayerUniqueId});

    auto const pending = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.enqueueTrackedPacket(PacketIds::AddActor, pending, false, false, false);
    ASSERT_TRUE(streamer.roster().resolveRuntimeId(-3001).has_value());
    streamer.beginExternalSnapshot(0, {});
    EXPECT_FALSE(streamer.roster().resolveRuntimeId(-3001).has_value());
    EXPECT_FALSE(streamer.roster().resolveRuntimeId(kRecordedPlayerUniqueId).has_value());
    streamer.enqueueTrackedPacket(PacketIds::FullChunkData, "new_chunk", false, false, false);
    streamer.endExternalSnapshot();
    fake::clearTrace(gameTest.ctx);
    streamer.pumpOnGameThread();
    auto const batch = fake::traceSentPackets(gameTest.ctx);
    ASSERT_EQ(batch.size(), 2u);
    EXPECT_EQ(batch[0].packetId, PacketIds::RemoveActor);
    EXPECT_EQ(streamer.injectedFailCount(), 0u);
    EXPECT_EQ(ports::packetCodec().parseRemoveActorUniqueId(batch[0].payload), kRecordedPlayerUniqueId);
    EXPECT_EQ(batch[1].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch[1].payload, "new_chunk");
}

TEST(ReplayPacketStreamerTest, CancelledRemoveActorStillRequiresSnapshotCleanup) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    auto const spawn = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.enqueueTrackedPacket(PacketIds::AddActor, spawn, false, false, false);
    streamer.pumpOnGameThread();
    ASSERT_EQ(streamer.injectedOkCount(), 1u);

    auto const removal = ports::packetCodec().encodeRemoveActor(-3001);
    streamer.enqueueTrackedPacket(PacketIds::RemoveActor, removal, false, false, false);
    ASSERT_FALSE(streamer.roster().resolveRuntimeId(-3001).has_value());
    streamer.dispatchInjectBatch();
    ASSERT_TRUE(streamer.hasInFlight());

    streamer.discardQueuedDispatches();
    ASSERT_TRUE(fake::runNextTask(gameTest.ctx));
    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 1u);

    streamer.beginExternalSnapshot(0, {});
    streamer.endExternalSnapshot();
    fake::clearTrace(gameTest.ctx);
    streamer.pumpOnGameThread();
    auto const batch = fake::traceSentPackets(gameTest.ctx);
    ASSERT_EQ(batch.size(), 1u);
    EXPECT_EQ(batch.front().packetId, PacketIds::RemoveActor);
    EXPECT_EQ(batch.front().payload, removal);
    EXPECT_EQ(streamer.injectedFailCount(), 0u);
}

TEST(ReplayPacketStreamerTest, FailedActorItemAndPaintingSpawnsLeaveNoPhantomCleanup) {
    for (auto packetId : {PacketIds::AddActor, PacketIds::AddItemActor, PacketIds::AddPainting}) {
        ReplayTestContext gameTest;
        makeReadyReplayWorld(gameTest.ctx);
        PacketStreamer streamer(gameTest.ctx);
        streamer.beginExternalStream();
        fake::failNextReplayCall(gameTest.ctx, "sendPacketToClient");
        auto const spawn = makeActorSpawn(packetId, -3001, 6001);
        streamer.enqueueTrackedPacket(packetId, spawn, false, false, false);
        ASSERT_EQ(streamer.roster().spawnedEntityUniqueIds(), std::vector<int64_t>{-3001});
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedFailCount(), 1u);
        EXPECT_EQ(streamer.roster().size(), 0u);
        streamer.beginExternalSnapshot(0, {});
        streamer.endExternalSnapshot();
        EXPECT_EQ(streamer.pendingNormalCount(), 0u);
    }
}

TEST(ReplayPacketStreamerTest, AcceptedItemsAndPaintingsRetryTicketedCleanupUntilConfirmedOrCleared) {
    for (auto packetId : {PacketIds::AddItemActor, PacketIds::AddPainting}) {
        ReplayTestContext gameTest;
        makeReadyReplayWorld(gameTest.ctx);
        PacketStreamer streamer(gameTest.ctx);
        streamer.beginExternalStream();
        auto const spawn = makeActorSpawn(packetId, -3001, 6001);
        streamer.enqueueTrackedPacket(packetId, spawn, false, false, false);
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedOkCount(), 1u);
        auto const snapshot = [&] {
            streamer.beginExternalSnapshot(0, {});
            streamer.endExternalSnapshot();
        };
        snapshot();
        ASSERT_EQ(streamer.pendingNormalCount(), 1u);
        streamer.discardQueuedDispatches();

        snapshot();
        fake::failNextReplayCall(gameTest.ctx, "sendPacketToClient");
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedFailCount(), 1u);
        snapshot();

        ASSERT_EQ(streamer.pendingNormalCount(), 1u);
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedOkCount(), 1u);
        auto const batch = fake::traceSentPackets(gameTest.ctx);
        ASSERT_EQ(batch.size(), 2u);
        EXPECT_EQ(batch.back().packetId, PacketIds::RemoveActor);
        EXPECT_EQ(ports::packetCodec().parseRemoveActorUniqueId(batch.back().payload), -3001);
        snapshot();
        EXPECT_EQ(streamer.pendingNormalCount(), 0u);

        streamer.enqueueTrackedPacket(packetId, spawn, false, false, false);
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedOkCount(), 2u);
        streamer.clearAcceptedNativeEntities();
        snapshot();
        EXPECT_EQ(streamer.pendingNormalCount(), 0u);
    }
}

TEST(ReplayPacketStreamerTest, BindingRevisionAdvancesOnChangesRollbacksAndResetsButNotMovement) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    auto const initial = streamer.entityBindingRevision();
    auto const spawn   = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.enqueueTrackedPacket(PacketIds::AddActor, spawn, false, false, false);
    auto const pending = streamer.entityBindingRevision();
    EXPECT_GT(pending, initial);
    streamer.pumpOnGameThread();
    auto const accepted = streamer.entityBindingRevision();
    EXPECT_GT(accepted, pending);

    EntityMoveSample const move{.actorUniqueId = -3001, .x = 15.0f, .y = 65.0f, .z = 8.0f};
    streamer.pushExternalEntityMoves(std::span{&move, 1}, 1, false);
    streamer.pumpOnGameThread();
    EXPECT_EQ(streamer.entityBindingRevision(), accepted);

    auto const removal = ports::packetCodec().encodeRemoveActor(-3001);
    streamer.enqueueTrackedPacket(PacketIds::RemoveActor, removal, false, false, false);
    auto const removing = streamer.entityBindingRevision();
    EXPECT_GT(removing, accepted);
    fake::failNextReplayCall(gameTest.ctx, "sendPacketToClient");
    streamer.pumpOnGameThread();
    auto const rolledBack = streamer.entityBindingRevision();
    EXPECT_GT(rolledBack, removing);
    EXPECT_TRUE(streamer.roster().resolveRuntimeId(-3001).has_value());
    streamer.resetDimensionScopedState(0);
    auto const reset = streamer.entityBindingRevision();
    EXPECT_GT(reset, rolledBack);
    streamer.endExternalStream();
    EXPECT_GT(streamer.entityBindingRevision(), reset);
}

TEST(ReplayPacketStreamerTest, PushExternalPacketBulkSeekRespectsAllowSeekParticlesFlag) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    for (bool const allowSeekParticles : {false, true}) {
        streamer
            .enqueueTrackedPacket(PacketIds::SpawnParticleEffect, "particle", false, false, true, allowSeekParticles);
        streamer.enqueueTrackedPacket(PacketIds::PlaySound, "sound", false, false, true, allowSeekParticles);
        fake::clearTrace(gameTest.ctx);
        streamer.pumpOnGameThread();
        auto const batch = fake::traceSentPackets(gameTest.ctx);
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

    FakeZipArchive       zip;
    ScopedFakeZipArchive scopedZip(zip);

    {
        ReplayTestContext gameTest;
        ReplayEngine      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(engine, zip, "memory/no_packs.playback", {}, {}, &err)) << err;
        EXPECT_FALSE(engine.replayHasServerResourcePacks());
        EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayTestContext gameTest;
        ReplayEngine      engine(gameTest.ctx);
        std::string       err;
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
        ReplayTestContext gameTest;
        ReplayEngine      engine(gameTest.ctx);
        std::string       err;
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
        ReplayTestContext gameTest;
        ReplayEngine      engine(gameTest.ctx);
        std::string       err;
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
        ReplayTestContext gameTest;
        ReplayEngine      engine(gameTest.ctx);
        std::string       err;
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

    FakeZipArchive       zip;
    ScopedFakeZipArchive scopedZip(zip);
    ReplayTestContext    gameTest;
    ReplayEngine         engine(gameTest.ctx);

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
    auto const launchRequest = fake::replayState(gameTest.ctx).launchRequest;
    ASSERT_TRUE(launchRequest);
    EXPECT_EQ(launchRequest->replayFilePath, path.string());
    engine.requestStop();
}

TEST(ReplayEngineTest, CopiesNonZeroStartGameSeedIntoWorldSpec) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    FakeZipArchive       zip;
    ScopedFakeZipArchive scopedZip(zip);
    ReplayTestContext    gameTest;
    ReplayEngine         engine(gameTest.ctx);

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
    auto const launchRequest = fake::replayState(gameTest.ctx).launchRequest;
    ASSERT_TRUE(launchRequest);
    EXPECT_NE(launchRequest->seed, 0);
    EXPECT_EQ(launchRequest->seed, 7);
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

TEST(ReplayWorldDriverTest, StreamsSnapshotsEntityMovesAndSubChunkWaves) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);

    ReplayWorldSpec spec{};
    spec.levelName        = "Driver Push Test";
    spec.useVoidGenerator = true;

    std::string err;
    ASSERT_TRUE(driver.enterReplayWorld(spec, &err));
    makeReadyReplayWorld(driver);

    ASSERT_TRUE(driver.worldState().joined);
    EXPECT_TRUE(driver.streamer().hasActiveStream());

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

    driver.beginSnapshot(0, ctx);
    driver.applyLocalPlayerPayload(ports::packetCodec().encodeMinimalAddPlayer(localSpec));
    driver.applyGamePacket(
        PacketIds::SubChunkPacket,
        makeSingleEntrySubChunkPacket(0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );
    driver.endSnapshot(0);

    EXPECT_GT(driver.streamer().pendingNormalCount(), 0u);
    EXPECT_EQ(driver.streamer().deferredSnapshotSubChunkCount(), 1u);

    driver.clearPendingDispatches();
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 0u);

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
    driver.applyEntityMoves(moves);
    EXPECT_EQ(fake::traceEntityMoves(gameTest.ctx).size(), moves.size());

    driver.clearPendingDispatches();

    // Bulk seek mode drops transient sound packets; normal mode allows them.
    constexpr uint16_t kPlaySoundPacketId = 86;
    driver.setBulkSeekMode(true);
    driver.applyGamePacket(kPlaySoundPacketId, "sound_drop");
    driver.applyGamePacket(PacketIds::LevelSoundEvent, "level_sound_drop");
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 0u);

    driver.setBulkSeekMode(false);
    driver.applyGamePacket(kPlaySoundPacketId, "sound_keep");
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 1u);

    driver.leaveReplayWorld();
    EXPECT_FALSE(driver.streamer().hasActiveStream());
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 0u);
}

TEST(ReplayWorldDriverTest, ClearsTrackedObjectivesBeforeNextSnapshot) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);

    ReplayWorldSpec spec{};
    spec.levelName        = "Scoreboard Tracker Test";
    spec.useVoidGenerator = true;

    std::string err;
    ASSERT_TRUE(driver.enterReplayWorld(spec, &err));
    makeReadyReplayWorld(driver);

    ASSERT_TRUE(driver.worldState().joined);

    auto makeSetDisplayObjective = [](std::string_view displaySlot, std::string_view objectiveName) {
        ByteBuffer buf;
        buf.writeString(displaySlot);
        buf.writeString(objectiveName);
        return std::move(buf.mBuffer);
    };

    PlaybackSnapshotContext ctx{};
    ctx.dimensionId = 0;

    // Track two objectives across snapshot and live packets, then remove one before the next snapshot.
    driver.beginSnapshot(0, ctx);
    driver.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objAlpha"));
    driver.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("list", "objBeta"));
    driver.endSnapshot(0);
    driver.applyGamePacket(PacketIds::RemoveObjective, ports::packetCodec().encodeRemoveObjective("objAlpha"));

    driver.clearPendingDispatches();
    fake::clearTrace(gameTest.ctx);

    // Starting the next snapshot must emit RemoveObjective for the surviving objective before new snapshot packets.
    driver.beginSnapshot(1, ctx);
    driver.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objGamma"));
    driver.endSnapshot(1);

    driver.streamer().pumpOnGameThread();

    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 2u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[0].packetId, PacketIds::RemoveObjective);
    EXPECT_EQ(
        ports::packetCodec().parseRemoveObjectiveName(fake::traceSentPackets(gameTest.ctx)[0].payload),
        std::optional<std::string>{"objBeta"}
    );
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[1].packetId, PacketIds::SetDisplayObjective);
    auto const secondHeader =
        ports::packetCodec().parseSetDisplayObjectiveHeader(fake::traceSentPackets(gameTest.ctx)[1].payload);
    ASSERT_TRUE(secondHeader.has_value());
    EXPECT_EQ(secondHeader->objectiveName, "objGamma");

    // Leaving the replay world clears tracked objectives so a fresh session emits no stale removals.
    driver.leaveReplayWorld();

    for (int i = 0; i < 20 && driver.worldState().active; ++i) {
        driver.tickWorldLifecycle(0.25f);
    }
    ASSERT_FALSE(driver.worldState().active);
    fake::clearTrace(gameTest.ctx);

    ASSERT_TRUE(driver.enterReplayWorld(spec, &err));
    makeReadyReplayWorld(driver);

    ASSERT_TRUE(driver.worldState().joined);
    driver.beginSnapshot(0, ctx);
    driver.applyGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objDelta"));
    driver.endSnapshot(0);

    driver.streamer().pumpOnGameThread();

    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 1u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[0].packetId, PacketIds::SetDisplayObjective);
    auto const freshHeader =
        ports::packetCodec().parseSetDisplayObjectiveHeader(fake::traceSentPackets(gameTest.ctx)[0].payload);
    ASSERT_TRUE(freshHeader.has_value());
    EXPECT_EQ(freshHeader->objectiveName, "objDelta");

    driver.leaveReplayWorld();
}

// --- Export dispatch contract ---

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
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_motion.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(2, driver, false, &err)) << err;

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
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_seek.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(2, driver, false, &err)) << err;
    auto const beforeSeek = dispatch.sampleEntityAnchor(ReplaySampleTime{3, 2}, {});
    ASSERT_TRUE(beforeSeek.has_value());
    EXPECT_NEAR(beforeSeek->x, 5.0f, 1e-3f);

    // ReplaySession.cpp:1446 clears the interpolator at the start of a real seek. The reload then
    // reseeds from the snapshot (ReplaySessionWorld.cpp:473) and the one-tick catch-up commits it,
    // so the pre-seek [1, 2] blend cannot survive and the landing sample is the snapshot view.
    ASSERT_TRUE(dispatch.seekToTick(1, driver, &err)) << err;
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
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, "memory/latest_only.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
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

    ReplayTestContext gameTest;
    ReplayEngine      engine(gameTest.ctx);

    ASSERT_TRUE(engine.start("memory/engine_recorded_view.playback")) << "start failed";
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_EQ(engine.getAppliedReplayTick(), 1);
    ASSERT_TRUE(engine.getEntityRenderSampleTime());
    auto const view = engine.sampleRecordedPlayerView(ReplaySampleTime{1, 2});

    ASSERT_TRUE(view.has_value());
    // Sample the midpoint of the first committed entity interval.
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

    ReplayTestContext gameTest;
    ReplayEngine      engine(gameTest.ctx);

    ASSERT_TRUE(engine.start("memory/engine_no_pose.playback")) << "start failed";
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);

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
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, "memory/recorded_before.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;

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

    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 1);
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 1);

    // Same tick, already loaded: a plain seek is a no-op, a forced one rebuilds the snapshot.
    ASSERT_TRUE(dispatch.seekToTick(1, driver, &err)) << err;
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 1);
    ASSERT_TRUE(dispatch.seekToTick(1, driver, ReplayArchiveDispatch::SeekOptions{.forceSnapshot = true}, &err)) << err;
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 2);
    EXPECT_EQ(dispatch.currentChunkIndex(), 0);
    EXPECT_EQ(dispatch.currentTick(), 1);

    // Forward within the chunk: the default steps in place, the forced seek reloads and catches up.
    ASSERT_TRUE(dispatch.seekToTick(3, driver, &err)) << err;
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 2);
    EXPECT_EQ(dispatch.currentTick(), 3);
    // The callback reports the cursor after the tick, matching the session tick after onNextTick.
    EXPECT_EQ(driver.streamer().appliedTick(), 3);

    ASSERT_TRUE(dispatch.seekToTick(1, driver, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 2);
    ASSERT_TRUE(dispatch.seekToTick(4, driver, ReplayArchiveDispatch::SeekOptions{.forceSnapshot = true}, &err)) << err;
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 4);
    EXPECT_EQ(dispatch.currentTick(), 4);
    // The reloaded snapshot occupies tick 0, and the catch-up cursor stops on the landing tick.
    EXPECT_EQ(driver.streamer().appliedTick(), 4);
    EXPECT_TRUE(dispatch.readersExhausted());

    dispatch.close();
    EXPECT_FALSE(dispatch.readersExhausted());
}

TEST(ReplayDriverExportContractTest, ReportsSettledOnlyWhenBothQueuesDrain) {

    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);

    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);

    EXPECT_TRUE(driver.isReplaySettled());
    EXPECT_FALSE(driver.worldState().dimensionTransitionPending);

    driver.applyGamePacket(PacketIds::UpdateBlock, "pending");
    EXPECT_FALSE(driver.isReplaySettled());
    driver.clearPendingDispatches();
    EXPECT_TRUE(driver.isReplaySettled());

    keyframe::CameraRenderState const pose{1.0f, 2.0f, 3.0f, 4.0f, 5.0f, 0.0f, 60.0f};
    driver.moveExportObserver(pose);
    driver.onExportTimeline(true);
    auto const camera = fake::activeCameraOverride(gameTest.ctx);
    ASSERT_TRUE(camera);
    EXPECT_FLOAT_EQ(camera->position.x, 1.0f);
    EXPECT_FLOAT_EQ(camera->fov, 60.0f);
    EXPECT_EQ(calls(gameTest.ctx, "setCameraOverride"), 1);
}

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

    ReplayTestContext positiveContext;
    ReplayEngine      positiveEngine(positiveContext.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(positiveEngine, zip, "memory/spawn_positive.playback", positive, {}, &err)) << err;
    auto const positiveRequest = fake::replayState(positiveContext.ctx).launchRequest;
    ASSERT_TRUE(positiveRequest);
    EXPECT_EQ(positiveRequest->spawnX, 0);
    EXPECT_EQ(positiveRequest->spawnZ, 0);
    // initialCameraPose returns the recorded view when hasView is set, so the spawn floors that view.
    EXPECT_EQ(positiveRequest->spawnY, 66);
    positiveEngine.requestStop();

    PlaybackSnapshotContext negative{};
    negative.x       = -0.5f;
    negative.y       = 64.0f;
    negative.z       = -1.1f;
    negative.hasView = true;
    negative.viewX   = -0.5f;
    negative.viewY   = 65.62f;
    negative.viewZ   = -1.1f;

    ReplayTestContext negativeContext;
    ReplayEngine      negativeEngine(negativeContext.ctx);

    ASSERT_TRUE(startSpawnArchive(negativeEngine, zip, "memory/spawn_negative.playback", negative, {}, &err)) << err;
    auto const negativeRequest = fake::replayState(negativeContext.ctx).launchRequest;
    ASSERT_TRUE(negativeRequest);
    EXPECT_EQ(negativeRequest->spawnX, -1);
    EXPECT_EQ(negativeRequest->spawnZ, -2);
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

    ReplayTestContext gameTest;
    ReplayEngine      engine(gameTest.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(engine, zip, "memory/spawn_range.playback", context, {}, &err)) << err;
    // The snapshot range replaces the historical 300 ceiling. 400 floors into block 320.
    // The view is inside the range, so the spawn floors the view rather than the position above the range.
    auto const launchRequest = fake::replayState(gameTest.ctx).launchRequest;
    ASSERT_TRUE(launchRequest);
    EXPECT_EQ(launchRequest->spawnY, 80);
    EXPECT_EQ(launchRequest->spawnX, 8);
    engine.requestStop();

    // An unset range is not a dimension. The historical 300 ceiling stays.
    PlaybackSnapshotContext unrecorded = context;
    unrecorded.dimensionMinHeight      = 0;
    unrecorded.dimensionMaxHeight      = 0;
    ReplayTestContext unrecordedContext;
    ReplayEngine      unrecordedEngine(unrecordedContext.ctx);

    ASSERT_TRUE(startSpawnArchive(unrecordedEngine, zip, "memory/spawn_unrecorded.playback", unrecorded, {}, &err))
        << err;
    auto const unrecordedRequest = fake::replayState(unrecordedContext.ctx).launchRequest;
    ASSERT_TRUE(unrecordedRequest);
    EXPECT_EQ(unrecordedRequest->spawnY, 80);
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

    ReplayTestContext gameTest;
    ReplayEngine      engine(gameTest.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(engine, zip, "memory/anchor_later.playback", context, std::span{&move, 1}, &err))
        << err;
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    auto const observer = fake::activeCameraOverride(gameTest.ctx);

    ASSERT_TRUE(observer.has_value());
    EXPECT_NEAR(observer->position.y, 73.62f, 1e-3f);
    EXPECT_NEAR(observer->position.x, 0.0f, 1e-3f);
    engine.requestStop();
}

// --- R2 PlaybackArchiveReader & ReplayArchiveDispatch contract tests ---

[[nodiscard]] std::vector<uint8_t> toByteVector(std::string_view sv) {
    return std::vector<uint8_t>(
        reinterpret_cast<uint8_t const*>(sv.data()),
        reinterpret_cast<uint8_t const*>(sv.data()) + sv.size()
    );
}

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
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    ASSERT_TRUE(dispatch.stepTicks(3, driver, false, &err)) << err;
    ASSERT_EQ(dispatch.currentTick(), 3);
    ASSERT_EQ(calls(gameTest.ctx, "clearParticles"), 1);

    ASSERT_TRUE(dispatch.seekToTick(1, driver, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 1);
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 2);
    EXPECT_EQ(dispatch.currentChunkIndex(), 0);
    EXPECT_EQ(driver.streamer().appliedTick(), 1);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(dispatch.currentTick(), 2);
}

TEST(ReplayArchiveDispatchTest, DropsDuplicateLocalPlayerAndRejectsCorruptSnapshotWithoutReplacingRoster) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);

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
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    ASSERT_EQ(packets(gameTest.ctx, PacketIds::AddPlayer), std::vector<std::string>{player});
    EXPECT_EQ(dispatch.compatibilityReport().droppedFrames, 1u);
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(kRecordedPlayerUniqueId));
    auto const revision = dispatch.bindingRevision();

    EXPECT_FALSE(dispatch.beginChunkSnapshot(1, driver, &err));
    EXPECT_NE(err.find("CreateLocalPlayer"), std::string::npos);
    EXPECT_EQ(dispatch.bindingRevision(), revision);
    EXPECT_TRUE(dispatch.roster().isKnownPlayer(kRecordedPlayerUniqueId));
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 1);
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::AddPlayer).size(), 1u);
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

TEST(ReplayArchiveDispatchTest, CrossChunkRewindReplacesEntitiesAndRestoresSnapshotInOrder) {
    namespace ActionNames = core::action::ActionNames;
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, true);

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
    auto const     earlyColumn = makeTerrainColumn(4);
    auto const     lateColumn  = makeTerrainColumn(5);
    ASSERT_TRUE(
        format::encodeChunkCache(
            {format::encodePersistentChunkColumn(earlyColumn), format::encodePersistentChunkColumn(lateColumn)},
            cache
        )
    );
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
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    ASSERT_TRUE(dispatch.seekToTick(1, driver, &err)) << err;
    ASSERT_EQ(dispatch.roster().size(), 2u);
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(201));
    ASSERT_TRUE(dispatch.roster().isKnownPlayer(202));
    auto const late = dispatch.roster().toWorldEntities();
    for (auto const& player : late) {
        ASSERT_TRUE(dispatch.resolveSubjectRawId(player.choice).has_value());
    }

    drainWorld(driver);
    fake::clearTrace(gameTest.ctx);
    ASSERT_TRUE(dispatch.seekToTick(0, driver, &err)) << err;
    drainWorld(driver);
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::AddPlayer), (std::vector<std::string>{spawn(101), spawn(102)}));
    EXPECT_EQ(
        packets(gameTest.ctx, PacketIds::FullChunkData),
        std::vector<std::string>{ports::packetCodec().encodePersistentChunkPackets(earlyColumn).levelChunkPayload}
    );
    auto const blocks = fake::tracePersistentBlocks(gameTest.ctx);
    ASSERT_EQ(blocks.size(), 1u);
    EXPECT_EQ(blocks.front().blockNbt, "block");
    auto const items = fake::tracePersistentItems(gameTest.ctx);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().itemNbt, "earlyItem");
    auto const trace = fake::traceSnapshot(gameTest.ctx);
    EXPECT_LT(
        std::ranges::find(trace, "applyPersistentBlockUpdates"),
        std::ranges::find(trace, "applyPersistentItemUpdate")
    );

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

TEST(ReplayArchiveDispatchTest, SuppressesNativeChunksCrossVersionOnlyWhenDriverSupportsPersistentChunks) {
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
        .dimensionId = 0,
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
        writer.writeGamePacket(PacketIds::UpdateBlock, "non_chunk_pkt");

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
        ReplayArchiveDispatch dispatch;
        ReplayTestContext     gameTest;
        WorldDriver           driver(gameTest.ctx);
        joinWorld(driver, true);

        ASSERT_TRUE(dispatch.open(zip, "memory/r2_cross_version.playback", "1.26.60", 944, &err)) << err;
        EXPECT_TRUE(dispatch.usingPersistentChunks());
        ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
        drainWorld(driver);
        ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
        drainWorld(driver);
        EXPECT_TRUE(nativePackets(gameTest.ctx).empty());
        EXPECT_EQ(
            packets(gameTest.ctx, PacketIds::FullChunkData),
            (std::vector<std::string>{nativeSnap.levelChunkPayload, nativeTick.levelChunkPayload})
        );
        EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateBlock), std::vector<std::string>{"non_chunk_pkt"});
        auto const blocks = fake::tracePersistentBlocks(gameTest.ctx);
        ASSERT_EQ(blocks.size(), 2u);
        EXPECT_EQ(blocks[0].blockNbt, "snap_block");
        EXPECT_EQ(blocks[1].blockNbt, "tick_block");
        auto const items = fake::tracePersistentItems(gameTest.ctx);
        ASSERT_EQ(items.size(), 2u);
        EXPECT_EQ(items[0].itemNbt, "snap_item");
        EXPECT_EQ(items[1].itemNbt, "tick_item");
    }

    {
        ReplayArchiveDispatch dispatch;
        ReplayTestContext     gameTest;
        WorldDriver           driver(gameTest.ctx);
        joinWorld(driver, true);
        auto caps                       = game::client::capabilitySnapshot(gameTest.ctx);
        caps.persistentBlocks.available = false;
        fake::setCapabilities(gameTest.ctx, caps);
        ASSERT_TRUE(dispatch.open(zip, "memory/r2_cross_version.playback", "1.26.60", 944, &err)) << err;
        EXPECT_TRUE(dispatch.usingPersistentChunks());
        ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
        ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;

        drainWorld(driver);
        auto const chunks = nativePackets(gameTest.ctx);
        ASSERT_EQ(chunks.size(), 4u);
        EXPECT_EQ(chunks[0].packetId, PacketIds::FullChunkData);
        EXPECT_EQ(chunks[1].packetId, PacketIds::SubChunkPacket);
        EXPECT_EQ(chunks[2].packetId, PacketIds::FullChunkData);
        EXPECT_EQ(chunks[3].packetId, PacketIds::SubChunkPacket);
        EXPECT_TRUE(packets(gameTest.ctx, PacketIds::FullChunkData).empty());
        EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateBlock), std::vector<std::string>{"non_chunk_pkt"});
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

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver, true);

    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::FullChunkData).size(), 1u);
    auto const chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 1u);
    ASSERT_EQ(chunks.front().packetId, PacketIds::SubChunkPacket);
    ports::DecodedSubChunkPacket remaining;
    ASSERT_TRUE(ports::packetCodec().parseSubChunkPacket(chunks.front().payload, remaining));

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

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver, true);

    ASSERT_TRUE(dispatch.open(zip, "memory/native_chunk_fallback.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.usingPersistentChunks());
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    auto chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks.front().packetId, PacketIds::FullChunkData);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 2u);
    EXPECT_EQ(chunks[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(chunks[1].payload, native.subChunkPayload);
    EXPECT_TRUE(packets(gameTest.ctx, PacketIds::FullChunkData).empty());
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    drainWorld(driver);
    EXPECT_EQ(dispatch.currentChunkIndex(), 1);
    EXPECT_EQ(dispatch.appliedTick(), 2);
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::FullChunkData).size(), 2u);
    auto const blocks = fake::tracePersistentBlocks(gameTest.ctx);
    ASSERT_EQ(blocks.size(), 1u);
    EXPECT_EQ(blocks.front().blockNbt, "snap_block");
    auto const items = fake::tracePersistentItems(gameTest.ctx);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().itemNbt, "tick_item");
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

    ReplayArchiveDispatch             dispatch;
    std::vector<ReplayModRecordEvent> records;
    PlaybackChannelDesc               desc{};
    desc.structSize = sizeof(desc);
    desc.kind       = PLAYBACK_CHANNEL_STATE;
    desc.version    = 1;
    desc.name       = "test:mod";
    desc.userData   = &records;
    desc.onReset    = [](void*) {};
    desc.onRecord   = [](void* data, PlaybackRecord const* record) {
        auto& event      = static_cast<std::vector<ReplayModRecordEvent>*>(data)->emplace_back();
        event.isBaseline = (record->flags & PLAYBACK_RECORD_BASELINE) != 0;
        event.catchUp    = (record->flags & PLAYBACK_RECORD_CATCH_UP) != 0;
        if (record->size) event.payload.assign(record->data, record->data + record->size);
    };
    struct Registration {
        uint32_t handle;
        ~Registration() { integration::ModDataRegistry::instance().unregisterChannel(handle); }
    } registration{integration::ModDataRegistry::instance().registerChannel(desc)};
    ASSERT_NE(registration.handle, 0u);
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);
    driver.onPausedChanged(true);
    ASSERT_FALSE(driver.shouldDispatchMemorySounds());

    ASSERT_TRUE(dispatch.open(zip, "memory/r2_mod_sound.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;

    ASSERT_EQ(records.size(), 1u);
    EXPECT_TRUE(records[0].isBaseline);
    EXPECT_FALSE(records[0].catchUp);
    EXPECT_EQ(records[0].payload, (std::vector<uint8_t>{0x01}));

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    ASSERT_EQ(records.size(), 2u);
    EXPECT_FALSE(records[1].isBaseline);
    EXPECT_FALSE(records[1].catchUp);
    EXPECT_EQ(records[1].payload, (std::vector<uint8_t>{0x02}));
    EXPECT_TRUE(fake::traceMemorySounds(gameTest.ctx).empty());

    ASSERT_TRUE(dispatch.stepTicks(1, driver, true, &err)) << err;
    ASSERT_EQ(records.size(), 3u);
    EXPECT_FALSE(records[2].isBaseline);
    EXPECT_TRUE(records[2].catchUp);
    EXPECT_EQ(records[2].payload, (std::vector<uint8_t>{0x03}));
    EXPECT_TRUE(fake::traceMemorySounds(gameTest.ctx).empty());
}

TEST(ReplayArchiveDispatchTest, DefersAndFlushesSnapshotWhenDriverReturnsDeferred) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writeForwardSeekArchive(zip, "memory/r2_deferred_snapshot.playback", &err)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    auto session        = game::client::sessionState(gameTest.ctx);
    session.dimensionId = session.guard.dimensionId = 1;
    fake::setSessionState(gameTest.ctx, session);

    ASSERT_TRUE(dispatch.open(zip, "memory/r2_deferred_snapshot.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 0);
    EXPECT_TRUE(fake::traceNativeChunks(gameTest.ctx).empty());

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(driver.streamer().appliedTick(), 0);
    EXPECT_EQ(dispatch.appliedTick(), 0);
    completeDimension(driver);
    ASSERT_TRUE(dispatch.flushDeferredSnapshot(driver, &err)) << err;
    EXPECT_FALSE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 1);
    EXPECT_EQ(fake::traceNativeChunks(gameTest.ctx).size(), 1u);

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(driver.streamer().appliedTick(), 1);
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
        writer.recordPacket(PacketIds::ChangeDimension, dimensionPacket(1));
        writer.recordPacket(PacketIds::UpdateBlock, "pkt2");
        writer.recordPacket(PacketIds::UpdateBlock, "pkt3");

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

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, "memory/r2_interrupt_tick.playback", "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;

    bool reachedEnd = false;
    ASSERT_TRUE(dispatch.stepOneTick(driver, false, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(calls(gameTest.ctx, "changeDimension"), 1);
    EXPECT_EQ(driver.streamer().appliedTick(), 0);
    EXPECT_TRUE(fake::traceEntityMoves(gameTest.ctx).empty());

    EXPECT_TRUE(dispatch.hasInterruptedTick());
    EXPECT_EQ(dispatch.appliedTick(), 0);

    completeDimension(driver);
    ASSERT_TRUE(dispatch.stepOneTick(driver, false, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    drainWorld(driver);
    EXPECT_EQ(calls(gameTest.ctx, "changeDimension"), 1);
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateBlock), (std::vector<std::string>{"pkt2", "pkt3"}));
    EXPECT_EQ(driver.streamer().appliedTick(), 1);
    auto const pose = dispatch.sampleEntityAnchor(ReplaySampleTime{1, 1}, {});
    ASSERT_TRUE(pose);
    EXPECT_FLOAT_EQ(pose->x, 5.0f);

    EXPECT_FALSE(dispatch.hasInterruptedTick());
    EXPECT_EQ(dispatch.appliedTick(), 1);
}

// --- R2 ReplayEngine hooks & tickClientTick contract tests ---

[[nodiscard]] bool writeMultiChunkR2Archive(
    FakeZipArchive&              zip,
    std::filesystem::path const& path,
    int                          ticksPerChunk,
    int                          chunkCount,
    bool                         includeConfigPacket,
    std::string*                 error,
    bool                         forceChunkSnapshots = false,
    bool                         includePlayer       = false,
    bool                         includeTerrain      = false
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
                .x             = 12.0f + static_cast<float>(chunk),
                .y             = 65.0f,
                .z             = -4.0f,
                .dimensionName = (chunk % 2 == 0) ? "overworld" : "nether",
            }
        );
        if (chunk == 0 && includeConfigPacket) {
            writer.writeConfigurationPacket(PacketIds::SetTime, "cfg_pkt");
        }
        if (chunk == 0 && includeTerrain) {
            writer.writeGamePacket(PacketIds::SubChunkPacket, makeSingleEntrySubChunkPacket(0, 4, 0, "terrain"));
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
            writer.writeGamePacket(PacketIds::UpdateBlock, "tick_pkt");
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
    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(zip, path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;

    ASSERT_TRUE(dispatch.seekToTick(4, driver, &err)) << err;
    ASSERT_TRUE(dispatch.hasDeferredSnapshot());
    completeDimension(driver);
    ASSERT_TRUE(dispatch.flushDeferredSnapshot(driver, &err)) << err;
    EXPECT_EQ(dispatch.currentChunkIndex(), 1);
    EXPECT_EQ(dispatch.appliedTick(), 4);
    EXPECT_EQ(calls(gameTest.ctx, "setSeekBulkCatchUp"), 0);
    ASSERT_TRUE(dispatch.seekToTick(2, driver, &err)) << err;
    ASSERT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 2);
    completeDimension(driver);

    ASSERT_TRUE(dispatch.flushDeferredSnapshot(driver, &err)) << err;
    ASSERT_FALSE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(dispatch.appliedTick(), 0);
    ASSERT_TRUE(dispatch.resumeSeekToTick(2, driver, &err)) << err;
    EXPECT_EQ(dispatch.appliedTick(), 2);
    drainWorld(driver);
    EXPECT_EQ(driver.streamer().appliedTick(), 2);
    EXPECT_EQ(calls(gameTest.ctx, "setSeekBulkCatchUp"), 0);
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateBlock).size(), 2u);
}

void checkLongSeekCatchUp(bool exportSeek) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);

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
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    ASSERT_TRUE(dispatch.seekToTick(42, driver, ReplayArchiveDispatch::SeekOptions{.exportSeek = exportSeek}, &err))
        << err;
    EXPECT_EQ(calls(gameTest.ctx, "setSeekBulkCatchUp"), exportSeek ? 0 : 2);
    EXPECT_FALSE(fake::replayState(gameTest.ctx).seekBulkCatchUp);
    EXPECT_EQ(dispatch.appliedTick(), 42);
    EXPECT_EQ(driver.streamer().appliedTick(), 42);
    auto const moves = fake::traceEntityMoves(gameTest.ctx);
    ASSERT_EQ(moves.size(), exportSeek ? 42u : 41u);
    for (std::size_t i = 0; i < moves.size(); ++i)
        EXPECT_FLOAT_EQ(moves[i].x, static_cast<float>(i + (exportSeek ? 1u : 2u)));
}

TEST(ReplayArchiveDispatchTest, PreviewSeekFlushesBulkMovesBeforeFinalFortyTicks) { checkLongSeekCatchUp(false); }

TEST(ReplayArchiveDispatchTest, LongExportSeekNeverEntersBulkMode) { checkLongSeekCatchUp(true); }

struct ReplaySession {
    FakePlatformHost       host;
    ScopedFakePlatformHost scopedHost{host};
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip{zip};
    ReplayTestContext      env;
    ReplayEngine           engine{env.ctx};
    std::filesystem::path  path{"memory/client_ticks.playback"};

    ReplaySession() {
        host.gameVersion     = "1.26.60";
        host.protocolVersion = 944;
    }

    void launch(int ticks, int chunks, bool force = false, bool config = false) {
        std::string err;
        ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, ticks, chunks, config, &err, force)) << err;
        ASSERT_TRUE(engine.start(path));
    }
    void start(int ticks, int chunks, bool force = false, bool config = false) {
        launch(ticks, chunks, force, config);
        makeReadyReplayWorld(engine);
        ASSERT_TRUE(engine.isReplayWorldReady());
        ASSERT_TRUE(engine.isPaused());
        ASSERT_EQ(engine.getAppliedReplayTick(), 0);
    }
    void inPlaceReload() {
        auto caps                  = game::client::capabilitySnapshot(env.ctx);
        caps.worldLaunch.available = false;
        fake::setCapabilities(env.ctx, caps);
    }
};

void settleSeek(ReplayEngine& engine) {
    for (int i = 0; i < 32 && (engine.isSeekPending() || engine.isSeekDrainPending()); ++i) {
        if (engine.isDimensionTransitionPending()) completeDimension(engine.driver());
        driveTick(engine);
        driveUpdate(engine);
    }
    ASSERT_FALSE(engine.isSeekPending());
    ASSERT_FALSE(engine.isSeekDrainPending());
}

void startInterruptedReplay(ReplaySession& session, int interruptAt) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "Interrupted",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20
        },
        PlaybackSnapshotContext{}
    );
    for (int tick = 1; tick <= 4; ++tick) {
        if (tick == interruptAt) writer.recordPacket(PacketIds::ChangeDimension, dimensionPacket(1));
        writer.recordPacket(PacketIds::UpdateBlock, std::to_string(tick));
        writer.recordTick();
    }
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(session.zip, session.path, &error)) << error;
    ASSERT_TRUE(session.engine.start(session.path));
    makeReadyReplayWorld(session.engine);
}

TEST(ReplayEngineTest, ControlPlaneAllowsSynchronousStartFromPendingReload) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.requestReloadCurrentReplay(3));
    ASSERT_TRUE(engine.hasPendingReload());
    auto menu            = game::client::sessionState(ctx);
    menu.clientAvailable = true;
    menu.leaveDone       = true;
    fake::setSessionState(ctx, menu);
    for (int i = 0; i < 20 && engine.driver().worldState().active; ++i) engine.driver().tickWorldLifecycle(0.25f);
    driveUpdate(engine);
    ASSERT_TRUE(engine.isActive());
    EXPECT_FALSE(engine.hasPendingReload());
    EXPECT_EQ(calls(ctx, "launchReplayWorld"), 2);
    makeReadyReplayWorld(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 3);
}

TEST(ReplayEngineTest, LiveWorldExitStopsActiveSessionOnNextControlPlaneTick) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    engine.notifyLiveWorldExited();
    EXPECT_TRUE(engine.isActive());
    driveUpdate(engine);
    EXPECT_FALSE(engine.isActive());
}

TEST(ReplayEngineTest, NewLiveSessionIgnoresStaleWorldExit) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
    engine.notifyLiveWorldExited();
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    driveUpdate(engine);
    EXPECT_TRUE(engine.isActive());
    engine.exitLiveSession();
}

TEST(ReplayEngineTest, SynchronousLiveSeekAndExportCutNeverArmDriverDrain) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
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
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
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

TEST(ReplayEngineTest, ControlPlaneSettlesWorldWithoutAdvancingReplay) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1);
    driveUpdate(engine);
    EXPECT_FALSE(engine.hasJoinedReplayWorld());
    makeReadyReplayWorld(ctx);
    engine.driver().tickWorldLifecycle(0.25f);
    EXPECT_FALSE(engine.hasJoinedReplayWorld());
    engine.driver().tickWorldLifecycle(0.25f);
    ASSERT_TRUE(engine.hasJoinedReplayWorld());
    driveTick(engine);
    driveUpdate(engine);
    ASSERT_TRUE(engine.setPaused(false));
    fake::setSteadyNowNs(ctx, 90'000'000'000);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
}

TEST(ReplayEngineTest, CancellingPendingArchiveCutClearsDriverDrainWithoutRestoreSeek) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.beginExportTimeline(0));
    settleSeek(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_TRUE(engine.beginExportCutSeek(5, true));
    ASSERT_TRUE(engine.isSeekDrainPending());
    ASSERT_TRUE(engine.isExportSeekRequested());
    auto const finishes = engine.seekFinishCount();
    engine.endExportTimeline();
    driveUpdate(engine);
    EXPECT_FALSE(engine.isSeekDrainPending());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_EQ(engine.seekFinishCount(), finishes);
    EXPECT_FALSE(fake::replayState(ctx).exportTimelineActive);
}

TEST(ReplayEngineTest, ExportCapturesCommittedBoundaryBeforeNextChunkSnapshotIsReady) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(2, 2, true);
    using TickState = ports::ReplayExportTickState;
    ASSERT_TRUE(engine.beginExportTimeline(0));
    settleSeek(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    for (int tick = 1; tick <= 2; ++tick) {
        ASSERT_EQ(engine.prepareExportTick(tick), TickState::Waiting);
        driveTick(engine);
        driveUpdate(engine);
        ASSERT_EQ(engine.prepareExportTick(tick), TickState::Ready);
    }
    EXPECT_TRUE(engine.hasPendingChunkBoundary());
    EXPECT_TRUE(engine.isReadyForExport());
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    ASSERT_EQ(engine.prepareExportTick(3), TickState::Waiting);
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    driveTick(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    fake::setChunkDrainStatus(ctx, Drain::Idle);
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    completeDimension(engine.driver());
    for (int i = 0; i < 6 && engine.getAppliedReplayTick() < 3; ++i) {
        driveTick(engine);
        driveUpdate(engine);
    }
    EXPECT_EQ(engine.prepareExportTick(3), TickState::Ready);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    engine.endExportTimeline();
}

TEST(ReplayEngineTest, ClientTickWaitsAtForcedSnapshotBoundaryUntilMutationReady) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(2, 2, true);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    ASSERT_TRUE(engine.hasPendingChunkBoundary());
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    driveTick(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    EXPECT_TRUE(engine.hasPendingChunkBoundary());
    fake::setChunkDrainStatus(ctx, Drain::Idle);
    driveTick(engine);
    ASSERT_TRUE(engine.hasDeferredSnapshot());
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    completeDimension(engine.driver());
    driveTicks(engine, 2);
    EXPECT_EQ(engine.currentChunkIndex(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    EXPECT_FALSE(engine.hasDeferredSnapshot());
}

TEST(ReplayEngineTest, ClientTickReportsFailedForcedSnapshotMutation) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(2, 2, true);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    ASSERT_TRUE(engine.hasPendingChunkBoundary());
    fake::failNextReplayCall(ctx, "changeDimension");
    driveTick(engine);
    EXPECT_FALSE(engine.isActive());
    EXPECT_FALSE(fake::logMessages(ctx).empty());
    EXPECT_EQ(calls(ctx, "changeDimension"), 1);
}

TEST(ReplayEngineTest, ClientTickSeekFinishesOnceAfterDimensionTransitionAndCatchUp) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(4, 2, true);
    engine.requestSeek(6);
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    ASSERT_TRUE(engine.hasDeferredSnapshot());
    driveTick(engine);
    EXPECT_EQ(engine.seekFinishCount(), 0u);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    completeDimension(engine.driver());
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.getAppliedReplayTick(), 6);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock).size(), 2u);
    driveTick(engine);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
}

TEST(ReplayEngineTest, ClientTickWorldFailureStopsSessionAndReportsOnce) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    fake::setChunkDrainStatus(ctx, Drain::Failed);
    driveTick(engine);
    ASSERT_FALSE(engine.isActive());
    auto const logs = fake::logMessages(ctx);
    ASSERT_FALSE(logs.empty());
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(fake::logMessages(ctx), logs);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
}

TEST(ReplayEngineTest, ClientTickPausesAtFinalTickAndNotifiesDriverOnce) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(3, 1);
    ASSERT_TRUE(engine.setPaused(false));
    fake::clearTrace(ctx);
    driveTicks(engine, 4);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.getAppliedReplayTick(), 3);
    driveTick(engine);
    EXPECT_EQ(calls(ctx, "setLevelSimPaused"), 1);
}

TEST(ReplayEngineTest, ClientTickFreezeAdvancesPlayheadThenSeeksWorldOnRelease) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 4);
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(engine.seekFinishCount(), 0u);
    EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
    driveTick(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_FALSE(engine.isPaused());
}

TEST(ReplayEngineTest, InPlaceReloadMountsAndUnmountsServerPacks) {
    ReplaySession session;
    auto&         engine                                      = session.engine;
    auto&         ctx                                         = session.env.ctx;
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
    makeReadyReplayWorld(engine);
    session.inPlaceReload();
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.requestReloadCurrentReplay(0));
    EXPECT_EQ(calls(ctx, "mountReplayArchivePacks"), 1);
    EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
    session.host.hostConfig.replay.disableServerResourcePacks = true;
    ASSERT_TRUE(engine.requestReloadCurrentReplay(0));
    EXPECT_EQ(calls(ctx, "unmountResourcePacks"), 1);
    EXPECT_TRUE(engine.loadedWithServerResourcePacksDisabled());
}

TEST(ReplayEngineTest, InPlaceReloadRejectsCorruptMetadataAndReportsLandingFailure) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(4, 2, true);
    session.inPlaceReload();
    std::string err;
    ASSERT_TRUE(session.zip.replaceEntry(session.path, "metadata.json", "bad", err));
    EXPECT_FALSE(engine.requestReloadCurrentReplay(2));
    EXPECT_TRUE(engine.isActive());
    ASSERT_TRUE(writeMultiChunkR2Archive(session.zip, session.path, 4, 2, false, &err, true));
    ASSERT_TRUE(engine.requestReloadCurrentReplay(6));
    fake::failNextReplayCall(ctx, "changeDimension");
    driveTicks(engine, 3);
    EXPECT_FALSE(engine.isActive());
    EXPECT_FALSE(fake::logMessages(ctx).empty());
}

TEST(ReplayEngineTest, R2ArchiveOpenCompatStatsAndPassThroughHooks) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(5, 1, false, true);
    auto const launch = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(launch);
    EXPECT_EQ(launch->replayFilePath, session.path.string());
    EXPECT_EQ(launch->networkVersion, 944);
    EXPECT_EQ(engine.getTotalTicks(), 5);
    EXPECT_EQ(engine.recordedGameVersion(), "1.26.60");
    EXPECT_EQ(engine.compatibilityReport().mode, format::ReplayCompatibilityMode::SameProtocol);
    auto const before = engine.compatibilityReport().droppedPackets;
    engine.driver().applyLocalPlayerPayload("bad");
    EXPECT_GT(engine.compatibilityReport().droppedPackets, before);
    engine.setTimeOfDayOverride(6000);
    engine.enforceReplayWorldTime(0.25f);
    EXPECT_TRUE(fake::activeWorldEnvironment(ctx));
    engine.publishCompatSnapshot();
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
    engine.setShotSubject(std::string("ent-1"));
    EXPECT_FALSE(engine.hasPendingReload());
    ASSERT_TRUE(engine.requestReloadCurrentReplay(999));
    EXPECT_TRUE(engine.hasPendingReload());
    EXPECT_FALSE(engine.isActive());
}

TEST(ReplayEngineTest, StartsPausedAndHoldsFirstSnapshotAtTickZeroUntilResumed) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1);
    driveTick(engine);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_TRUE(fake::traceNativeChunks(ctx).empty());
    makeReadyReplayWorld(engine);
    ASSERT_EQ(fake::traceNativeChunks(ctx).size(), 1u);
    driveTicks(engine, 4);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
}

TEST(ReplayEngineTest, R2TickClientTickWorldReadyInjectionHoldAndDeferredSnapshot) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(4, 2, true);
    driveTick(engine);
    EXPECT_FALSE(engine.isReplayWorldReady());
    EXPECT_TRUE(fake::traceNativeChunks(ctx).empty());
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.isReplayWorldReady());
    ASSERT_TRUE(engine.setPaused(false));
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    fake::setChunkDrainStatus(ctx, Drain::Idle);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    engine.requestSeek(6);
    driveTick(engine);
    ASSERT_TRUE(engine.hasDeferredSnapshot());
    driveTick(engine);
    EXPECT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(fake::traceNativeChunks(ctx).size(), 1u);
    completeDimension(engine.driver());
    settleSeek(engine);
    EXPECT_EQ(fake::traceNativeChunks(ctx).size(), 2u);
    EXPECT_EQ(engine.getCurrentTick(), 6);
}

TEST(ReplayEngineTest, ClientTickHoldsClockAndPacketsUntilSeekDrainCompletes) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.setPaused(false));
    engine.driver().setBulkSeekMode(true);
    ASSERT_TRUE(engine.isSeekDrainPending());
    driveTicks(engine, 3);
    driveUpdate(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    engine.driver().setBulkSeekMode(false);
    ASSERT_FALSE(engine.isSeekDrainPending());
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), std::vector<std::string>{"tick_pkt"});
}

TEST(ReplayEngineTest, R2TickClientTickSteppingSeekAndFreezeTrack) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_FALSE(fake::replayState(ctx).levelSimPaused);
    ASSERT_TRUE(engine.setPaused(true));
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
    ASSERT_TRUE(engine.setPaused(false));
    engine.requestSeek(6);
    ASSERT_TRUE(engine.isSeekPending());
    settleSeek(engine);
    EXPECT_GE(calls(ctx, "flushNativeLandingChunks"), 1);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.getAppliedReplayTick(), 6);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    engine.requestSeek(2);
    settleSeek(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
}

TEST(ReplayEngineTest, R3PrepClientTickContinuousExportAndCutSeek) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    EXPECT_FALSE(engine.hasDeferredSnapshot());

    ASSERT_TRUE(engine.beginExportTimeline(2));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(engine.isExportSeekRequested());

    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Continuous);
    EXPECT_FALSE(engine.isExportSeekRequested());

    // Continuous export queues the target until the next client tick.
    EXPECT_EQ(engine.prepareExportTick(3), ports::ReplayExportTickState::Waiting);
    EXPECT_EQ(engine.getCurrentTick(), 2);

    EXPECT_TRUE(engine.setPaused(false));
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.prepareExportTick(3), ports::ReplayExportTickState::Ready);

    ASSERT_TRUE(engine.beginExportCutSeek(5, true));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(engine.isExportSeekRequested());
    ASSERT_TRUE(engine.isSeekDrainPending());
    settleSeek(engine);
    EXPECT_TRUE(fake::replayState(ctx).exportTimelineActive);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    EXPECT_EQ(engine.prepareExportTick(5), ports::ReplayExportTickState::Ready);

    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    engine.requestStop();
}

TEST(ReplayEngineTest, R3PrepClientTickMidTickInterruptSkipsAfterAdvanceUntilResumed) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    startInterruptedReplay(session, 1);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    completeDimension(engine.driver());
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), std::vector<std::string>{"1"});
    engine.requestSeek(1);
    settleSeek(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_TRUE(engine.isPaused());
}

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
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.zip, session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    engine.setFullscreenNativeControl(true, true);
    makeReadyReplayWorld(engine.driver());
    fake::clearTrace(ctx);
    driveTick(engine);
    driveUpdate(engine);
    auto seed = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(seed);
    fake::setClientCameraCapture(ctx, *seed);
    driveTick(engine);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
    EXPECT_EQ(calls(ctx, "clearCameraOverride"), 1);
    for (bool paused : {true, false}) {
        ASSERT_TRUE(engine.setPaused(paused));
        for (int i = 0; i < 2; ++i) {
            seed->position.x += 4;
            seed->yaw        += 10;
            fake::setClientCameraCapture(ctx, *seed);
            driveTick(engine);
            EXPECT_FALSE(fake::activeCameraOverride(ctx));
            EXPECT_EQ(calls(ctx, "clearCameraOverride"), 1);
            auto const pose = engine.captureClientCamera();
            ASSERT_TRUE(pose);
            EXPECT_FLOAT_EQ(static_cast<float>(pose->x), seed->position.x);
            EXPECT_FLOAT_EQ(pose->yaw, seed->yaw);
            auto const view = engine.currentCameraViewpoint();
            ASSERT_TRUE(view);
            EXPECT_FLOAT_EQ(view->x, seed->position.x);
        }
    }
}

TEST(ReplayEngineTest, PreviewFollowAndExportRetainCameraOwnershipDuringNativeEdit) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.zip, session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    engine.setFullscreenNativeControl(true, false);
    auto const timeline = makeSingleKeyframeTimeline();
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    for (int frame = 0; frame < 2; ++frame) {
        driveTick(engine);
        EXPECT_TRUE(keyframe::wasPreviewCameraApplied());
        auto const pose = fake::activeCameraOverride(ctx);
        ASSERT_TRUE(pose);
        EXPECT_FLOAT_EQ(pose->position.x, 100.0f);
    }
    engine.setFullscreenNativeControl(true, true);
    engine.evaluateCameraPresentation();
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.setFollowRecordedPlayer(true);
    for (int i = 0; i < 2; ++i) {
        driveTick(engine);
        auto const render = engine.observerRenderSnapshot();
        EXPECT_TRUE(render.followViewActive);
        ASSERT_TRUE(render.eyeAnchor);
        auto const pose = fake::activeCameraOverride(ctx);
        ASSERT_TRUE(pose);
        EXPECT_FLOAT_EQ(pose->position.x, render.eyeAnchor->x);
    }
    ASSERT_TRUE(engine.beginExportTimeline(2));
    settleSeek(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    keyframe::CameraRenderState const exportPose{123.0f, 120.0f, -300.0f, 33.0f, -12.0f, 0.0f, 50.0f};
    engine.setExportCameraViewpoint(exportPose);
    engine.updateExportObserver(exportPose);
    driveTick(engine);
    auto const render = engine.observerRenderSnapshot();
    ASSERT_TRUE(render.evaluatedCamera);
    EXPECT_FLOAT_EQ(render.evaluatedCamera->x, exportPose.x);
    auto const pose = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(pose);
    EXPECT_FLOAT_EQ(pose->position.x, exportPose.x);
    engine.endExportTimeline();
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

TEST(ReplayEngineTest, ClientTickPreviewSamplesCustomThirdPersonAndLookAtWithoutDeadlock) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.zip, session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_GE(entitySamplerCalls, 1);
    EXPECT_GE(validAnchorCalls, 1);
    EXPECT_EQ(calls(ctx, "setCameraOverride"), 1);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    int const callsAfterCustomTp = entitySamplerCalls;
    int const anchorsAfterCustom = validAnchorCalls;
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_GT(entitySamplerCalls, callsAfterCustomTp);
    EXPECT_GT(validAnchorCalls, anchorsAfterCustom);
    EXPECT_EQ(calls(ctx, "setCameraOverride"), 2);
    auto const pose = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(pose);
    EXPECT_NEAR(pose->position.x, 0.0f, 1e-3f);
    EXPECT_NEAR(pose->position.y, 75.0f, 1e-3f);
    EXPECT_NEAR(pose->position.z, 0.0f, 1e-3f);
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.requestStop();
}

TEST(ReplayEngineTest, ClientTickSkipsPreviewCameraAndSamplingDuringActiveExport) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.zip, session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    driveTick(engine);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    ASSERT_TRUE(engine.beginExportTimeline(2));
    ASSERT_TRUE(fake::replayState(ctx).exportTimelineActive);
    keyframe::CameraRenderState const exportPose{500.0f, 120.0f, -300.0f, 33.0f, -12.0f, 0.0f, 50.0f};
    engine.updateExportObserver(exportPose);
    fake::clearTrace(ctx);
    int const before = entitySamplerCalls;
    settleSeek(engine);
    EXPECT_EQ(entitySamplerCalls, before);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    driveTick(engine);
    EXPECT_EQ(entitySamplerCalls, before);
    EXPECT_EQ(calls(ctx, "setCameraOverride"), 0);
    auto const pose = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(pose);
    EXPECT_FLOAT_EQ(pose->position.x, 500.0f);
    EXPECT_FLOAT_EQ(pose->position.y, 120.0f);
    EXPECT_FLOAT_EQ(pose->position.z, -300.0f);
    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.requestStop();
}

TEST(ReplayEngineTest, StagedReloadPropagatesPackAndScheduleFailures) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(5, 1);
    session.inPlaceReload();
    fake::failNextReplayCall(ctx, "unmountResourcePacks");
    EXPECT_FALSE(engine.requestReloadCurrentReplay(2));
    EXPECT_TRUE(engine.isActive());
    EXPECT_EQ(engine.getTotalTicks(), 5);
    std::string err;
    EXPECT_FALSE(engine.driver().schedulePendingReload({}, 2, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_FALSE(engine.hasPendingReload());
}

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

    ReplayTestContext gameTest;
    ReplayEngine      engine(gameTest.ctx);
    ASSERT_TRUE(engine.start(path));
    makeReadyReplayWorld(engine);
    auto const playerCount = engine.replayPlayers().size();
    auto const entityCount = engine.replayEntities().size();
    ASSERT_GE(playerCount, 1u);
    ASSERT_GE(entityCount, 1u);
    ASSERT_TRUE(engine.resolveReplaySubjectRawId(formatUuidString(kAliceUuid)).has_value());
    ASSERT_TRUE(engine.setPaused(false));

    std::atomic<bool> writerDone{false};
    std::thread       writer([&]() {
        for (int i = 0; i < 200; ++i) {
            if (engine.isDimensionTransitionPending()) completeDimension(engine.driver());
            driveTick(engine);
            driveUpdate(engine);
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
TEST(ReplayEngineTest, FailedInitialSnapshotPrimeNotifiesAndRetriesWithoutAdvancing) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1);
    makeReadyReplayWorld(engine.driver());
    auto world        = game::client::sessionState(ctx);
    world.dimensionId = world.guard.dimensionId = 1;
    fake::setSessionState(ctx, world);
    fake::failNextReplayCall(ctx, "changeDimension");
    driveTick(engine);
    EXPECT_FALSE(engine.isActive());
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_TRUE(fake::traceNativeChunks(ctx).empty());
    EXPECT_FALSE(fake::logMessages(ctx).empty());
    engine.driver().resetWorldLifecycle();
    world.inWorld     = false;
    world.leaveDone   = true;
    world.dimensionId = world.guard.dimensionId = 0;
    fake::setSessionState(ctx, world);
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    EXPECT_TRUE(engine.isActive());
    EXPECT_EQ(engine.getAppliedReplayTick(), 0);
    EXPECT_EQ(fake::traceNativeChunks(ctx).size(), 1u);
}

TEST(ReplayEngineTest, FailedSeekAndFailedStepStopBeforeDeliveringNextTick) {
    for (bool seek : {false, true}) {
        ReplaySession session;
        session.start(2, 2, true);
        auto& engine = session.engine;
        auto& ctx    = session.env.ctx;
        ASSERT_TRUE(engine.setPaused(false));
        driveTicks(engine, 2);
        ASSERT_EQ(engine.getAppliedReplayTick(), 2);
        fake::failNextReplayCall(ctx, "changeDimension");
        if (seek) engine.requestSeek(3);
        driveTick(engine);
        EXPECT_FALSE(engine.isActive());
        EXPECT_FALSE(engine.isSeekPending());
        EXPECT_FALSE(fake::logMessages(ctx).empty());
        EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock).size(), 2u);
    }
}

TEST(ReplayEngineTest, ClientTickMidTickInterruptAdvancesPlayheadOnlyByCommittedTicks) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    startInterruptedReplay(session, 2);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(calls(ctx, "changeDimension"), 1);
    completeDimension(engine.driver());
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 2);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), (std::vector<std::string>{"1", "2"}));
}

TEST(ReplayEngineTest, SeekAndAdvanceToTotalTicksWorkCleanly) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    engine.requestSeek(8);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 8);
    EXPECT_EQ(engine.getAppliedReplayTick(), 8);
    EXPECT_TRUE(engine.isPaused());
    engine.requestSeek(7);
    settleSeek(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 8);
    EXPECT_EQ(engine.getAppliedReplayTick(), 8);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_GE(calls(ctx, "flushNativeLandingChunks"), 1);
}

TEST(ReplayEngineTest, OrdinarySeekLandsPausedWhileFreezeJumpResumesPlayback) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    for (int target : {6, 2}) {
        ASSERT_TRUE(engine.setPaused(false));
        auto const count = engine.seekFinishCount();
        engine.requestSeek(target);
        settleSeek(engine);
        EXPECT_EQ(engine.seekFinishCount(), count + 1);
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), target);
        EXPECT_EQ(engine.getAppliedReplayTick(), target);
        EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
    }
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.setPaused(false));
    auto const count = engine.seekFinishCount();
    driveTicks(engine, 3);
    settleSeek(engine);
    EXPECT_EQ(engine.seekFinishCount(), count + 1);
    EXPECT_FALSE(engine.isPaused());
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
    EXPECT_EQ(engine.getCurrentTick(), 5);
}

TEST(ReplayEngineTest, ClientTickAutoPauseAtEndNotifiesDriverOnce) {
    for (bool freeze : {false, true}) {
        ReplaySession session;
        session.start(8, 1);
        auto& engine = session.engine;
        auto& ctx    = session.env.ctx;
        if (freeze) engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
        ASSERT_TRUE(engine.setPaused(false));
        for (int i = 0; i < 20 && engine.getCurrentTick() < 7; ++i) {
            driveTick(engine);
            driveUpdate(engine);
        }
        ASSERT_EQ(engine.getCurrentTick(), 7);
        ASSERT_FALSE(engine.isPaused());
        fake::clearTrace(ctx);
        driveTicks(engine, 3);
        EXPECT_TRUE(engine.isPaused());
        EXPECT_EQ(engine.getCurrentTick(), 8);
        EXPECT_EQ(engine.getAppliedReplayTick(), 8);
        EXPECT_EQ(calls(ctx, "setLevelSimPaused"), 1);
    }
}

TEST(ReplayEngineTest, MissingClientTickBlocksArchiveAndLiveStartWithDiagnostic) {
    ReplaySession session;
    auto&         ctx    = session.env.ctx;
    auto&         engine = session.engine;
    std::string   error;
    ASSERT_TRUE(writeMultiChunkR2Archive(session.zip, session.path, 8, 1, false, &error)) << error;
    auto caps                 = game::client::capabilitySnapshot(ctx);
    caps.clientTick.available = false;
    caps.clientTick.reason    = "ClientInstance::onTick missing";
    fake::setCapabilities(ctx, caps);
    auto const diagnostics = [&] {
        return std::ranges::count_if(fake::logMessages(ctx), [&](std::string const& message) {
            return message.find("clientTick") != std::string::npos
                && message.find(caps.clientTick.reason) != std::string::npos;
        });
    };
    auto const before = diagnostics();
    EXPECT_FALSE(engine.start(session.path));
    EXPECT_FALSE(engine.isActive());
    EXPECT_FALSE(fake::replayState(ctx).launchRequest);
    auto const afterArchive = diagnostics();
    EXPECT_GT(afterArchive, before);
    engine.enterLiveSession();
    EXPECT_FALSE(engine.isActive());
    EXPECT_EQ(calls(ctx, "launchReplayWorld"), 0);
    EXPECT_GT(diagnostics(), afterArchive);
}

TEST(ReplayEngineTest, PendingSeekStaysUnconsumedAcrossUpdatesUntilClientTick) {
    ReplaySession session;
    session.start(20, 1);
    auto&      engine  = session.engine;
    auto const applied = engine.getAppliedReplayTick();
    engine.requestSeek(7);
    for (int i = 0; i < 20; ++i) {
        driveUpdate(engine);
        ASSERT_TRUE(engine.isSeekPending());
        EXPECT_EQ(engine.getAppliedReplayTick(), applied);
        EXPECT_EQ(engine.seekFinishCount(), 0u);
    }
    driveTick(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 7);
    EXPECT_EQ(engine.getAppliedReplayTick(), 7);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_FALSE(engine.isSeekDrainPending());
}

TEST(ReplayEngineTest, ConcurrentSeekRequestsSettleAfterControlPlaneDrain) {
    ReplaySession session;
    session.start(40, 1);
    auto& engine = session.engine;
    engine.requestSeek(4);
    for (int i = 0; i < 16 && engine.isSeekPending(); ++i) driveTick(engine);
    ASSERT_EQ(engine.seekFinishCount(), 1u);
    ASSERT_TRUE(engine.isSeekDrainPending());
    fake::setChunkDrainStatus(session.env.ctx, Drain::StreamingContinue);
    // Race only the thread-safe drain query with publication; hand off before mutating the driver.
    std::barrier<> handoff(2);
    std::thread    requester([&] {
        for (int target = 5; target <= 24; ++target) {
            handoff.arrive_and_wait();
            engine.requestSeek(target);
            handoff.arrive_and_wait();
        }
    });
    for (int i = 0; i < 20; ++i) {
        handoff.arrive_and_wait();
        EXPECT_TRUE(engine.isSeekDrainPending());
        handoff.arrive_and_wait();
        driveUpdate(engine);
        EXPECT_TRUE(engine.isSeekPending());
        EXPECT_EQ(engine.getAppliedReplayTick(), 4);
    }
    requester.join();
    ASSERT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.getAppliedReplayTick(), 4);
    fake::setChunkDrainStatus(session.env.ctx, Drain::Completed);
    driveUpdate(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 24);
    EXPECT_EQ(engine.getAppliedReplayTick(), 24);
    EXPECT_EQ(engine.seekFinishCount(), 2u);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    EXPECT_EQ(engine.getAppliedReplayTick(), 25);
}

TEST(ReplayEngineTest, DeterministicTickTracesAgreeAcrossProviderProfiles) {
    FakePlatformHost host;
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    FakeZipArchive         zip;
    ScopedFakeZipArchive   scopedZip(zip);
    auto const             path = "memory/provider_profiles.playback";
    std::string            error;
    ASSERT_TRUE(writeMultiChunkR2Archive(zip, path, 8, 2, false, &error, true, true, true)) << error;

    using TickTrace = std::vector<std::tuple<std::size_t, int, int, bool, uint64_t, std::size_t, std::size_t>>;
    auto const run  = [&](bool native, TickTrace& trace) {
        ReplayTestContext env;
        auto&             ctx = env.ctx;
        if (native) {
            game::CameraPose const pose{
                 {12.0f, 65.0f, -4.0f},
                90.0f,
                0.0f,
                0.0f,
                70.0f,
                true
            };
            fake::setClientCameraCapture(ctx, pose);
        } else {
            useStreamedChunks(ctx);
        }
        ReplayEngine engine(ctx);
        ASSERT_TRUE(engine.start(path));
        makeReadyReplayWorld(engine.driver());
        auto const tick = [&] {
            for (int frame = 0; frame < (native ? 1 : 6); ++frame) driveUpdate(engine);
            driveTick(engine);
            trace.emplace_back(
                trace.size(),
                engine.getCurrentTick(),
                engine.getAppliedReplayTick(),
                engine.isPaused(),
                engine.seekFinishCount(),
                engine.replayPlayers().size(),
                engine.replayEntities().size()
            );
        };
        tick();
        ASSERT_TRUE(engine.isReplayWorldReady());
        ASSERT_EQ(engine.driver().captureClientCamera().has_value(), native);
        auto const request = makeSubChunkRequestPacket(
            0,
            0,
            4,
            0,
            {
                SubChunkRequestOffset{0, 0, 0}
        }
        );
        fake::pushSubChunkRequest(ctx, request);
        ASSERT_TRUE(engine.setPaused(false));
        tick();
        tick();
        ASSERT_EQ(engine.getAppliedReplayTick(), 2);
        EXPECT_FALSE(engine.replayPlayers().empty());
        EXPECT_FALSE(engine.replayEntities().empty());
        EXPECT_EQ(nativePackets(ctx).empty(), !native);
        EXPECT_EQ(packets(ctx, PacketIds::SubChunkPacket).empty(), native);
        ASSERT_TRUE(engine.setPaused(true));
        tick();
        EXPECT_EQ(engine.getCurrentTick(), 2);
        ASSERT_TRUE(engine.setPaused(false));
        tick();
        EXPECT_EQ(engine.getCurrentTick(), 3);
        for (int target : {6, 1, 10}) {
            engine.requestSeek(target);
            tick();
            if (target == 10) {
                ASSERT_TRUE(engine.isDimensionTransitionPending());
                completeDimension(engine.driver());
            }
            for (int i = 0; i < 4; ++i) tick();
            ASSERT_FALSE(engine.isSeekPending());
            ASSERT_FALSE(engine.isSeekDrainPending());
            EXPECT_TRUE(engine.isPaused());
            EXPECT_EQ(engine.getCurrentTick(), target);
            EXPECT_EQ(engine.getAppliedReplayTick(), target);
        }
        ASSERT_EQ(engine.seekFinishCount(), 3u);
        ASSERT_EQ(game::client::sessionState(ctx).dimensionId, 1);
        ASSERT_TRUE(engine.setPaused(false));
        tick();
        tick();
        EXPECT_EQ(engine.getAppliedReplayTick(), 12);
    };
    TickTrace nativeTrace;
    TickTrace wireTrace;
    run(true, nativeTrace);
    run(false, wireTrace);
    ASSERT_EQ(nativeTrace.size(), 22u);
    EXPECT_EQ(nativeTrace, wireTrace);
}

TEST(ReplayEngineTest, ClientUpdateNeverAdvancesReplayTick) {
    ReplaySession session;
    session.start(200, 1);
    auto& engine = session.engine;
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_EQ(engine.getCurrentTick(), 1);
    for (int i = 0; i < 100; ++i) {
        driveUpdate(engine);
        EXPECT_EQ(engine.getCurrentTick(), 1);
        EXPECT_EQ(engine.getAppliedReplayTick(), 1);
    }
    EXPECT_EQ(packets(session.env.ctx, PacketIds::UpdateBlock).size(), 1u);
}

TEST(ReplayEngineTest, OnlyClientTickAdvancesPlayheadAndPausedHoldsTick) {
    ReplaySession session;
    session.start(20, 1);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    ASSERT_TRUE(engine.setPaused(false));
    for (int i = 1; i <= 5; ++i) {
        driveTick(engine);
        EXPECT_EQ(engine.getCurrentTick(), i);
        EXPECT_EQ(engine.getAppliedReplayTick(), i);
    }
    ASSERT_TRUE(engine.setPaused(true));
    driveTicks(engine, 10);
    engine.driver().applyGamePacket(PacketIds::UpdateBlock, "control");
    ASSERT_FALSE(engine.driver().isReplaySettled());
    driveUpdate(engine);
    ASSERT_TRUE(engine.driver().isReplaySettled());
    auto const sent = packets(ctx, PacketIds::UpdateBlock);
    ASSERT_EQ(sent.size(), 6u);
    EXPECT_EQ(sent.back(), "control");
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
}

TEST(ReplayEngineTest, SeekBlocksNormalAdvanceWhileDrainPending) {
    ReplaySession session;
    session.start(20, 1);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    engine.requestSeek(4);
    for (int i = 0; i < 16 && engine.isSeekPending(); ++i) driveTick(engine);
    ASSERT_EQ(engine.seekFinishCount(), 1u);
    ASSERT_EQ(engine.getAppliedReplayTick(), 4);
    ASSERT_EQ(engine.getCurrentTick(), 4);
    ASSERT_TRUE(engine.isSeekDrainPending());
    fake::setChunkDrainStatus(ctx, Drain::StreamingContinue);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 5);
    ASSERT_TRUE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.getAppliedReplayTick(), 4);
    fake::setChunkDrainStatus(ctx, Drain::Completed);
    driveUpdate(engine);
    ASSERT_FALSE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.getCurrentTick(), 4);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
}

TEST(ReplayEngineTest, CameraCaptureUnavailableNeverTreatsLivePoseAsFreeCamera) {
    ReplaySession session;
    session.start(20, 1);
    auto&            engine = session.engine;
    auto&            ctx    = session.env.ctx;
    game::CameraPose parked{
        {900.0f, 120.0f, -400.0f},
        135.0f,
        30.0f,
        0.0f,
        85.0f,
        true
    };
    fake::setLiveCameraPose(ctx, parked);
    ASSERT_TRUE(engine.driver().readLivePose().positionValid());
    ASSERT_FALSE(engine.driver().captureClientCamera());
    auto const seed = engine.currentCameraViewpoint();
    ASSERT_TRUE(seed);
    ASSERT_NE(seed->x, parked.position.x);
    engine.setFullscreenNativeControl(true, true);
    for (bool paused : {true, false}) {
        ASSERT_TRUE(engine.setPaused(paused));
        for (int i = 0; i < 3; ++i) {
            parked.position.x += 1.0f;
            fake::setLiveCameraPose(ctx, parked);
            driveTick(engine);
            driveUpdate(engine);
            ASSERT_FALSE(engine.driver().captureClientCamera());
            auto const view = engine.currentCameraViewpoint();
            ASSERT_TRUE(view);
            EXPECT_FLOAT_EQ(view->x, seed->x);
            EXPECT_FLOAT_EQ(view->yaw, seed->yaw);
            EXPECT_NE(view->x, parked.position.x);
        }
    }
}

} // namespace
} // namespace playback::core::replay
