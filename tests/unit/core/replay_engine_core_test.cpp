#include "playback/core/i18n/I18n.h"
#include "playback/core/recording/PassiveWorldCache.h"
#include "playback/core/replay/BlockOverridePolicy.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/HandSimUnpauseGate.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayClock.h"
#include "playback/core/replay/ReplayEntityRoster.h"
#include "playback/core/replay/ReplayHandPolicy.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayPlaybackClock.h"
#include "playback/core/replay/ReplayReloadState.h"
#include "playback/core/replay/ReplaySampleTime.h"
#include "playback/core/replay/ReplayTypes.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/Replayer.h"
#include "playback/core/replay/SimulationModePolicy.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/io/ZipArchive.h"
#include "testing/scoped_temp_dir.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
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
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/exporting/ExportSession.h"
#include "playback/keyframe/CameraTimelineEvaluator.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/UiSemanticTree.h"
#include "playback/state/editing/models/Track.h"
#include <nlohmann/json.hpp>
#include "playback/utils/PathUtf8.h"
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

void useClientObserver(game::Context& ctx) {
    // These fixtures drive client ticks only; there is no server task loop.
    auto caps = game::client::capabilities(ctx);
    caps.serverObserverFeet.available = false;
    fake::setCapabilities(ctx, caps);
}

void setPackOptOut(game::Context& ctx, bool disabled) {
    ASSERT_TRUE(game::isOk(game::system::writePreference(ctx, game::PreferenceFile::Replay,
        disabled ? R"({"disableServerResourcePacks":true})" : R"({"disableServerResourcePacks":false})")));
}

bool embedTestPack(game::Context& ctx, std::filesystem::path const& path, std::string& error) {
    auto paths = game::system::storagePaths(ctx);
    if (!game::isOk(paths)) return false;
    std::get<0>(paths).cache = path.parent_path().string();
    fake::setStoragePaths(ctx, std::get<0>(paths));
    return playback::io::replaceEntry(path, "resource_packs/index.json",
        R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})", error)
        && playback::io::replaceEntry(path, "resource_packs/abcdef012345/manifest.json",
        R"({"format_version":2,"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})",error);
}

void setWorldReady(game::Context& ctx, bool ready) {
    auto state = game::client::sessionState(ctx);
    state.worldReady = ready;
    fake::setSessionState(ctx, state);
}


void loadColumn(game::Context& ctx, int x, int z) {
    auto inputs = fake::recordingInputs(ctx);
    inputs.columns.try_emplace(game::ColumnKey{x, z});
    fake::setRecordingInputs(ctx, std::move(inputs));
}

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

void finishDimensionRequest(game::Context& ctx) {
    auto result = game::world::dimensionStatus(ctx);
    ASSERT_TRUE(game::isOk(result));
    auto status = std::get<0>(result);
    ASSERT_EQ(status.progress, game::NativeProgress::Pending);
    auto session = game::client::sessionState(ctx);
    session.guard.dimensionId = status.targetDimensionId;
    fake::setSessionState(ctx, session);
    status.progress = game::NativeProgress::Ready;
    fake::setDimensionChangeStatus(ctx, status);
}

void completeDimension(WorldDriver& driver) {
    finishDimensionRequest(driver.context());
    driver.tickWorldLifecycle(0.25f);
    driver.tickWorldLifecycle(0.25f);
    ASSERT_FALSE(driver.shouldInterruptCurrentTick());
}

void completeDimension(Replayer& engine) {
    finishDimensionRequest(engine.context());
    engine.onSessionChanged(game::client::sessionState(engine.context()));
    driveUpdate(engine);
    driveUpdate(engine);
    ASSERT_FALSE(engine.isDimensionTransitionPending());
}

void drainWorld(WorldDriver& driver) {
    for (int i = 0; i < 32 && !driver.isReplaySettled(); ++i) {
        driver.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(driver.beginClientTick());
        auto const status = driver.drainPendingInjection(std::nullopt, false);
        driver.endClientTick(false);
        ASSERT_NE(status, ChunkDrainStatus::Failed);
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
    auto actions = fake::actions(ctx);
    std::vector<format::SerializedPacket> out;
    auto levels = actions.levelChunks.begin(), subs = actions.subChunks.begin();
    for (auto const& name : fake::traceSnapshot(ctx)) {
        if (name == "applyLevelChunk" && levels != actions.levelChunks.end()) out.push_back({PacketIds::FullChunkData, *levels++});
        if (name == "applySubChunk" && subs != actions.subChunks.end()) out.push_back({PacketIds::SubChunkPacket, *subs++});
    }
    return out;
}

void useStreamedChunks(game::Context& ctx) {
    auto caps                     = game::client::capabilities(ctx);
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

using protocol::MinimalAddPlayerSpec;
using protocol::SubChunkCoord;
using protocol::SubChunkEntryData;
using protocol::SubChunkRequestOffset;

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
makeSingleEntrySubChunkPacket(int32_t x, int32_t y, int32_t z, std::string_view payloadBytes, int dimension = 0) {
    ByteBuffer buf;
    buf.writeByte(0u);
    buf.writeVarInt(dimension);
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

[[nodiscard]] std::shared_ptr<playback::keyframe::CameraTimelineEvaluator> makeConstantPreviewTimeline() {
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
    cameraTrack.keysByTick.emplace(100, kf);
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
    roster.observePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(aliceSpec), false);

    MinimalAddPlayerSpec recSpec;
    recSpec.uuid      = kSyntheticRecordedPlayerUuid;
    recSpec.name      = "Recorder";
    recSpec.runtimeId = kRecordedPlayerRuntimeId;
    recSpec.uniqueId  = kRecordedPlayerUniqueId;
    recSpec.x         = 1.0f;
    recSpec.y         = 70.0f;
    recSpec.z         = 2.0f;
    roster.observePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(recSpec), true);

    roster.observePacket(PacketIds::AddActor, makeActorSpawn(PacketIds::AddActor, -3001, 6001));
}

TEST(ReplayPlaybackClockTest, SpeedChangesOnlyScaleTimeAfterTheChange) {
    using std::chrono::milliseconds;
    ReplayPlaybackClock clock;
    auto const          start = ReplayPlaybackClock::TimePoint{} + milliseconds{1000};
    EXPECT_TRUE(clock.setPlaybackSpeed(2.0f, start - milliseconds{10}));
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start), 0.0f);
    clock.markTickAdvanced(start);
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{20}), 0.8f, 1e-6f);
    EXPECT_TRUE(clock.setPlaybackSpeed(0.5f, start + milliseconds{20}));
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{20}), 0.8f, 1e-6f);
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{21}), 0.81f, 1e-6f);

    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_FALSE(clock.setPlaybackSpeed(0.5f, start + milliseconds{22}));
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.5f);
    EXPECT_TRUE(clock.adjustPlaybackSpeed(1, start + milliseconds{25}));
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.0f);
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{25}), 0.85f, 1e-6f);
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{30}), 0.95f, 1e-6f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(start + milliseconds{40}), 1.0f);
}

TEST(ReplayPlaybackClockTest, ClipSpeedChangesPreservePreviewAndClientTickRemainder) {
    using std::chrono::milliseconds;
    ReplayPlaybackClock clock;
    auto const          start = ReplayPlaybackClock::TimePoint{} + milliseconds{1000};
    EXPECT_TRUE(clock.setPlaybackSpeed(0.5f, start));
    clock.markTickAdvanced(start);
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    clock.setClipSpeedScale(4.0f, start + milliseconds{20});
    EXPECT_FLOAT_EQ(clock.accumulator(), 0.5f);
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{20}), 0.2f, 1e-6f);
    clock.setClipSpeedScale(4.0f, start + milliseconds{25});
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{30}), 0.6f, 1e-6f);
    clock.setClipSpeedScale(1.0f, start + milliseconds{30});
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{40}), 0.7f, 1e-6f);
    EXPECT_EQ(clock.accumulateClientTick(), 1);
    clock.markTickAdvanced(start + milliseconds{50});
    EXPECT_NEAR(clock.previewPartialTick(start + milliseconds{60}), 0.1f, 1e-6f);
}

TEST(ReplayPlaybackClockTest, FrozenPreviewResumesAtTheNewEffectiveSpeed) {
    using std::chrono::milliseconds;
    ReplayPlaybackClock clock;
    auto const          start = ReplayPlaybackClock::TimePoint{} + milliseconds{1000};
    clock.markTickAdvanced(start);
    clock.pause(start + milliseconds{15});
    EXPECT_TRUE(clock.adjustPlaybackSpeed(1, start + milliseconds{100}));
    clock.setClipSpeedScale(0.25f, start + milliseconds{200});
    auto const resumed = start + milliseconds{1000};
    EXPECT_NEAR(clock.previewPartialTick(resumed), 0.3f, 1e-6f);
    clock.resume(resumed);
    EXPECT_NEAR(clock.previewPartialTick(resumed), 0.3f, 1e-6f);
    EXPECT_NEAR(clock.previewPartialTick(resumed + milliseconds{10}), 0.4f, 1e-6f);

    clock.freezePartial(0.0f);
    EXPECT_TRUE(clock.setPlaybackSpeed(0.05f, resumed + milliseconds{20}));
    EXPECT_EQ(clock.accumulateClientTick(), 0);
    EXPECT_TRUE(clock.adjustPlaybackSpeed(-1, resumed + milliseconds{30}));
    EXPECT_NEAR(clock.accumulator(), 0.0125f, 1e-6f);
    EXPECT_FLOAT_EQ(clock.previewPartialTick(resumed + milliseconds{1000}), 0.0f);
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

TEST(ReplayTypesTest, ClampReplaySimTimeScaleHandlesNonFiniteAndRangeBounds) {
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();
    constexpr float kInf = std::numeric_limits<float>::infinity();

    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(kNaN), 1.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(kInf), 1.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(-kInf), 1.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(0.0f), kMinPlaybackSpeed);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(-1.0f), kMinPlaybackSpeed);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(0.01f), kMinPlaybackSpeed);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(0.05f), 0.05f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(1.0f), 1.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(8.0f), 8.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(10.0f), 10.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(20.0f), 20.0f);
    EXPECT_FLOAT_EQ(clampReplaySimTimeScale(32.0f), kMaxPlaybackSpeed);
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

TEST(ReplayCameraControllerTest, FreeCameraRollSanitizesWrapsCapturesAndResets) {
    float const nan = std::numeric_limits<float>::quiet_NaN();
    float const inf = std::numeric_limits<float>::infinity();
    EXPECT_FLOAT_EQ(core::camera::sanitizeCameraRoll(190.0f), -170.0f);
    EXPECT_FLOAT_EQ(core::camera::sanitizeCameraRoll(-190.0f), 170.0f);
    EXPECT_FLOAT_EQ(core::camera::sanitizeCameraRoll(nan, 15.0f), 15.0f);
    EXPECT_FLOAT_EQ(core::camera::sanitizeCameraRoll(inf, 190.0f), -170.0f);
    EXPECT_FLOAT_EQ(core::camera::sanitizeCameraRoll(nan, nan), 0.0f);
    EXPECT_FALSE(std::signbit(core::camera::sanitizeCameraRoll(-0.0f)));

    ReplayCameraController cam;
    cam.seedFreeCamera(10.0f, 75.0f, -5.0f, 0.0f, 0.0f, 70.0f);
    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 150.0f);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 150.0f);
    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 40.0f);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, -170.0f);
    cam.adjustFreeCamera(1.0f, 0.0f, 0.0f, 12.0f, -4.0f);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, -170.0f);

    EXPECT_FLOAT_EQ(cam.captureClientCamera(std::nullopt, {}).roll, -170.0f);
    cam.setFullscreenNativeControl(true, true);
    LivePose const live{10.0f, 75.0f, -5.0f, 12.0f, -4.0f, 70.0f, true};
    EXPECT_FLOAT_EQ(cam.captureClientCamera(std::nullopt, live).roll, -170.0f);
    EXPECT_FLOAT_EQ(cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, live).roll, -170.0f);

    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 25.0f, true);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 0.0f);
    EXPECT_FALSE(std::signbit(cam.freeCamera().roll));

    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 30.0f);
    ASSERT_FLOAT_EQ(cam.freeCamera().roll, 30.0f);
    cam.reset();
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 0.0f);

    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 22.0f);
    cam.setFollowThirdPerson(true);
    cam.setFollowRecordedPlayer(true);
    cam.setFollowThirdPerson(false);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 0.0f);
    EXPECT_FLOAT_EQ(cam.captureClientCamera(std::nullopt, {}).roll, 0.0f);
}

TEST(ReplayCameraControllerTest, FullscreenNativeControlHoldsRollOverrideUntilReset) {
    ReplayCameraController cam;
    cam.seedFreeCamera(10.0f, 75.0f, -5.0f, 30.0f, -10.0f, 70.0f);
    cam.setFullscreenNativeControl(true, true);

    LivePose const matchingLive{10.0f, 75.0f, -5.0f, 30.0f, -10.0f, 70.0f, true};
    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 20.0f, false);

    // Must keep the roll override active even after the native pose matches (x, y, z, yaw, pitch).
    for (int i = 0; i < 10; ++i) {
        auto const out = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, matchingLive);
        EXPECT_TRUE(out.applyOverride);
        EXPECT_FALSE(out.clearOverride);
        EXPECT_FLOAT_EQ(out.roll, 20.0f);
        EXPECT_FLOAT_EQ(cam.captureClientCamera(std::nullopt, matchingLive).roll, 20.0f);
    }

    // Native movement still updates x/y/z/yaw/pitch while holding the tilt.
    LivePose const movedLive{12.0f, 76.0f, -3.0f, 45.0f, -5.0f, 70.0f, true};
    auto const     movedOut = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedLive);
    EXPECT_TRUE(movedOut.applyOverride);
    EXPECT_FALSE(movedOut.clearOverride);
    EXPECT_FLOAT_EQ(movedOut.x, 12.0f);
    EXPECT_FLOAT_EQ(movedOut.yaw, 45.0f);
    EXPECT_FLOAT_EQ(movedOut.roll, 20.0f);

    // Resetting roll pushes the zeroed pose and then clears the override back to native control.
    cam.adjustFreeCamera(0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, true);
    auto const resetPush = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedLive);
    EXPECT_TRUE(resetPush.applyOverride);
    EXPECT_FALSE(resetPush.clearOverride);
    EXPECT_FLOAT_EQ(resetPush.roll, 0.0f);

    auto const resetClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, movedLive);
    EXPECT_FALSE(resetClear.applyOverride);
    EXPECT_TRUE(resetClear.clearOverride);
    EXPECT_FLOAT_EQ(resetClear.roll, 0.0f);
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

TEST(ReplayCameraControllerTest, FollowThirdPersonWithoutAnchorNeverEmitsFreePose) {
    // Before any pose has been applied, missing follow anchor leaves applyOverride false.
    ReplayCameraController waitingCam;
    waitingCam.setFollowRecordedPlayer(true);
    waitingCam.setFollowThirdPerson(true);
    auto const waiting = waitingCam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, {});
    EXPECT_FALSE(waiting.applyOverride);
    EXPECT_FALSE(waiting.clearOverride);
    EXPECT_TRUE(waiting.setThirdPerson);
    EXPECT_TRUE(waiting.thirdPersonValue);
    EXPECT_FALSE(waitingCam.hasActiveOverride());

    // After a valid follow anchor has been applied, missing anchors hold mLastAppliedPose rather than mFreePose.
    ReplayCameraController cam;
    cam.seedFreeCamera(100.0f, 80.0f, -50.0f, 123.0f, -15.0f, 62.0f);
    cam.setFollowRecordedPlayer(true);
    cam.setFollowThirdPerson(true);
    keyframe::CameraRenderState const anchor{10.0f, 72.0f, 5.0f, 30.0f, 8.0f, 0.0f, 81.0f};
    auto const                        active = cam.evaluateFrame(true, false, std::nullopt, anchor, {}, {});
    ASSERT_TRUE(active.applyOverride);
    EXPECT_NE(active.x, 100.0f);
    EXPECT_NE(active.y, 80.0f);
    EXPECT_NE(active.z, -50.0f);

    auto const held = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, {});
    EXPECT_TRUE(held.applyOverride);
    EXPECT_FALSE(held.clearOverride);
    EXPECT_FALSE(held.setThirdPerson);
    EXPECT_NE(held.x, 100.0f);
    EXPECT_NE(held.y, 80.0f);
    EXPECT_NE(held.z, -50.0f);
    EXPECT_FLOAT_EQ(held.x, active.x);
    EXPECT_FLOAT_EQ(held.y, active.y);
    EXPECT_FLOAT_EQ(held.z, active.z);
    EXPECT_FLOAT_EQ(held.yaw, active.yaw);
    EXPECT_FLOAT_EQ(held.pitch, active.pitch);
    EXPECT_FLOAT_EQ(held.roll, active.roll);
    EXPECT_FLOAT_EQ(held.fov, active.fov);
}

TEST(ReplayCameraControllerTest, SwitchesOverrideBetweenEditorAndFullscreenNative) {
    ReplayCameraController          cam;
    LivePose const live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};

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
    LivePose const live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};
    auto const                      timeline = makeConstantPreviewTimeline();
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplaySampleTime const sampleTick{20, 1};
    cam.setFullscreenNativeControl(false, false);
    auto const outTimelineDocked = cam.evaluateFrame(true, false, sampleTick, std::nullopt, {}, live);
    EXPECT_TRUE(outTimelineDocked.applyOverride);
    EXPECT_FALSE(outTimelineDocked.clearOverride);
    EXPECT_NEAR(outTimelineDocked.x, 100.0f, 0.01f);
    EXPECT_TRUE(playback::keyframe::wasPreviewCameraApplied());

    LivePose const flownLive{25.5f, 82.0f, -14.25f, 64.0f, -8.5f, 70.0f, true, true, true};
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

    LivePose const liveFlown{31.0f, 84.0f, -9.0f, 72.0f, -4.0f, 70.0f, true};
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

struct PreviewCameraFrames {
    ReplayCameraController cam;
    ReplayCameraController::FrameInput input{.isPaused = true};
    LivePose live{100.0f, 90.0f, -40.0f, 125.0f, -15.0f, 55.0f, true, true, true};
    ReplayCameraController::PreSampledPreview preview{};
    std::shared_ptr<keyframe::CameraTimelineEvaluator> timeline = makeConstantPreviewTimeline();

    PreviewCameraFrames() { cam.setFullscreenNativeControl(true, false); }
    ~PreviewCameraFrames() {
        keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
        keyframe::setPreviewCameraApplied(false);
    }

    void publish() { keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline); }

    auto frame() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, {}, live, preview, {}, {}, input);
    }
};

TEST(ReplayCameraControllerTest, PausedInsertKeyframeAtCurrentViewKeepsNativeFreeControl) {
    PreviewCameraFrames f;
    EXPECT_FALSE(f.frame().applyOverride);
    f.publish();
    EXPECT_FALSE(f.frame().applyOverride);
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    for (int i = 0; i < 10; ++i) {
        f.live.x += 2.0f;
        f.live.yaw += 5.0f;
        auto const out = f.frame();
        EXPECT_FALSE(out.applyOverride);
        EXPECT_FALSE(out.clearOverride);
        EXPECT_FLOAT_EQ(f.cam.freeCamera().x, f.live.x);
    }
    f.live.pitch += 3.0f;
    auto const captured = f.cam.captureClientCamera(std::nullopt, f.live);
    EXPECT_FLOAT_EQ(captured.pitch, f.live.pitch);
    EXPECT_FLOAT_EQ(captured.yaw, f.live.yaw);
    f.preview = {true, captured.toRenderState()};
    EXPECT_FALSE(f.frame().applyOverride);
    f.live.z += 8.0f;
    EXPECT_FALSE(f.frame().applyOverride);
}

TEST(ReplayCameraControllerTest, PausedScrubOrSeekParksOnceThenReleasesControl) {
    PreviewCameraFrames f;
    f.publish();
    EXPECT_FALSE(f.frame().applyOverride);
    auto target = f.cam.captureClientCamera(std::nullopt, f.live).toRenderState();
    target.x += 20.0f;
    target.yaw += 15.0f;
    f.preview = {true, target};
    auto const park = f.frame();
    EXPECT_TRUE(park.applyOverride);
    EXPECT_FLOAT_EQ(park.x, target.x);
    EXPECT_FLOAT_EQ(park.yaw, target.yaw);
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    f.live.x   = target.x;
    f.live.yaw = target.yaw;
    auto const arrived = f.frame();
    EXPECT_TRUE(arrived.clearOverride);
    EXPECT_FALSE(arrived.applyOverride);
    f.live.x += 5.0f;
    EXPECT_FALSE(f.frame().applyOverride);
    ++f.input.seekFinishCount;
    for (int i = 0; i < 10; ++i) {
        auto const waiting = f.frame();
        EXPECT_TRUE(waiting.applyOverride);
        EXPECT_FALSE(waiting.clearOverride);
        EXPECT_FLOAT_EQ(waiting.x, target.x);
        EXPECT_FLOAT_EQ(f.cam.freeCamera().x, target.x);
    }
    f.live.x = target.x;
    EXPECT_TRUE(f.frame().clearOverride);
    f.live.x += 5.0f;
    EXPECT_FALSE(f.frame().applyOverride);
    f.cam.setFullscreenNativeControl(true, true);
    EXPECT_FALSE(f.frame().applyOverride);
    f.cam.setFullscreenNativeControl(true, false);
    EXPECT_TRUE(f.frame().applyOverride);
    f.preview.state.reset();
    EXPECT_TRUE(f.frame().clearOverride);
}

TEST(ReplayCameraControllerTest, PreviewParkTimesOutOnlyAfterPendingMoveEndsWithoutPoseData) {
    PreviewCameraFrames f;
    f.publish();
    f.live = {};
    f.input.observerSyncPending = true;
    for (int i = 0; i < 10; ++i) EXPECT_TRUE(f.frame().applyOverride);
    f.input.observerSyncPending = false;
    EXPECT_TRUE(f.frame().clearOverride);
    EXPECT_FALSE(f.frame().clearOverride);
}

TEST(ReplayCameraControllerTest, FailedClearRetriesUntilAcknowledged) {
    PreviewCameraFrames f;
    f.cam.setFullscreenNativeControl(false);
    EXPECT_TRUE(f.frame().applyOverride);
    f.cam.setFullscreenNativeControl(true);
    EXPECT_TRUE(f.frame().clearOverride);
    f.cam.notifyOverrideClearFailed();
    EXPECT_TRUE(f.frame().clearOverride);
    f.cam.confirmOverrideCleared();
    EXPECT_FALSE(f.frame().clearOverride);
}

TEST(ReplayCameraControllerTest, PlayingPreviewAppliesContinuouslyAndPausingReleasesControl) {
    PreviewCameraFrames f;
    f.publish();
    f.input.isPaused = false;
    for (int i = 0; i < 8; ++i) EXPECT_TRUE(f.frame().applyOverride);
    EXPECT_TRUE(keyframe::wasPreviewCameraApplied());
    f.input.isPaused = true;
    // The rendered camera echoes the preview before the player reaches it.
    f.live.hasPosition = f.live.hasRotation = false;
    auto const park = f.frame();
    EXPECT_TRUE(park.applyOverride);
    EXPECT_FLOAT_EQ(park.x, f.live.x);
    EXPECT_TRUE(f.frame().applyOverride);
    f.live.hasPosition = f.live.hasRotation = true;
    auto const released = f.frame();
    EXPECT_TRUE(released.clearOverride);
    EXPECT_FALSE(released.applyOverride);
    f.live.x += 10.0f;
    EXPECT_FALSE(f.frame().applyOverride);
    f.input.isPaused = false;
    EXPECT_TRUE(f.frame().applyOverride);
    f.cam.parkPlayingPreviewOnPause();
    f.input.isPaused = true;
    auto const handoff = f.frame();
    EXPECT_TRUE(handoff.applyOverride);
    EXPECT_FLOAT_EQ(handoff.x, 100.0f);
    f.live.x = handoff.x;
    EXPECT_TRUE(f.frame().clearOverride);
    f.live.yaw += 30.0f;
    EXPECT_FALSE(f.frame().applyOverride);
}

TEST(ReplayCameraControllerTest, PreviewParkIgnoresPreArrivalPositionalJitterAndPosFirstStaleRotation) {
    PreviewCameraFrames f;
    f.publish();
    auto target = f.cam.captureClientCamera(std::nullopt, f.live).toRenderState();
    target.x += 20.0f;
    target.yaw += 15.0f;
    f.preview = {true, target};
    ASSERT_TRUE(f.frame().applyOverride);

    f.live.x += 0.08f;
    auto const jitter = f.frame();
    EXPECT_TRUE(jitter.applyOverride);
    EXPECT_FALSE(jitter.clearOverride);

    f.live.x = target.x;
    auto const positionOnly = f.frame();
    EXPECT_TRUE(positionOnly.applyOverride);
    EXPECT_FALSE(positionOnly.clearOverride);

    f.live.yaw = target.yaw;
    auto const arrived = f.frame();
    EXPECT_TRUE(arrived.clearOverride);
    EXPECT_FALSE(arrived.applyOverride);
}

TEST(ReplayCameraControllerTest, PreviewParkHoldsWhileRotationConvergesTowardTarget) {
    // After reaching 10 degrees, either arrive at the target or turn back toward the starting yaw.
    for (float const finalYaw : {15.0f, 5.0f}) {
        PreviewCameraFrames f;
        f.publish();
        f.live.yaw = 0.0f;
        auto target = f.cam.captureClientCamera(std::nullopt, f.live).toRenderState();
        target.yaw = 15.0f;
        f.preview  = {true, target};
        for (float const yaw : {0.0f, 5.0f, 10.0f}) {
            f.live.yaw = yaw;
            auto const waiting = f.frame();
            EXPECT_TRUE(waiting.applyOverride);
            EXPECT_FALSE(waiting.clearOverride);
            EXPECT_FLOAT_EQ(waiting.yaw, target.yaw);
        }
        f.live.yaw = finalYaw;
        auto const released = f.frame();
        EXPECT_TRUE(released.clearOverride);
        EXPECT_FALSE(released.applyOverride);
        EXPECT_FLOAT_EQ(f.cam.freeCamera().yaw, finalYaw);
    }
}

TEST(ReplayCameraControllerTest, PreviewParkReleasesOnlyForFinitePitchTurnWhileYawConverges) {
    for (float const pitch : {3.0f, std::numeric_limits<float>::infinity()}) {
        PreviewCameraFrames f;
        f.publish();
        f.live.yaw   = 0.0f;
        f.live.pitch = 0.0f;
        auto target = f.cam.captureClientCamera(std::nullopt, f.live).toRenderState();
        target.yaw = 15.0f;
        f.preview  = {true, target};
        ASSERT_TRUE(f.frame().applyOverride);

        f.live.yaw   = 5.0f;
        f.live.pitch = pitch;
        auto const result = f.frame();
        EXPECT_EQ(result.clearOverride, std::isfinite(pitch));
        EXPECT_EQ(result.applyOverride, !std::isfinite(pitch));
    }
}

TEST(ReplayCameraControllerTest, PreviewParkWaitsForSamePositionYawChangeAfterSyncPushesEnd) {
    PreviewCameraFrames f;
    f.publish();
    auto target = f.cam.captureClientCamera(std::nullopt, f.live).toRenderState();
    target.yaw += 15.0f;
    f.preview = {true, target};
    for (int i = 0; i < 10; ++i) {
        auto const waiting = f.frame();
        EXPECT_TRUE(waiting.applyOverride);
        EXPECT_FALSE(waiting.clearOverride);
        EXPECT_FLOAT_EQ(waiting.yaw, target.yaw);
    }
    f.live.yaw = target.yaw;
    auto const arrived = f.frame();
    EXPECT_TRUE(arrived.clearOverride);
    EXPECT_FALSE(arrived.applyOverride);
}

TEST(ReplayCameraControllerTest, PreviewParkWaitsForPositionWhenRotationArrivesFirst) {
    PreviewCameraFrames f;
    f.publish();
    f.live.x += 20.0f;
    f.live.yaw += 15.0f;
    auto const target = f.frame();
    ASSERT_TRUE(target.applyOverride);
    f.live.yaw = target.yaw;
    auto const waiting = f.frame();
    EXPECT_TRUE(waiting.applyOverride);
    EXPECT_FALSE(waiting.clearOverride);
    f.live.x = target.x;
    EXPECT_TRUE(f.frame().clearOverride);
}

TEST(ReplayCameraControllerTest, PreviewParkReleasesWhenUserWalksAwayWhileWaitingForRotation) {
    PreviewCameraFrames f;
    f.publish();
    f.live.yaw += 15.0f;
    ASSERT_TRUE(f.frame().applyOverride);
    f.live.x += 1.0f;
    auto const released = f.frame();
    EXPECT_TRUE(released.clearOverride);
    EXPECT_FALSE(released.applyOverride);
    EXPECT_FLOAT_EQ(f.cam.freeCamera().x, f.live.x);
}

TEST(ReplayCameraControllerTest, PreviewParkReleasesWhenUserTurnsDuringTakeover) {
    PreviewCameraFrames f;
    f.publish();
    f.input.isPaused  = false;
    auto const target = f.frame();
    ASSERT_TRUE(target.applyOverride);
    f.cam.parkPlayingPreviewOnPause();
    f.input.isPaused = true;
    f.live.x         = target.x;
    f.live.y         = target.y;
    f.live.z         = target.z;
    f.live.yaw       = target.yaw + 8.0f;
    auto const park  = f.frame();
    EXPECT_TRUE(park.applyOverride);
    EXPECT_FALSE(park.clearOverride);

    f.live.yaw          = target.yaw + 18.0f;
    auto const released = f.frame();
    EXPECT_TRUE(released.clearOverride);
    EXPECT_TRUE(released.preserveLiveUserInput);
    EXPECT_FALSE(released.applyOverride);
    EXPECT_FLOAT_EQ(f.cam.freeCamera().yaw, f.live.yaw);
    f.live.yaw += 5.0f;
    auto const next = f.frame();
    EXPECT_FALSE(next.applyOverride);
    EXPECT_FALSE(next.clearOverride);
    EXPECT_FLOAT_EQ(f.cam.freeCamera().yaw, f.live.yaw);
}

TEST(ReplayCameraControllerTest, PreviewParkNeverDeadlocksForeverOnUnreachablePose) {
    PreviewCameraFrames f;
    f.publish();
    f.live.x += 20.0f;
    for (int i = 0; i < 30; ++i) {
        auto const waiting = f.frame();
        EXPECT_TRUE(waiting.applyOverride);
        EXPECT_FALSE(waiting.clearOverride);
    }
    auto const released = f.frame();
    EXPECT_TRUE(released.clearOverride);
    EXPECT_FALSE(released.applyOverride);
    EXPECT_FLOAT_EQ(f.cam.freeCamera().x, f.live.x);
    auto const next = f.frame();
    EXPECT_FALSE(next.applyOverride);
    EXPECT_FALSE(next.clearOverride);
}

namespace {

[[nodiscard]] std::shared_ptr<playback::keyframe::CameraTimelineEvaluator>
makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode mode) {
    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_person";
    cameraTrack.name = "Person Camera";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 200;
    cameraTrack.clips.push_back(clip);
    playback::state::editing::model::CameraKeyframe kf;
    kf.mode = mode;
    cameraTrack.keysByTick.emplace(0, kf);
    project.cameras.push_back(std::move(cameraTrack));
    return std::make_shared<playback::keyframe::CameraTimelineEvaluator>(project, std::string("cam_person"));
}

} // namespace

TEST(ReplayCameraControllerTest, FirstPersonPauseSeekExitAndResume) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 0.0f, 70.0f};
    auto const sampleEye = [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> {
        return eye;
    };
    LivePose live{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};

    auto eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    auto const play = eval();
    EXPECT_TRUE(play.applyOverride);
    EXPECT_FALSE(play.clearOverride);
    EXPECT_TRUE(play.setThirdPerson);
    EXPECT_FALSE(play.thirdPersonValue);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(play.x, 10.0f);

    // Pause keeps 1P active.
    in.isPaused = true;
    auto const paused = eval();
    EXPECT_TRUE(paused.applyOverride);
    EXPECT_FALSE(paused.clearOverride);
    EXPECT_FALSE(paused.setThirdPerson);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(paused.x, 10.0f);

    // Seek while paused and still in 1P stays in 1P at the seeked frame.
    eye = {50.0f, 72.0f, -10.0f, 90.0f, -4.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedIn1P = eval();
    EXPECT_TRUE(seekedIn1P.applyOverride);
    EXPECT_FALSE(seekedIn1P.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(seekedIn1P.x, 50.0f);
    EXPECT_FLOAT_EQ(seekedIn1P.yaw, 90.0f);

    // Observer arrives at seeked eye: stays in 1P.
    live = {50.0f, 72.0f, -10.0f, 90.0f, -4.0f, 70.0f, true, true, true};
    auto const arrived = eval();
    EXPECT_TRUE(arrived.applyOverride);
    EXPECT_FALSE(arrived.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // User walks away to free-cam while paused: releases override.
    live.x = 58.0f;
    auto const exited = eval();
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(exited.applyOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().x, 58.0f);

    // Seeking while paused after exiting stays in free-cam.
    eye = {120.0f, 80.0f, 40.0f, 180.0f, 0.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedFree = eval();
    EXPECT_FALSE(seekedFree.applyOverride);
    EXPECT_FALSE(seekedFree.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().x, 58.0f);

    // Resuming playback re-applies 1P at the current shot.
    in.isPaused = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FALSE(resumed.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(resumed.x, 120.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, ThirdPersonPauseSeekExitAndResume) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::ThirdPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const sampleEye = [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> {
        return eye;
    };
    LivePose live{0.0f, 70.0f, 0.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};

    auto eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    auto const play = eval();
    EXPECT_TRUE(play.applyOverride);
    EXPECT_FALSE(play.clearOverride);
    EXPECT_TRUE(play.setThirdPerson);
    EXPECT_TRUE(play.thirdPersonValue);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Pause keeps 3P active and at the pulled-back pose.
    in.isPaused = true;
    auto const paused = eval();
    EXPECT_TRUE(paused.applyOverride);
    EXPECT_FALSE(paused.clearOverride);
    EXPECT_FALSE(paused.setThirdPerson);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(paused.x, play.x);
    EXPECT_FLOAT_EQ(paused.z, play.z);

    // Seek while paused and still in 3P stays in 3P at the seeked frame.
    eye = {60.0f, 74.0f, 30.0f, 45.0f, 10.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedIn3P = eval();
    EXPECT_TRUE(seekedIn3P.applyOverride);
    EXPECT_FALSE(seekedIn3P.clearOverride);
    EXPECT_FALSE(seekedIn3P.setThirdPerson);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_NE(seekedIn3P.x, paused.x);

    // User turns away during park to exit 3P into free-cam while paused.
    live = {seekedIn3P.x, seekedIn3P.y, seekedIn3P.z, seekedIn3P.yaw + 20.0f, seekedIn3P.pitch, 70.0f, true, true, true};
    auto const waitTurn = eval();
    EXPECT_TRUE(waitTurn.applyOverride);
    EXPECT_FALSE(waitTurn.clearOverride);

    live.yaw += 25.0f;
    auto const exited = eval();
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(exited.applyOverride);
    EXPECT_TRUE(exited.setThirdPerson);
    EXPECT_FALSE(exited.thirdPersonValue);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().yaw, live.yaw);

    // Seeking while paused after exiting keeps free-cam and third-person off.
    eye = {150.0f, 80.0f, -50.0f, 120.0f, -5.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedFree = eval();
    EXPECT_FALSE(seekedFree.applyOverride);
    EXPECT_FALSE(seekedFree.clearOverride);
    EXPECT_FALSE(seekedFree.setThirdPerson);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().yaw, live.yaw);

    // Resuming playback re-applies 3P.
    in.isPaused = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FALSE(resumed.clearOverride);
    EXPECT_TRUE(resumed.setThirdPerson);
    EXPECT_TRUE(resumed.thirdPersonValue);
    EXPECT_TRUE(cam.timelinePreviewActive());

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, PausedSeekOrSelectDoesNotEnterFirstPerson) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);

    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 0.0f, 70.0f};
    auto const sampleEye = [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> {
        return eye;
    };
    LivePose                           live{0.0f, 72.0f, 0.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = true};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    // Start paused in free-cam, then add/select a 1P shot: must stay in free-cam.
    EXPECT_FALSE(eval().applyOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    auto const selected = eval();
    EXPECT_FALSE(selected.applyOverride);
    EXPECT_FALSE(selected.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Seeking while paused in free-cam onto a 1P shot must stay in free-cam.
    eye = {40.0f, 74.0f, -15.0f, 90.0f, 0.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedFree = eval();
    EXPECT_FALSE(seekedFree.applyOverride);
    EXPECT_FALSE(seekedFree.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Clicking Play enters 1P immediately.
    in.isPaused = false;
    auto const played = eval();
    EXPECT_TRUE(played.applyOverride);
    EXPECT_FALSE(played.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(played.x, 40.0f);

    // Pausing while already in 1P stays in 1P, and seeking onto another 1P shot stays in 1P.
    in.isPaused = true;
    auto const pausedIn1P = eval();
    EXPECT_TRUE(pausedIn1P.applyOverride);
    EXPECT_FALSE(pausedIn1P.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(pausedIn1P.x, 40.0f);

    eye = {75.0f, 78.0f, 25.0f, 180.0f, -5.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedIn1P = eval();
    EXPECT_TRUE(seekedIn1P.applyOverride);
    EXPECT_FALSE(seekedIn1P.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(seekedIn1P.x, 75.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, PausedLeavingFirstPersonHoldsUntilPlay) {
    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 0.0f, 70.0f};
    auto const sampleEye = [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> {
        return eye;
    };

    // Removing the 1P timeline while paused holds 1P until Play returns to free-cam.
    {
        ReplayCameraController cam;
        cam.setFullscreenNativeControl(true, false);
        auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
        playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

        LivePose                           live{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 70.0f, true, true, true};
        ReplayCameraController::FrameInput in{.isPaused = false};
        auto                               eval = [&](ReplayCameraController::PreSampledPreview pre = {}) {
            return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, pre, {}, {}, in);
        };

        ASSERT_TRUE(eval().applyOverride);
        ASSERT_TRUE(cam.timelinePreviewActive());

        in.isPaused = true;
        ASSERT_TRUE(eval().applyOverride);
        ASSERT_TRUE(cam.timelinePreviewActive());

        playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
        auto const held = eval();
        EXPECT_TRUE(held.applyOverride);
        EXPECT_FALSE(held.clearOverride);
        EXPECT_TRUE(cam.timelinePreviewActive());
        EXPECT_FLOAT_EQ(held.x, 10.0f);

        in.isPaused = false;
        auto const played = eval();
        EXPECT_TRUE(played.clearOverride);
        EXPECT_FALSE(played.applyOverride);
        EXPECT_FALSE(cam.timelinePreviewActive());
    }

    // Switching from 1P to Interpolated while paused holds 1P until Play switches over.
    {
        ReplayCameraController cam;
        cam.setFullscreenNativeControl(true, false);
        auto const firstPersonTimeline =
            makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
        playback::state::editing::model::EditorStateExt interpProject;
        interpProject.totalTicks = 200;
        playback::state::editing::model::CameraEntity interpTrack;
        interpTrack.id   = "cam_interp";
        interpTrack.name = "Interpolated Camera";
        playback::state::editing::model::Clip interpClip;
        interpClip.id      = "clip_1";
        interpClip.inTick  = 0;
        interpClip.outTick = 200;
        interpTrack.clips.push_back(interpClip);
        playback::state::editing::model::CameraKeyframe interpKf;
        interpKf.mode     = playback::state::editing::model::CameraKeyframeMode::Interpolated;
        interpKf.position = {80.0f, 75.0f, -30.0f};
        interpKf.yaw      = 120.0f;
        interpKf.pitch    = -10.0f;
        interpKf.fov      = 60.0f;
        interpTrack.keysByTick.emplace(0, interpKf);
        interpTrack.keysByTick.emplace(100, interpKf);
        interpProject.cameras.push_back(std::move(interpTrack));
        auto const interpTimeline =
            std::make_shared<playback::keyframe::CameraTimelineEvaluator>(interpProject, std::string("cam_interp"));
        playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, firstPersonTimeline);

        LivePose                           live{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 70.0f, true, true, true};
        ReplayCameraController::FrameInput in{.isPaused = false};
        auto                               eval = [&](ReplayCameraController::PreSampledPreview pre = {}) {
            return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, pre, {}, {}, in);
        };

        ASSERT_TRUE(eval().applyOverride);
        in.isPaused = true;
        ASSERT_TRUE(eval().applyOverride);

        playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, interpTimeline);
        keyframe::CameraRenderState interpPose{80.0f, 75.0f, -30.0f, 120.0f, -10.0f, 0.0f, 60.0f};
        auto const held = eval({.sampled = true, .state = interpPose});
        EXPECT_TRUE(held.applyOverride);
        EXPECT_FALSE(held.clearOverride);
        EXPECT_TRUE(cam.timelinePreviewActive());
        EXPECT_FLOAT_EQ(held.x, 10.0f);

        in.isPaused = false;
        auto const played = eval({.sampled = true, .state = interpPose});
        EXPECT_TRUE(played.applyOverride);
        EXPECT_FALSE(played.clearOverride);
        EXPECT_TRUE(cam.timelinePreviewActive());
        EXPECT_FLOAT_EQ(played.x, 80.0f);

        playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, interpTimeline);
        playback::keyframe::setPreviewCameraApplied(false);
    }

    // Actively walking away while held in 1P with the timeline removed still exits immediately to free-cam.
    {
        ReplayCameraController cam;
        cam.setFullscreenNativeControl(true, false);
        auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
        playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

        LivePose                           live{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 70.0f, true, true, true};
        ReplayCameraController::FrameInput in{.isPaused = false};
        auto                               eval = [&]() {
            return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
        };

        ASSERT_TRUE(eval().applyOverride);
        in.isPaused = true;
        ASSERT_TRUE(eval().applyOverride);

        playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
        auto const arrived = eval();
        ASSERT_TRUE(arrived.applyOverride);
        ASSERT_TRUE(cam.timelinePreviewActive());

        live.x = 18.0f;
        auto const exited = eval();
        EXPECT_TRUE(exited.clearOverride);
        EXPECT_TRUE(exited.preserveLiveUserInput);
        EXPECT_FALSE(exited.applyOverride);
        EXPECT_FALSE(cam.timelinePreviewActive());
        EXPECT_FLOAT_EQ(cam.freeCamera().x, 18.0f);
        playback::keyframe::setPreviewCameraApplied(false);
    }
}

TEST(ReplayCameraControllerTest, CustomThirdPersonPauseExitSeekAndResume) {
    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };

    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_custom_tp";
    cameraTrack.name = "Custom Third Person";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 200;
    cameraTrack.clips.push_back(clip);
    playback::state::editing::model::CameraKeyframe kf;
    kf.mode                     = playback::state::editing::model::CameraKeyframeMode::ThirdPerson;
    kf.thirdPersonCustom        = true;
    kf.thirdPersonDistance      = 6.0f;
    kf.thirdPersonYaw           = 0.0f;
    kf.thirdPersonPitch         = 10.0f;
    kf.thirdPersonFov           = 70.0f;
    kf.thirdPersonCollideBlocks = false;
    cameraTrack.keysByTick.emplace(0, kf);
    project.cameras.push_back(std::move(cameraTrack));

    auto const timeline = std::make_shared<playback::keyframe::CameraTimelineEvaluator>(
        project,
        std::string("cam_custom_tp"),
        false,
        std::vector<int>{},
        playback::keyframe::SubjectViewSampler{},
        sampleEye
    );
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    LivePose                           live{10.0f, 70.0f, 14.0f, 0.0f, 10.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    auto const play = eval();
    EXPECT_TRUE(play.applyOverride);
    EXPECT_FALSE(play.clearOverride);
    EXPECT_TRUE(play.setThirdPerson);
    EXPECT_TRUE(play.thirdPersonValue);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Pause holds custom 3P.
    in.isPaused       = true;
    auto const paused = eval();
    EXPECT_TRUE(paused.applyOverride);
    EXPECT_FALSE(paused.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Arrive at parked pose, then exit with pure rotation.
    live              = {paused.x, paused.y, paused.z, paused.yaw, paused.pitch, 70.0f, true, true, true};
    auto const parked = eval();
    EXPECT_TRUE(parked.applyOverride);
    EXPECT_FALSE(parked.clearOverride);

    live.yaw += 18.0f;
    auto const exited = eval();
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(exited.applyOverride);
    EXPECT_TRUE(exited.setThirdPerson);
    EXPECT_FALSE(exited.thirdPersonValue);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Seeking while paused after exiting keeps free-cam and third-person off.
    eye = {90.0f, 75.0f, -30.0f, 45.0f, 0.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedFree = eval();
    EXPECT_FALSE(seekedFree.applyOverride);
    EXPECT_FALSE(seekedFree.clearOverride);
    EXPECT_FALSE(seekedFree.setThirdPerson);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Resuming playback re-enters custom 3P.
    in.isPaused        = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FALSE(resumed.clearOverride);
    EXPECT_TRUE(resumed.setThirdPerson);
    EXPECT_TRUE(resumed.thirdPersonValue);
    EXPECT_TRUE(cam.timelinePreviewActive());

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, PureRotationExitAfterParkArrival) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    keyframe::CameraRenderState eye{20.0f, 70.0f, 30.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };
    LivePose                           live{20.0f, 70.0f, 30.0f, 90.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    ASSERT_TRUE(eval().applyOverride);
    in.isPaused = true;
    ASSERT_TRUE(eval().applyOverride);

    // Yaw converging toward target during park must NOT exit early.
    live.yaw         = 45.0f;
    auto const conv1 = eval();
    EXPECT_TRUE(conv1.applyOverride);
    EXPECT_FALSE(conv1.clearOverride);
    live.yaw         = 10.0f;
    auto const conv2 = eval();
    EXPECT_TRUE(conv2.applyOverride);
    EXPECT_FALSE(conv2.clearOverride);

    // Full arrival clears mPreviewParkPending while staying in 1P.
    live.yaw           = 0.0f;
    auto const arrived = eval();
    EXPECT_TRUE(arrived.applyOverride);
    EXPECT_FALSE(arrived.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Pure head-turn (position unchanged) after arrival exits into free-cam cleanly.
    live.yaw          = 12.0f;
    auto const exited = eval();
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(exited.applyOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().yaw, 12.0f);
    EXPECT_FLOAT_EQ(cam.freeCamera().x, 20.0f);

    // Also verify pure pitch exit after immediate arrival on a paused 1P shot.
    in.isPaused = false;
    ASSERT_TRUE(eval().applyOverride);
    live = {20.0f, 70.0f, 30.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    in.isPaused = true;
    ASSERT_TRUE(eval().applyOverride);
    live.pitch             = -10.0f;
    auto const pitchExited = eval();
    EXPECT_TRUE(pitchExited.clearOverride);
    EXPECT_TRUE(pitchExited.preserveLiveUserInput);
    EXPECT_FALSE(pitchExited.applyOverride);
    EXPECT_FLOAT_EQ(cam.freeCamera().pitch, -10.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, CrossShotSeekWhilePausedReleasedStaysFree) {
    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };

    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 300;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_multi";
    cameraTrack.name = "Multi Shot";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 180;
    cameraTrack.clips.push_back(clip);

    playback::state::editing::model::CameraKeyframe kf1p;
    kf1p.mode = playback::state::editing::model::CameraKeyframeMode::FirstPerson;
    cameraTrack.keysByTick.emplace(0, kf1p);

    playback::state::editing::model::CameraKeyframe kf3p;
    kf3p.mode = playback::state::editing::model::CameraKeyframeMode::ThirdPerson;
    cameraTrack.keysByTick.emplace(40, kf3p);

    playback::state::editing::model::CameraKeyframe kfCustom3p;
    kfCustom3p.mode                     = playback::state::editing::model::CameraKeyframeMode::ThirdPerson;
    kfCustom3p.thirdPersonCustom        = true;
    kfCustom3p.thirdPersonDistance      = 6.0f;
    kfCustom3p.thirdPersonCollideBlocks = false;
    cameraTrack.keysByTick.emplace(80, kfCustom3p);

    playback::state::editing::model::CameraKeyframe kfInterp;
    kfInterp.mode     = playback::state::editing::model::CameraKeyframeMode::Interpolated;
    kfInterp.position = {200.0f, 95.0f, -80.0f};
    cameraTrack.keysByTick.emplace(120, kfInterp);
    cameraTrack.keysByTick.emplace(160, kfInterp);
    project.cameras.push_back(std::move(cameraTrack));

    auto const timeline = std::make_shared<playback::keyframe::CameraTimelineEvaluator>(
        project,
        std::string("cam_multi"),
        false,
        std::vector<int>{},
        playback::keyframe::SubjectViewSampler{},
        sampleEye
    );
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    LivePose                           live{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               evalAt = [&](int tick) {
        return cam.evaluateFrame(true, false, ReplaySampleTime{tick, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    ASSERT_TRUE(evalAt(10).applyOverride);
    in.isPaused = true;
    ASSERT_TRUE(evalAt(10).applyOverride);
    // Walk away to release 1P while paused.
    live.x            = 16.0f;
    auto const exited = evalAt(10);
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Seeking across 3P, custom 3P, Interpolated, and gap must stay in free-cam.
    for (int tick : {50, 90, 140, 220}) {
        ++in.seekFinishCount;
        auto const seekOut = evalAt(tick);
        EXPECT_FALSE(seekOut.applyOverride) << "tick=" << tick;
        EXPECT_FALSE(seekOut.clearOverride) << "tick=" << tick;
        EXPECT_FALSE(cam.timelinePreviewActive()) << "tick=" << tick;
        EXPECT_FLOAT_EQ(cam.freeCamera().x, 16.0f) << "tick=" << tick;
    }

    // Resume re-enters the active shot.
    in.isPaused        = false;
    auto const resumed = evalAt(140);
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FLOAT_EQ(resumed.x, 200.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, DeferredResumeAfterSeekClearsPausedRelease) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };
    LivePose                           live{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    ASSERT_TRUE(eval().applyOverride);
    in.isPaused = true;
    ASSERT_TRUE(eval().applyOverride);
    // Explicit follow exit while paused stays released across paused seek.
    cam.setFollowRecordedPlayer(true);
    ASSERT_TRUE(eval().applyOverride);
    cam.setFollowRecordedPlayer(false);
    auto const released = eval();
    EXPECT_FALSE(released.applyOverride);

    eye = {80.0f, 76.0f, -20.0f, 30.0f, 0.0f, 0.0f, 70.0f};
    ++in.seekFinishCount;
    auto const seekedPaused = eval();
    EXPECT_FALSE(seekedPaused.applyOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Deferred resume after seek completes clears the released state and re-enters 1P.
    in.isPaused        = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(resumed.x, 80.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, ExplicitReselectReentersPersonShotWhilePaused) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    keyframe::CameraRenderState eye{30.0f, 72.0f, 10.0f, 15.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };
    LivePose                           live{30.0f, 72.0f, 10.0f, 15.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    ASSERT_TRUE(eval().applyOverride);
    in.isPaused = true;
    ASSERT_TRUE(eval().applyOverride);

    // Exit 1P via walk-away while paused.
    live.x = 38.0f;
    ASSERT_TRUE(eval().clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Toggling preview suppression while paused must not snap back into the released shot.
    cam.setFullscreenNativeControl(true, true);
    EXPECT_FALSE(eval().applyOverride);
    cam.setFullscreenNativeControl(true, false);
    EXPECT_FALSE(eval().applyOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Explicitly re-selecting / republishing a 1P timeline while paused must not force entry into 1P.
    auto const reselected = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, reselected);
    auto const reentered = eval();
    EXPECT_FALSE(reentered.applyOverride);
    EXPECT_FALSE(reentered.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Starting playback enters the re-selected 1P camera.
    in.isPaused = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FALSE(resumed.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(resumed.x, 30.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, reselected);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, CustomThirdPersonNonZeroRollExitClearsOverride) {
    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };

    playback::state::editing::model::EditorStateExt project;
    project.totalTicks = 200;
    playback::state::editing::model::CameraEntity cameraTrack;
    cameraTrack.id   = "cam_custom_tp_roll";
    cameraTrack.name = "Custom Third Person Roll";
    playback::state::editing::model::Clip clip;
    clip.id      = "clip_1";
    clip.inTick  = 0;
    clip.outTick = 200;
    cameraTrack.clips.push_back(clip);
    playback::state::editing::model::CameraKeyframe kf;
    kf.mode                     = playback::state::editing::model::CameraKeyframeMode::ThirdPerson;
    kf.thirdPersonCustom        = true;
    kf.thirdPersonDistance      = 6.0f;
    kf.thirdPersonYaw           = 0.0f;
    kf.thirdPersonPitch         = 10.0f;
    kf.thirdPersonRoll          = 15.0f;
    kf.thirdPersonFov           = 70.0f;
    kf.thirdPersonCollideBlocks = false;
    cameraTrack.keysByTick.emplace(0, kf);
    project.cameras.push_back(std::move(cameraTrack));

    auto const timeline = std::make_shared<playback::keyframe::CameraTimelineEvaluator>(
        project,
        std::string("cam_custom_tp_roll"),
        false,
        std::vector<int>{},
        playback::keyframe::SubjectViewSampler{},
        sampleEye
    );
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    LivePose                           live{10.0f, 70.0f, 14.0f, 0.0f, 10.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{20, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    auto const play = eval();
    EXPECT_TRUE(play.applyOverride);
    EXPECT_FLOAT_EQ(play.roll, 15.0f);

    // Pause holds custom 3P with its roll.
    in.isPaused       = true;
    auto const paused = eval();
    EXPECT_TRUE(paused.applyOverride);
    EXPECT_FALSE(paused.clearOverride);
    EXPECT_FLOAT_EQ(paused.roll, 15.0f);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Arrive at parked pose, then exit via pure rotation.
    live              = {paused.x, paused.y, paused.z, paused.yaw, paused.pitch, 70.0f, true, true, true};
    auto const parked = eval();
    EXPECT_TRUE(parked.applyOverride);
    EXPECT_FALSE(parked.clearOverride);

    live.yaw += 18.0f;
    auto const exited = eval();
    EXPECT_TRUE(exited.clearOverride);
    EXPECT_TRUE(exited.preserveLiveUserInput);
    EXPECT_FALSE(exited.applyOverride);
    EXPECT_TRUE(exited.setThirdPerson);
    EXPECT_FALSE(exited.thirdPersonValue);
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 0.0f);

    // Subsequent paused frame stays in native free-cam without re-engaging roll override.
    live.yaw += 5.0f;
    auto const nextFree = eval();
    EXPECT_FALSE(nextFree.applyOverride);
    EXPECT_FALSE(nextFree.clearOverride);
    EXPECT_FLOAT_EQ(cam.freeCamera().roll, 0.0f);

    playback::keyframe::clearCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);
    playback::keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayCameraControllerTest, SyncsOneShotObserverTeleportAndCapsPushFrames) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, true);

    LivePose const staleLive{10.0f, 70.0f, 10.0f, 0.0f, 0.0f, 70.0f, true};
    cam.parkObserver({250.0f, 95.0f, -120.0f, -45.0f, 12.0f, 0.0f, 65.0f});
    auto const syncPush1 = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, staleLive);
    EXPECT_TRUE(syncPush1.applyOverride);
    EXPECT_FALSE(syncPush1.clearOverride);
    EXPECT_NEAR(syncPush1.x, 250.0f, 0.01f);
    EXPECT_NEAR(syncPush1.y, 95.0f, 0.01f);
    EXPECT_NEAR(syncPush1.yaw, -45.0f, 0.01f);

    LivePose const caughtUpLive{250.01f, 95.0f, -119.99f, -44.8f, 12.1f, 65.0f, true, true, true};
    auto const syncClear = cam.evaluateFrame(true, false, std::nullopt, std::nullopt, {}, caughtUpLive);
    EXPECT_FALSE(syncClear.applyOverride);
    EXPECT_TRUE(syncClear.clearOverride);

    LivePose const movedNativeLive{255.0f, 96.0f, -115.0f, -30.0f, 8.0f, 65.0f, true};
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

    auto const timeline = makeConstantPreviewTimeline();
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    ReplaySampleTime const                          sampleTick{20, 1};
    LivePose const                 live{1.0f, 70.0f, 2.0f, 20.0f, 5.0f, 70.0f, true};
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

TEST(ReplayCameraControllerTest, NonSpectatorReleasesOverrideAndResyncsLivePose) {
    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true);
    cam.setFollowRecordedPlayer(true);
    cam.setFollowThirdPerson(true);

    auto const timeline = makeConstantPreviewTimeline();
    playback::keyframe::publishCameraTimeline(playback::keyframe::CameraTimelineSource::Preview, timeline);

    playback::keyframe::CameraRenderState const anchor{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 0.0f, 75.0f};
    LivePose const                              oldLive{10.0f, 70.0f, 20.0f, 30.0f, 5.0f, 70.0f, true};
    auto const activeOut = cam.evaluateFrame(
        true,
        false,
        ReplaySampleTime{20, 1},
        anchor,
        {},
        oldLive,
        {},
        {},
        42,
        {.isPaused = true}
    );
    EXPECT_TRUE(activeOut.applyOverride);
    EXPECT_TRUE(cam.hasActiveOverride());
    EXPECT_TRUE(cam.isFollowingRecordedPlayer());

    // Simulate an active roll and paused preview park while following before switching out of Spectator.
    cam.parkPlayingPreviewAt({15.0f, 80.0f, 25.0f, 40.0f, -10.0f, 18.0f, 65.0f});
    playback::keyframe::setPreviewCameraApplied(true);

    LivePose const movedLive{55.0f, 64.0f, -40.0f, 125.0f, -15.0f, 72.0f, true};
    auto const yieldOut = cam.evaluateFrame(
        true,
        false,
        ReplaySampleTime{20, 1},
        anchor,
        {},
        movedLive,
        {},
        {},
        42,
        {.isPaused = true, .nonSpectator = true}
    );
    EXPECT_FALSE(yieldOut.applyOverride);
    EXPECT_TRUE(yieldOut.clearOverride);
    EXPECT_TRUE(yieldOut.preserveLiveUserInput);
    EXPECT_FALSE(cam.hasActiveOverride());
    EXPECT_FALSE(cam.isFollowingRecordedPlayer());
    EXPECT_FALSE(cam.timelinePreviewActive());
    EXPECT_FALSE(playback::keyframe::wasPreviewCameraApplied());
    auto const yieldedPose = cam.freeCamera();
    EXPECT_NEAR(yieldedPose.x, 55.0f, 1e-3f);
    EXPECT_NEAR(yieldedPose.y, 64.0f, 1e-3f);
    EXPECT_NEAR(yieldedPose.z, -40.0f, 1e-3f);
    EXPECT_NEAR(yieldedPose.yaw, 125.0f, 1e-3f);
    EXPECT_NEAR(yieldedPose.pitch, -15.0f, 1e-3f);
    EXPECT_NEAR(yieldedPose.fov, 72.0f, 1e-3f);
    EXPECT_FLOAT_EQ(yieldedPose.roll, 0.0f);

    // Returning to Spectator while paused must not snap back to the stale paused park pose.
    auto const resumedOut = cam.evaluateFrame(
        true,
        false,
        std::nullopt,
        std::nullopt,
        {},
        movedLive,
        {},
        {},
        std::nullopt,
        {.isPaused = true, .nonSpectator = false}
    );
    EXPECT_FALSE(resumedOut.applyOverride);
    EXPECT_FALSE(resumedOut.clearOverride);
    auto const resumedPose = cam.freeCamera();
    EXPECT_NEAR(resumedPose.x, 55.0f, 1e-3f);
    EXPECT_NEAR(resumedPose.y, 64.0f, 1e-3f);
    EXPECT_NEAR(resumedPose.z, -40.0f, 1e-3f);
    EXPECT_FLOAT_EQ(resumedPose.roll, 0.0f);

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
    roster.observePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(player), true);
    ASSERT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    EXPECT_FALSE(roster.resolveRuntimeId(5001).has_value());

    player.runtimeId = 5002;
    player.uniqueId  = 5002;
    player.name      = "Other";
    roster.observePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(player), false);
    EXPECT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    auto const entities = roster.toWorldEntities();
    ASSERT_FALSE(entities.empty());
    EXPECT_TRUE(entities.front().recorder);
    EXPECT_TRUE(entities.front().choice.empty());
    EXPECT_EQ(entities.front().label, "Original");
}

TEST(ReplayEntityRosterTest, StartGameDoesNotCreateDuplicatePlayerAlongsideLocalAddPlayer) {
    ReplayEntityRoster roster;
    ByteBuffer         sgBuf;
    sgBuf.writeVarInt64(12345);
    sgBuf.writeUnsignedVarInt64(987654ULL);
    sgBuf.writeVarInt(1);
    sgBuf.writeFloat(10.0f);
    sgBuf.writeFloat(64.0f);
    sgBuf.writeFloat(20.0f);
    sgBuf.writeFloat(0.0f);
    sgBuf.writeFloat(90.0f);
    roster.observePacket(PacketIds::StartGame, sgBuf.view(), false);
    EXPECT_EQ(roster.size(), 0u);
    EXPECT_FALSE(roster.isKnownPlayer(12345));

    MinimalAddPlayerSpec localPlayer{};
    localPlayer.uuid      = kSyntheticRecordedPlayerUuid;
    localPlayer.runtimeId = kRecordedPlayerRuntimeId;
    localPlayer.uniqueId  = kRecordedPlayerUniqueId;
    localPlayer.name      = "Recorder";
    roster.observePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(localPlayer), true);

    auto const entities = roster.toWorldEntities();
    ASSERT_EQ(entities.size(), 1u);
    EXPECT_TRUE(entities.front().player);
    EXPECT_TRUE(entities.front().recorder);
    EXPECT_EQ(roster.resolveRuntimeId(kRecordedPlayerUniqueId), std::optional<uint64_t>{kRecordedPlayerRuntimeId});
    EXPECT_FALSE(roster.resolveRuntimeId(12345).has_value());
    EXPECT_EQ(entities.front().label, "Recorder");
}

TEST(PacketStreamerTest, FailedAddPlayerPreservesRegisteredUuidAndRejectsNewIdentity) {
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
        auto const payload = protocol::encodeMinimalAddPlayer(player);
        streamer.enqueueTrackedPacket(PacketIds::AddPlayer, payload, false, local, false);
        streamer.pumpOnGameThread();
    };
    inject(false);
    auto const alice = formatUuidString(kAliceUuid);
    ASSERT_EQ(streamer.injectedOkCount(), 1u);
    ASSERT_EQ(streamer.resolveSubjectRawId(alice), std::optional<int64_t>{5001});
    ASSERT_EQ(streamer.roster().toWorldEntities().size(), 1u);

    fake::failNextReplayCall(gameTest.ctx, "applyPacket");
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
    fake::failNextReplayCall(gameTest.ctx, "applyPacket");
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

TEST(ReplayWorldSpecTest, WorldLaunchAdmission) {
    auto const id = createReplayWorldId();
    for (int const dimension : {-1, 0, 1, 2, 3}) {
        EXPECT_FALSE(isValidReplayLaunchTarget("", dimension));
        EXPECT_FALSE(isValidReplayLaunchTarget("MyWorld", dimension));
        EXPECT_EQ(isValidReplayLaunchTarget(id, dimension), dimension == 0 || dimension == 1 || dimension == 2);
    }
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
    auto        caps           = game::client::capabilities(ctx);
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

TEST(PacketStreamerTest, FiltersInjectablePacketIdsBySnapshotFlag) {
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::FullChunkData));
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::SubChunkPacket));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/true));
    EXPECT_TRUE(PacketStreamer::shouldInjectReplayPacket(PacketIds::MovePlayer, /*isSnapshot=*/false));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::StartGame));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::ItemRegistryPacket, /*isSnapshot=*/true));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::AvailableCommands));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::AvailableCommands, /*isSnapshot=*/true));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::UpdateSoftEnum));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::UpdateSoftEnum, /*isSnapshot=*/true));
    EXPECT_FALSE(PacketStreamer::shouldInjectReplayPacket(PacketIds::Disconnect));
}

TEST(PacketStreamerTest, StreamsSeededArchiveAndDeduplicatesSubChunkWaves) {

    testing::ScopedTempDir dir;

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
    writer.recordCreateLocalPlayer(protocol::encodeMinimalAddPlayer(localSpec));
    writer.recordPacket(PacketIds::SetTime, "set_time_1");
    writer.recordTick();
    writer.recordTick();

    std::filesystem::path const archivePath(dir.child("streamer_test.playback"));
    std::string                 err;
    ASSERT_TRUE(writer.finishAndSave(archivePath, &err)) << err;
    ASSERT_TRUE(playback::io::hasEntry(archivePath, "metadata.json"));

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver);

    ReplayArchiveDispatch dispatch;
    auto&                 streamer = driver.streamer();

    ASSERT_TRUE(dispatch.open(archivePath, "1.26.60", 944, &err)) << err;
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
    ASSERT_TRUE(protocol::parseSubChunkPacketEntries(subChunkReply, replyEntries));
    ASSERT_EQ(replyEntries.size(), 1u);
    EXPECT_TRUE((replyEntries[0].coord == SubChunkCoord{0, 0, 4, 0}));
    EXPECT_EQ(replyEntries[0].result, 1u);
    EXPECT_EQ(replyEntries[0].serializedSubChunk, std::optional<std::string>{std::string("\x09\x00\x01\x02", 4)});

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

TEST(PacketStreamerTest, DrainTracksPhaseOneAndDiscardsUnserviceableSubChunkRequests) {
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

TEST(PacketStreamerTest, SnapshotWithoutSubChunkIndexDiscardsRequestsAndSettles) {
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

TEST(PacketStreamerTest, TeleportsLegacyOriginAddPlayerAndDeliversUnparseableSubChunkOnce) {

    testing::ScopedTempDir dir;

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
    legacyWriter.recordCreateLocalPlayer(protocol::encodeMinimalAddPlayer(originSpec));
    legacyWriter.recordPacket(PacketIds::SubChunkPacket, "unparseable_legacy_subchunk");
    legacyWriter.recordTick();

    std::filesystem::path const legacyPath(dir.child("legacy_origin.playback"));
    std::string                 err;
    ASSERT_TRUE(legacyWriter.finishAndSave(legacyPath, &err));

    ReplayTestContext gameTest;
    useStreamedChunks(gameTest.ctx);
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver);

    ReplayArchiveDispatch dispatch;
    auto&                 legacyStreamer = driver.streamer();

    ASSERT_TRUE(dispatch.open(legacyPath, "1.26.60", 944, &err)) << err;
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

TEST(PacketStreamerTest, ClearPendingQueuesInvalidatesInFlightGameThreadBatch) {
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

TEST(PacketStreamerTest, BeginExternalSnapshotRemovesOnlyAcceptedEntitiesBeforeNewPackets) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    auto const player = protocol::encodeMinimalAddPlayer(MinimalAddPlayerSpec{});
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
    EXPECT_EQ(protocol::parseRemoveActorUniqueId(batch[0].payload), kRecordedPlayerUniqueId);
    EXPECT_EQ(batch[1].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch[1].payload, "new_chunk");
}

TEST(PacketStreamerTest, CancelledRemoveActorStillRequiresSnapshotCleanup) {
    ReplayTestContext gameTest;
    makeReadyReplayWorld(gameTest.ctx);
    PacketStreamer streamer(gameTest.ctx);
    streamer.beginExternalStream();
    auto const spawn = makeActorSpawn(PacketIds::AddActor, -3001, 6001);
    streamer.enqueueTrackedPacket(PacketIds::AddActor, spawn, false, false, false);
    streamer.pumpOnGameThread();
    ASSERT_EQ(streamer.injectedOkCount(), 1u);

    auto const removal = protocol::encodeRemoveActor(-3001);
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

TEST(PacketStreamerTest, FailedActorItemAndPaintingSpawnsLeaveNoPhantomCleanup) {
    for (auto packetId : {PacketIds::AddActor, PacketIds::AddItemActor, PacketIds::AddPainting}) {
        ReplayTestContext gameTest;
        makeReadyReplayWorld(gameTest.ctx);
        PacketStreamer streamer(gameTest.ctx);
        streamer.beginExternalStream();
        fake::failNextReplayCall(gameTest.ctx, "applyPacket");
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

TEST(PacketStreamerTest, AcceptedItemsAndPaintingsRetryTicketedCleanupUntilConfirmedOrCleared) {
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
        fake::failNextReplayCall(gameTest.ctx, "applyPacket");
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedFailCount(), 1u);
        snapshot();

        ASSERT_EQ(streamer.pendingNormalCount(), 1u);
        streamer.pumpOnGameThread();
        ASSERT_EQ(streamer.injectedOkCount(), 1u);
        auto const batch = fake::traceSentPackets(gameTest.ctx);
        ASSERT_EQ(batch.size(), 2u);
        EXPECT_EQ(batch.back().packetId, PacketIds::RemoveActor);
        EXPECT_EQ(protocol::parseRemoveActorUniqueId(batch.back().payload), -3001);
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

TEST(PacketStreamerTest, BindingRevisionAdvancesOnChangesRollbacksAndResetsButNotMovement) {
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

    auto const removal = protocol::encodeRemoveActor(-3001);
    streamer.enqueueTrackedPacket(PacketIds::RemoveActor, removal, false, false, false);
    auto const removing = streamer.entityBindingRevision();
    EXPECT_GT(removing, accepted);
    fake::failNextReplayCall(gameTest.ctx, "applyPacket");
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

TEST(PacketStreamerTest, PushExternalPacketBulkSeekRespectsAllowSeekParticlesFlag) {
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
    Replayer&         engine,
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
    if (!writer.finishAndSave(path, error)) return false;
    if (path.filename() == "packs_enabled.playback" || path.filename() == "client_ticks.playback") {
        std::string packError;
        if (!embedTestPack(engine.context(),path,packError)) {
            if (error) *error = packError;
            return false;
        }
    }
    return engine.start(path);
}

TEST(ReplayerTest, ReportsServerResourcePacksFromArchivePackets) {

    testing::ScopedTempDir dir;

    {
        ReplayTestContext gameTest;
        setPackOptOut(gameTest.ctx, true);
        Replayer      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(engine, dir.child("no_packs.playback"), {}, {}, &err)) << err;
        EXPECT_FALSE(engine.replayHasServerResourcePacks());
        EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayTestContext gameTest;
        setPackOptOut(gameTest.ctx, true);
        Replayer      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            dir.child("empty_packs.playback"),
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
        setPackOptOut(gameTest.ctx, true);
        Replayer      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            dir.child("info_packs.playback"),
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
        setPackOptOut(gameTest.ctx, true);
        Replayer      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            dir.child("stack_packs.playback"),
            makeResourcePacksInfoPayload(0),
            makeResourcePackStackPayload(2),
            &err
        )) << err;
        EXPECT_TRUE(engine.replayHasServerResourcePacks());
        EXPECT_TRUE(engine.loadedWithServerResourcePacksDisabled());
        engine.requestStop();
    }

    {
        ReplayTestContext gameTest;
        Replayer      engine(gameTest.ctx);
        std::string       err;
        ASSERT_TRUE(startArchiveWithPackPackets(
            engine,
            dir.child("packs_enabled.playback"),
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

TEST(ReplayerTest, DetectsEmbeddedPacksWhenCerealOnlyInfoOmitsPackList) {

    testing::ScopedTempDir dir;
    ReplayTestContext    gameTest;
    Replayer         engine(gameTest.ctx);

    std::filesystem::path const path = dir.child("cereal_index_packs.playback");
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
    ASSERT_TRUE(writer.finishAndSave(path, &err)) << err;
    ASSERT_TRUE(embedTestPack(gameTest.ctx, path, err)) << err;
    ASSERT_TRUE(engine.start(path));
    EXPECT_TRUE(engine.replayHasServerResourcePacks());
    auto const launchRequest = fake::replayState(gameTest.ctx).launchRequest;
    ASSERT_TRUE(launchRequest);
    EXPECT_EQ(engine.getReplayFilePath(), path);
    engine.requestStop();
}

TEST(ReplayerTest, CopiesNonZeroStartGameSeedIntoWorldSpec) {

    testing::ScopedTempDir dir;
    ReplayTestContext    gameTest;
    Replayer         engine(gameTest.ctx);

    std::filesystem::path const path = dir.child("seeded_start_game.playback");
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
    ASSERT_TRUE(writer.finishAndSave(path, &err)) << err;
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

TEST(ReplayReloadStateTest, ReturnToStart) {
    ReturnToStartInputs in;
    in.outsideWorld      = true;
    in.leaveDone         = true;
    in.canPopToStartMenu = true;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);

    in.armed = true;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::PopToStartMenu);
    in.sinceLastPopMs = 499;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.sinceLastPopMs = 500;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::PopToStartMenu);

    in.menu.scheduledPopCount = -1;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.menu.scheduledPopCount = 1;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.menu.scheduledPopCount = 0;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::PopToStartMenu);

    in.loadingScreenVisible = true;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.loadingScreenVisible = false;
    in.canPopToStartMenu    = false;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.canPopToStartMenu = true;
    in.leaveDone         = false;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.leaveDone    = true;
    in.outsideWorld = false;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Wait);
    in.inNonReplayWorld = true;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Finish);

    in.inNonReplayWorld = false;
    in.outsideWorld     = true;
    in.menu.onStartMenu = true;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Finish);
    in.menu.onStartMenu = false;
    in.elapsedMs        = 14999;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::PopToStartMenu);
    in.elapsedMs = 15000;
    EXPECT_EQ(evaluateReturnToStart(in), ReturnToStartAction::Finish);
}

TEST(ReplayReloadStateTest, InfersClientStartMenuOnStackFromPostLeavePoppableScreens) {
    EXPECT_TRUE(inferClientStartMenuOnStack(true, true, false, true, "hud_screen"));
    EXPECT_TRUE(inferClientStartMenuOnStack(false, false, true, false, "play_screen"));
    EXPECT_TRUE(inferClientStartMenuOnStack(false, false, true, false, "ui://play"));

    EXPECT_FALSE(inferClientStartMenuOnStack(false, true, true, false, "play_screen"));
    EXPECT_FALSE(inferClientStartMenuOnStack(false, false, false, false, "play_screen"));
    EXPECT_FALSE(inferClientStartMenuOnStack(false, false, true, true, "play_screen"));
    EXPECT_FALSE(inferClientStartMenuOnStack(false, false, true, false, ""));
    EXPECT_FALSE(inferClientStartMenuOnStack(false, false, true, false, "pause_screen"));
    EXPECT_FALSE(inferClientStartMenuOnStack(false, false, true, false, "hud_screen"));
}

TEST(SimulationModePolicyTest, ClearSeekPendingMatchesIsolatedAndJoinedState) {
    game::SimulationMode previous{};
    previous.isolated = true;
    previous.joined   = true;

    for (bool isolated : {false, true}) {
        for (bool joined : {false, true}) {
            game::SimulationMode requested{};
            requested.isolated = isolated;
            requested.joined   = joined;
            auto const plan    = planSimulationModeTransition(previous, requested, {}, {});
            EXPECT_EQ(plan.decision, SimulationModeDecision::Accept);
            EXPECT_EQ(plan.clearSeekPending, !isolated || !joined);
        }
    }

    game::SimulationMode invalid{};
    invalid.timeScale = 0.f;
    auto const invalidPlan = planSimulationModeTransition(previous, invalid, {}, {});
    EXPECT_EQ(invalidPlan.decision, SimulationModeDecision::Invalid);
    EXPECT_FALSE(invalidPlan.clearSeekPending);

    previous.gateClientTicks = true;
    previous.grantTick       = 3u;
    game::SimulationMode busy{};
    busy.gateClientTicks = true;
    busy.grantTick       = 4u;
    auto const busyPlan = planSimulationModeTransition(previous, busy, {}, {});
    EXPECT_EQ(busyPlan.decision, SimulationModeDecision::Busy);
    EXPECT_FALSE(busyPlan.clearSeekPending);
}

TEST(ReplayWorldDriverTest, StreamsSnapshotsEntityMovesAndSubChunkWaves) {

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
    driver.applyLocalPlayerPayload(protocol::encodeMinimalAddPlayer(localSpec));
    driver.injectGamePacket(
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
    driver.injectGamePacket(kPlaySoundPacketId, "sound_drop");
    driver.injectGamePacket(PacketIds::LevelSoundEvent, "level_sound_drop");
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 0u);

    driver.setBulkSeekMode(false);
    driver.injectGamePacket(kPlaySoundPacketId, "sound_keep");
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 1u);

    driver.leaveReplayWorld();
    EXPECT_FALSE(driver.streamer().hasActiveStream());
    EXPECT_EQ(driver.streamer().pendingNormalCount(), 0u);
}

TEST(ReplayWorldDriverTest, ClearsTrackedObjectivesBeforeNextSnapshot) {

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
    driver.injectGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objAlpha"));
    driver.injectGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("list", "objBeta"));
    driver.endSnapshot(0);
    driver.injectGamePacket(PacketIds::RemoveObjective, protocol::encodeRemoveObjective("objAlpha"));

    driver.clearPendingDispatches();
    fake::clearTrace(gameTest.ctx);

    // Starting the next snapshot must emit RemoveObjective for the surviving objective before new snapshot packets.
    driver.beginSnapshot(1, ctx);
    driver.injectGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objGamma"));
    driver.endSnapshot(1);

    driver.streamer().pumpOnGameThread();

    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 2u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[0].packetId, PacketIds::RemoveObjective);
    EXPECT_EQ(
        protocol::parseRemoveObjectiveName(fake::traceSentPackets(gameTest.ctx)[0].payload),
        std::optional<std::string>{"objBeta"}
    );
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[1].packetId, PacketIds::SetDisplayObjective);
    auto const secondHeader =
        protocol::parseSetDisplayObjectiveHeader(fake::traceSentPackets(gameTest.ctx)[1].payload);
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
    driver.injectGamePacket(PacketIds::SetDisplayObjective, makeSetDisplayObjective("sidebar", "objDelta"));
    driver.endSnapshot(0);

    driver.streamer().pumpOnGameThread();

    ASSERT_EQ(fake::traceSentPackets(gameTest.ctx).size(), 1u);
    EXPECT_EQ(fake::traceSentPackets(gameTest.ctx)[0].packetId, PacketIds::SetDisplayObjective);
    auto const freshHeader =
        protocol::parseSetDisplayObjectiveHeader(fake::traceSentPackets(gameTest.ctx)[0].payload);
    ASSERT_TRUE(freshHeader.has_value());
    EXPECT_EQ(freshHeader->objectiveName, "objDelta");

    driver.leaveReplayWorld();
}

// --- Export dispatch contract ---

[[nodiscard]] bool writeForwardSeekArchive(std::filesystem::path const& path, std::string* error, bool terrain = false) {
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
    if (terrain) {
        writer.recordSnapshotPacket(PacketIds::SubChunkPacket, makeSingleEntrySubChunkPacket(0, 4, 0, "terrain"));
    }
    writer.recordPacket(PacketIds::SetTime, "tick-marker");
    writer.recordTick();
    writer.recordTick();
    writer.recordTick();
    writer.recordTick();
    return writer.finishAndSave(path, error);
}

// Two recorded-player moves, at the tick that lands on 1 and the tick that lands on 2.
[[nodiscard]] bool
writeRecordedPlayerMotionArchive(std::filesystem::path const& path, std::string* error) {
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
    return writer.finishAndSave(path, error);
}

TEST(ReplayArchiveDispatchTest, SubTickTimeInterpolatesBetweenRecordedPoses) {
    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(dir.child("recorded_motion.playback"), &err)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(dir.child("recorded_motion.playback"), "1.26.60", 944, &err)) << err;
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
    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(dir.child("recorded_seek.playback"), &err)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(dir.child("recorded_seek.playback"), "1.26.60", 944, &err)) << err;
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
    testing::ScopedTempDir dir;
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
    ASSERT_TRUE(writer.finishAndSave(dir.child("latest_only.playback"), &err)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(dir.child("latest_only.playback"), "1.26.60", 944, &err)) << err;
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

TEST(ReplayerTest, SampleRecordedPlayerViewInterpolatesBetweenTicks) {

    testing::ScopedTempDir dir;
    std::string          err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(dir.child("engine_recorded_view.playback"), &err)) << err;

    ReplayTestContext gameTest;
    Replayer      engine(gameTest.ctx);

    useClientObserver(gameTest.ctx);
    ASSERT_TRUE(engine.start(dir.child("engine_recorded_view.playback"))) << "start failed";
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_EQ(engine.appliedTick(), 1);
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

TEST(ReplayerTest, SampleRecordedPlayerViewEmptyWithoutRecordedPose) {

    testing::ScopedTempDir dir;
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
    ASSERT_TRUE(writer.finishAndSave(dir.child("engine_no_pose.playback"), &err)) << err;

    ReplayTestContext gameTest;
    Replayer      engine(gameTest.ctx);

    useClientObserver(gameTest.ctx);
    ASSERT_TRUE(engine.start(dir.child("engine_no_pose.playback"))) << "start failed";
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
    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(writeRecordedPlayerMotionArchive(dir.child("recorded_before.playback"), &err)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(dir.child("recorded_before.playback"), "1.26.60", 944, &err)) << err;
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
    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(writeForwardSeekArchive(dir.child("export_seek.playback"), &err)) << err;

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(dir.child("export_seek.playback"), "1.26.60", 944, &err)) << err;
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


    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver);

    EXPECT_TRUE(driver.isReplaySettled());
    EXPECT_FALSE(driver.worldState().dimensionTransitionPending);

    driver.injectGamePacket(PacketIds::UpdateBlock, "pending");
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
    EXPECT_EQ(calls(gameTest.ctx, "applyPresentation"), 1);
}

[[nodiscard]] bool startSpawnArchive(
    Replayer&                     engine,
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
    return writer.finishAndSave(path, error) && engine.start(path);
}

TEST(ReplayerTest, SpawnBlockUsesFloorOfRecordedPosition) {
    testing::ScopedTempDir dir;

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
    Replayer      positiveEngine(positiveContext.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(positiveEngine, dir.child("spawn_positive.playback"), positive, {}, &err)) << err;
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
    Replayer      negativeEngine(negativeContext.ctx);

    ASSERT_TRUE(startSpawnArchive(negativeEngine, dir.child("spawn_negative.playback"), negative, {}, &err)) << err;
    auto const negativeRequest = fake::replayState(negativeContext.ctx).launchRequest;
    ASSERT_TRUE(negativeRequest);
    EXPECT_EQ(negativeRequest->spawnX, -1);
    EXPECT_EQ(negativeRequest->spawnZ, -2);
    negativeEngine.requestStop();
}

TEST(ReplayerTest, SpawnYUsesSnapshotHeightRange) {
    testing::ScopedTempDir dir;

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
    Replayer      engine(gameTest.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(engine, dir.child("spawn_range.playback"), context, {}, &err)) << err;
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
    Replayer      unrecordedEngine(unrecordedContext.ctx);

    ASSERT_TRUE(startSpawnArchive(unrecordedEngine, dir.child("spawn_unrecorded.playback"), unrecorded, {}, &err))
        << err;
    auto const unrecordedRequest = fake::replayState(unrecordedContext.ctx).launchRequest;
    ASSERT_TRUE(unrecordedRequest);
    EXPECT_EQ(unrecordedRequest->spawnY, 80);
    unrecordedEngine.requestStop();
}

TEST(ReplayerTest, FreeCameraStaysAtInitialSeedWhenAnchorAppearsLater) {
    testing::ScopedTempDir dir;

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
    Replayer      engine(gameTest.ctx);

    std::string err;
    ASSERT_TRUE(startSpawnArchive(engine, dir.child("anchor_later.playback"), context, std::span{&move, 1}, &err))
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

    testing::ScopedTempDir dir;
    std::string    err;
    auto const     path = dir.child("fallback_seek.playback");
    ASSERT_TRUE(playback::io::writeArchive(
        path,
        {
            playback::io::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())     },
            playback::io::ZipWriteEntry{"chunk_0.bin",   toByteVector(writer.popBuffer())},
    },
        err
    )) << err;
    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &err)) << err;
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

    auto const player = protocol::encodeMinimalAddPlayer(MinimalAddPlayerSpec{});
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
    testing::ScopedTempDir dir;
    std::string    err;
    auto const     path = dir.child("local_player_validation.playback");
    ASSERT_TRUE(playback::io::writeArchive(
        path,
        {
            playback::io::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())},
            playback::io::ZipWriteEntry{"chunk_0.bin",   chunk(player)              },
            playback::io::ZipWriteEntry{"chunk_1.bin",   chunk("bad")               },
    },
        err
    )) << err;
    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &err)) << err;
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
    useStreamedChunks(gameTest.ctx);
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, true);

    auto spawn = [](uint64_t id) {
        MinimalAddPlayerSpec spec{};
        spec.uuid      = kAliceUuid;
        spec.uuid[0]   = static_cast<uint8_t>(id);
        spec.runtimeId = id;
        spec.uniqueId  = static_cast<int64_t>(id);
        spec.name      = std::to_string(id);
        return protocol::encodeMinimalAddPlayer(spec);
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
    testing::ScopedTempDir dir;
    std::string    cache, err;
    auto const     earlyColumn = makeTerrainColumn(4);
    auto const     lateColumn  = makeTerrainColumn(5);
    ASSERT_TRUE(
        format::encodeChunkCache(
            {format::encodePersistentChunkColumn(earlyColumn), format::encodePersistentChunkColumn(lateColumn)},
            cache
        )
    );
    ASSERT_TRUE(playback::io::writeArchive(
        dir.child("rewind.playback"),
        {
            playback::io::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())},
            playback::io::ZipWriteEntry{"chunk_0.bin",              toByteVector(segment(0))   },
            playback::io::ZipWriteEntry{"chunk_1.bin",              toByteVector(segment(1))   },
            playback::io::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)        },
    },
        err
    )) << err;

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(dir.child("rewind.playback"), "1.26.60", 944, &err)) << err;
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
        std::vector<std::string>{protocol::encodePersistentChunkPackets(earlyColumn).levelChunkPayload}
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

    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(playback::io::writeArchive(
        dir.child("r2_reader_persistent.playback"),
        {
            playback::io::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())       },
            playback::io::ZipWriteEntry{"chunk_0.bin",              toByteVector(chunk0Bytes)         },
            playback::io::ZipWriteEntry{"chunk_1.bin",              toByteVector(chunk1Bytes)         },
            playback::io::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(levelCacheCompressed)},
    },
        err
    )) << err;

    format::PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(dir.child("r2_reader_persistent.playback"), &err)) << err;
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
    auto const             snapColumn     = makeTerrainColumn(4);
    auto const             tickColumn     = makeTerrainColumn(5);
    auto const             nativeSnap     = protocol::encodePersistentChunkPackets(snapColumn);
    auto const             nativeTick     = protocol::encodePersistentChunkPackets(tickColumn);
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

    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(playback::io::writeArchive(
        dir.child("r2_cross_version.playback"),
        {
            playback::io::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())       },
            playback::io::ZipWriteEntry{"chunk_0.bin",              toByteVector(chunk0Bytes)         },
            playback::io::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(levelCacheCompressed)},
    },
        err
    )) << err;

    {
        ReplayArchiveDispatch dispatch;
        ReplayTestContext     gameTest;
        useStreamedChunks(gameTest.ctx);
        WorldDriver           driver(gameTest.ctx);
        joinWorld(driver, true);

        ASSERT_TRUE(dispatch.open(dir.child("r2_cross_version.playback"), "1.26.60", 944, &err)) << err;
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
        loadColumn(gameTest.ctx, snapColumn.chunkX, snapColumn.chunkZ);
        loadColumn(gameTest.ctx, tickColumn.chunkX, tickColumn.chunkZ);
        auto caps                       = game::client::capabilities(gameTest.ctx);
        caps.persistentBlocks.available = false;
        fake::setCapabilities(gameTest.ctx, caps);
        ASSERT_TRUE(dispatch.open(dir.child("r2_cross_version.playback"), "1.26.60", 944, &err)) << err;
        EXPECT_TRUE(dispatch.usingPersistentChunks());
        ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
        drainWorld(driver);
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
    auto const             column     = makeTerrainColumn(4);
    auto const             persistent = format::encodePersistentChunkColumn(column);
    auto                   native     = column;
    native.subChunks.push_back({.offsetY = 1, .serializedSubChunk = "upper"});
    auto const packet = protocol::encodePersistentChunkPackets(native);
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

    testing::ScopedTempDir dir;
    std::filesystem::path const path{dir.child("partial_terrain.playback")};
    std::string                 err;
    ASSERT_TRUE(playback::io::writeArchive(
        path,
        {
            playback::io::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())     },
            playback::io::ZipWriteEntry{"chunk_0.bin",              toByteVector(writer.popBuffer())},
            playback::io::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)             },
    },
        err
    )) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver, true);
    loadColumn(gameTest.ctx, column.chunkX, column.chunkZ);

    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    // Both the reconstructed column and the uncovered native height use direct injection.
    EXPECT_TRUE(packets(gameTest.ctx, PacketIds::FullChunkData).empty());
    auto const chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 3u);
    EXPECT_EQ(chunks[0].packetId, PacketIds::FullChunkData);
    ASSERT_EQ(chunks[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(chunks[1].payload, protocol::encodePersistentChunkPackets(column).subChunkPayload);
    ASSERT_EQ(chunks[2].packetId, PacketIds::SubChunkPacket);
    protocol::DecodedSubChunkPacket remaining;
    ASSERT_TRUE(protocol::parseSubChunkPacket(chunks[2].payload, remaining));

    ASSERT_EQ(remaining.entries.size(), 1u);
    auto const& upper = remaining.entries.front();
    EXPECT_EQ(upper.coord, (SubChunkCoord{column.dimensionId, column.chunkX, 1, column.chunkZ}));
    ASSERT_TRUE(upper.serializedSubChunk.has_value());
    EXPECT_EQ(*upper.serializedSubChunk, "upper");
}

TEST(BlockOverridePolicyTest, ParseUpdateBlockCoordsRespectsProtocolYEncoding) {
    auto encodeUpdateBlock = [](int32_t x, int32_t y, int32_t z, uint32_t runtimeId, uint32_t layer, bool signedY) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        if (signedY) {
            buf.writeVarInt(y);
        } else {
            buf.writeUnsignedVarInt(static_cast<uint32_t>(y));
        }
        buf.writeVarInt(z);
        buf.writeUnsignedVarInt(runtimeId);
        buf.writeUnsignedVarInt(3u);
        buf.writeUnsignedVarInt(layer);
        return std::string(buf.view());
    };

    auto const legacyPayload = encodeUpdateBlock(-12, 200, 34, 777u, 0u, false);
    auto const legacyParsed  = parseUpdateBlockCoords(PacketIds::UpdateBlock, legacyPayload, 900);
    ASSERT_TRUE(legacyParsed.has_value());
    EXPECT_EQ(legacyParsed->x, -12);
    EXPECT_EQ(legacyParsed->y, 200);
    EXPECT_EQ(legacyParsed->z, 34);
    EXPECT_EQ(legacyParsed->runtimeId, 777u);
    EXPECT_EQ(legacyParsed->layer, 0u);

    auto const modernPayload = encodeUpdateBlock(-12, -64, 34, 888u, 1u, true);
    auto const modernParsed  = parseUpdateBlockCoords(PacketIds::UpdateBlock, modernPayload, 944);
    ASSERT_TRUE(modernParsed.has_value());
    EXPECT_EQ(modernParsed->x, -12);
    EXPECT_EQ(modernParsed->y, -64);
    EXPECT_EQ(modernParsed->z, 34);
    EXPECT_EQ(modernParsed->runtimeId, 888u);
    EXPECT_EQ(modernParsed->layer, 1u);

    EXPECT_FALSE(parseUpdateBlockCoords(PacketIds::SetTime, modernPayload, 944).has_value());
    EXPECT_FALSE(parseUpdateBlockCoords(PacketIds::UpdateBlock, {}, 944).has_value());
    for (std::size_t len = 1; len < modernPayload.size(); ++len) {
        EXPECT_FALSE(
            parseUpdateBlockCoords(PacketIds::UpdateBlock, std::string_view(modernPayload).substr(0, len), 944)
                .has_value()
        );
    }
}

TEST(BlockOverridePolicyTest, ParseUpdateBlockSyncedReadsLayerAndRejectsTruncatedTail) {
    ByteBuffer buf;
    buf.writeVarInt(5);
    buf.writeVarInt(-10);
    buf.writeVarInt(9);
    buf.writeUnsignedVarInt(42u);
    buf.writeUnsignedVarInt(3u);
    buf.writeUnsignedVarInt(1u);
    auto const truncated = std::string(buf.view());
    EXPECT_FALSE(parseUpdateBlockCoords(PacketIds::UpdateBlockSynced, truncated, 944).has_value());

    buf.writeUnsignedVarInt64(12345u);
    buf.writeUnsignedVarInt64(2u);
    auto const full   = std::string(buf.view());
    auto const parsed = parseUpdateBlockCoords(PacketIds::UpdateBlockSynced, full, 944);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->x, 5);
    EXPECT_EQ(parsed->y, -10);
    EXPECT_EQ(parsed->z, 9);
    EXPECT_EQ(parsed->runtimeId, 42u);
    EXPECT_EQ(parsed->layer, 1u);
}

TEST(BlockOverridePolicyTest, ShouldSuppressRecordedBlockPacketMatchesExactCoordLayerDim) {
    ByteBuffer buf;
    buf.writeVarInt(10);
    buf.writeVarInt(64);
    buf.writeVarInt(-20);
    buf.writeUnsignedVarInt(100u);
    buf.writeUnsignedVarInt(3u);
    buf.writeUnsignedVarInt(1u);
    auto const payload = std::string(buf.view());

    model::BlockOverrideSet overrides;
    EXPECT_FALSE(shouldSuppressRecordedBlockPacket(PacketIds::UpdateBlock, payload, 0, 944, overrides));

    overrides.set({.dim = 0, .x = 10, .y = 64, .z = -20, .layer = 1u, .canonical = "minecraft:stone"});
    EXPECT_TRUE(shouldSuppressRecordedBlockPacket(PacketIds::UpdateBlock, payload, 0, 944, overrides));
    EXPECT_FALSE(shouldSuppressRecordedBlockPacket(PacketIds::UpdateBlock, payload, 1, 944, overrides));
    EXPECT_FALSE(shouldSuppressRecordedBlockPacket(PacketIds::SetTime, payload, 0, 944, overrides));

    ByteBuffer otherLayerBuf;
    otherLayerBuf.writeVarInt(10);
    otherLayerBuf.writeVarInt(64);
    otherLayerBuf.writeVarInt(-20);
    otherLayerBuf.writeUnsignedVarInt(100u);
    otherLayerBuf.writeUnsignedVarInt(3u);
    otherLayerBuf.writeUnsignedVarInt(0u);
    EXPECT_FALSE(
        shouldSuppressRecordedBlockPacket(PacketIds::UpdateBlock, otherLayerBuf.view(), 0, 944, overrides)
    );

    ByteBuffer otherCoordBuf;
    otherCoordBuf.writeVarInt(11);
    otherCoordBuf.writeVarInt(64);
    otherCoordBuf.writeVarInt(-20);
    otherCoordBuf.writeUnsignedVarInt(100u);
    otherCoordBuf.writeUnsignedVarInt(3u);
    otherCoordBuf.writeUnsignedVarInt(1u);
    EXPECT_FALSE(
        shouldSuppressRecordedBlockPacket(PacketIds::UpdateBlock, otherCoordBuf.view(), 0, 944, overrides)
    );
}

TEST(PacketStreamerTest, SuppressesOverriddenUpdateBlockPacket) {
    ReplayTestContext gameTest;
    PacketStreamer    streamer(gameTest.ctx);
    auto const        guard = game::client::sessionState(gameTest.ctx).guard;
    auto const        proto = game::system::protocolVersion(gameTest.ctx);

    auto encode = [proto](int32_t x, int32_t y, int32_t z, uint32_t layer) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        if (proto >= kSignedUpdateBlockYProtocolVersion) {
            buf.writeVarInt(y);
        } else {
            buf.writeUnsignedVarInt(static_cast<uint32_t>(y));
        }
        buf.writeVarInt(z);
        buf.writeUnsignedVarInt(55u);
        buf.writeUnsignedVarInt(3u);
        buf.writeUnsignedVarInt(layer);
        return std::string(buf.view());
    };

    auto const suppressedPkt  = encode(3, 64, -7, 0u);
    auto const passthroughPkt = encode(4, 64, -7, 0u);

    model::BlockOverrideSet overrides;
    overrides.set({.dim = guard.dimensionId, .x = 3, .y = 64, .z = -7, .layer = 0u, .canonical = "minecraft:air"});
    streamer.setBlockOverrides(overrides);
    streamer.beginExternalStream();
    auto const t1 = streamer.enqueueTrackedPacket(PacketIds::UpdateBlock, suppressedPkt);
    auto const t2 = streamer.enqueueTrackedPacket(PacketIds::UpdateBlock, passthroughPkt);
    ASSERT_TRUE(t1.has_value());
    ASSERT_TRUE(t2.has_value());
    streamer.pumpOnGameThread(guard, true);
    EXPECT_TRUE(streamer.isPacketTicketCompleted(*t1));
    EXPECT_TRUE(streamer.isPacketTicketCompleted(*t2));
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateBlock), std::vector<std::string>{passthroughPkt});
}

TEST(BlockOverridePolicyTest, ScopedInternalBlockWriteGuardNestsAndRestores) {
    EXPECT_FALSE(isInternalBlockWrite());
    {
        ScopedInternalBlockWriteGuard outer;
        EXPECT_TRUE(isInternalBlockWrite());
        {
            ScopedInternalBlockWriteGuard inner;
            EXPECT_TRUE(isInternalBlockWrite());
        }
        EXPECT_TRUE(isInternalBlockWrite());
    }
    EXPECT_FALSE(isInternalBlockWrite());
}

TEST(BlockOverridePolicyTest, FilterUpdateSubChunkBlocksHandlesPartialFullWrongScopeAndMalformed) {
    struct Entry {
        int32_t  x;
        int32_t  y;
        int32_t  z;
        uint32_t runtimeId;
        uint32_t flags;
        uint64_t actorId;
        uint64_t transition;
    };
    auto encode = [](int32_t ox, int32_t oy, int32_t oz, std::vector<Entry> const& stdEntries,
                     std::vector<Entry> const& extraEntries, bool signedY) {
        ByteBuffer buf;
        buf.writeVarInt(ox);
        buf.writeVarInt(oy);
        buf.writeVarInt(oz);
        auto writeList = [&](std::vector<Entry> const& list) {
            buf.writeUnsignedVarInt(static_cast<uint32_t>(list.size()));
            for (auto const& e : list) {
                buf.writeVarInt(e.x);
                if (signedY) {
                    buf.writeVarInt(e.y);
                } else {
                    buf.writeUnsignedVarInt(static_cast<uint32_t>(e.y));
                }
                buf.writeVarInt(e.z);
                buf.writeUnsignedVarInt(e.runtimeId);
                buf.writeUnsignedVarInt(e.flags);
                buf.writeUnsignedVarInt64(e.actorId);
                buf.writeUnsignedVarInt64(e.transition);
            }
        };
        writeList(stdEntries);
        writeList(extraEntries);
        return std::string(buf.view());
    };
    auto asString = [](std::vector<uint8_t> const& bytes) {
        return std::string(reinterpret_cast<char const*>(bytes.data()), bytes.size());
    };

    Entry const stdDrop{1, -5, 2, 100u, 3u, 11u, 1u};
    Entry const stdKeep{2, -5, 2, 200u, 1u, 22u, 2u};
    Entry const extraDrop{1, -5, 2, 300u, 2u, 33u, 0u};
    Entry const extraKeep{3, 64, 4, 400u, 3u, 44u, 1u};

    auto const fullPayload     = encode(0, 0, 0, {stdDrop, stdKeep}, {extraKeep}, true);
    auto const expectedPartial = encode(0, 0, 0, {stdKeep}, {extraKeep}, true);

    model::BlockOverrideSet overrides;
    overrides.set({.dim = 0, .x = 1, .y = -5, .z = 2, .layer = 0u, .canonical = "minecraft:air"});

    // Partial drop preserves non-overridden entries verbatim (same dim & layer only).
    auto const partial =
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, fullPayload, 0, 944, overrides);
    EXPECT_TRUE(partial.changed);
    EXPECT_FALSE(partial.suppressAll);
    EXPECT_EQ(asString(partial.rewrittenPayload), expectedPartial);

    // Wrong dim is untouched.
    auto const wrongDim =
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, fullPayload, 1, 944, overrides);
    EXPECT_FALSE(wrongDim.changed);
    EXPECT_FALSE(wrongDim.suppressAll);

    // Wrong layer is untouched.
    auto const layer1Only = encode(0, 0, 0, {}, {extraDrop}, true);
    auto const wrongLayer =
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, layer1Only, 0, 944, overrides);
    EXPECT_FALSE(wrongLayer.changed);
    EXPECT_FALSE(wrongLayer.suppressAll);

    // Full drop across both std and extra sets suppressAll = true.
    overrides.set({.dim = 0, .x = 1, .y = -5, .z = 2, .layer = 1u, .canonical = "minecraft:air"});
    auto const bothLayersPayload = encode(0, 0, 0, {stdDrop}, {extraDrop}, true);
    auto const fullDrop =
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, bothLayersPayload, 0, 944, overrides);
    EXPECT_TRUE(fullDrop.changed);
    EXPECT_TRUE(fullDrop.suppressAll);
    EXPECT_TRUE(fullDrop.rewrittenPayload.empty());

    // Legacy protocol (<944) uses unsigned Y encoding.
    Entry const legacyDrop{1, 200, 2, 100u, 3u, 0u, 0u};
    model::BlockOverrideSet legacyOverrides;
    legacyOverrides.set({.dim = 0, .x = 1, .y = 200, .z = 2, .layer = 0u, .canonical = "minecraft:stone"});
    auto const legacyPayload = encode(0, 12, 0, {legacyDrop}, {}, false);
    auto const legacyResult =
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, legacyPayload, 0, 900, legacyOverrides);
    EXPECT_TRUE(legacyResult.changed);
    EXPECT_TRUE(legacyResult.suppressAll);

    // SubChunkPacket (174) must stay completely untouched.
    auto const subChunkRes =
        filterUpdateSubChunkBlocksPacket(PacketIds::SubChunkPacket, bothLayersPayload, 0, 944, overrides);
    EXPECT_FALSE(subChunkRes.changed);
    EXPECT_FALSE(subChunkRes.suppressAll);

    // Malformed payloads fail-open.
    EXPECT_FALSE(filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, {}, 0, 944, overrides).changed);
    EXPECT_FALSE(
        filterUpdateSubChunkBlocksPacket(
            PacketIds::UpdateSubChunkBlocks,
            std::string_view(bothLayersPayload).substr(0, bothLayersPayload.size() - 1),
            0,
            944,
            overrides
        )
            .changed
    );
    EXPECT_FALSE(
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, bothLayersPayload + "\x01", 0, 944, overrides)
            .changed
    );
    ByteBuffer bogusCount;
    bogusCount.writeVarInt(0);
    bogusCount.writeVarInt(0);
    bogusCount.writeVarInt(0);
    bogusCount.writeUnsignedVarInt(4097u);
    EXPECT_FALSE(
        filterUpdateSubChunkBlocksPacket(PacketIds::UpdateSubChunkBlocks, bogusCount.view(), 0, 944, overrides).changed
    );
}

TEST(PacketStreamerTest, FiltersAndSuppressesUpdateSubChunkBlocksPacket) {
    ReplayTestContext gameTest;
    PacketStreamer    streamer(gameTest.ctx);
    auto const        guard   = game::client::sessionState(gameTest.ctx).guard;
    auto const        proto   = game::system::protocolVersion(gameTest.ctx);
    bool const        signedY = proto >= kSignedUpdateBlockYProtocolVersion;

    auto encode = [signedY](int32_t x, int32_t y, int32_t z, uint32_t runtimeId, bool includeSecond) {
        ByteBuffer buf;
        buf.writeVarInt(0);
        buf.writeVarInt(4);
        buf.writeVarInt(0);
        buf.writeUnsignedVarInt(includeSecond ? 2u : 1u);
        auto writeEntry = [&](int32_t ex, int32_t ey, int32_t ez, uint32_t rid) {
            buf.writeVarInt(ex);
            if (signedY) buf.writeVarInt(ey);
            else buf.writeUnsignedVarInt(static_cast<uint32_t>(ey));
            buf.writeVarInt(ez);
            buf.writeUnsignedVarInt(rid);
            buf.writeUnsignedVarInt(3u);
            buf.writeUnsignedVarInt64(0u);
            buf.writeUnsignedVarInt64(0u);
        };
        writeEntry(x, y, z, runtimeId);
        if (includeSecond) writeEntry(x + 1, y, z, runtimeId + 1u);
        buf.writeUnsignedVarInt(0u); // extra
        return std::string(buf.view());
    };

    auto const mixedPayload    = encode(3, 64, -7, 55u, true);
    auto const expectedKept    = encode(4, 64, -7, 56u, false);
    auto const suppressedOnly  = encode(3, 64, -7, 55u, false);

    model::BlockOverrideSet overrides;
    overrides.set({.dim = guard.dimensionId, .x = 3, .y = 64, .z = -7, .layer = 0u, .canonical = "minecraft:air"});
    streamer.setBlockOverrides(overrides);
    streamer.beginExternalStream();
    auto const t1 = streamer.enqueueTrackedPacket(PacketIds::UpdateSubChunkBlocks, suppressedOnly);
    auto const t2 = streamer.enqueueTrackedPacket(PacketIds::UpdateSubChunkBlocks, mixedPayload);
    ASSERT_TRUE(t1.has_value());
    ASSERT_TRUE(t2.has_value());
    streamer.pumpOnGameThread(guard, true);
    EXPECT_TRUE(streamer.isPacketTicketCompleted(*t1));
    EXPECT_TRUE(streamer.isPacketTicketCompleted(*t2));
    EXPECT_EQ(packets(gameTest.ctx, PacketIds::UpdateSubChunkBlocks), std::vector<std::string>{expectedKept});
}

TEST(PersistentChunkCodecTest, ClassifiesPersistentBlockAndEquipmentPackets) {
    using format::PersistentPacketKind;
    using format::classifyPersistentPacket;

    EXPECT_EQ(classifyPersistentPacket(PacketIds::UpdateBlock), PersistentPacketKind::BlockUpdate);
    EXPECT_EQ(classifyPersistentPacket(PacketIds::UpdateBlockSynced), PersistentPacketKind::BlockUpdate);
    EXPECT_EQ(classifyPersistentPacket(PacketIds::UpdateSubChunkBlocks), PersistentPacketKind::BlockUpdate);
    EXPECT_EQ(classifyPersistentPacket(PacketIds::PlayerEquipment), PersistentPacketKind::ItemUpdate);
    EXPECT_EQ(classifyPersistentPacket(PacketIds::MobArmorEquipment), PersistentPacketKind::ItemUpdate);
    EXPECT_EQ(classifyPersistentPacket(PacketIds::BlockActorData), PersistentPacketKind::Ignore);
    EXPECT_EQ(classifyPersistentPacket(0), PersistentPacketKind::Ignore);
}

TEST(PersistentChunkCodecTest, BlockPreflightChecksLayerAndHeightBeforeChunkState) {
    using Action = format::PersistentBlockPreflightAction;
    using format::preflightPersistentBlockUpdate;

    EXPECT_EQ(preflightPersistentBlockUpdate(0, -64, -64, 320, true, false), Action::Proceed);
    EXPECT_EQ(preflightPersistentBlockUpdate(1, 319, -64, 320, true, false), Action::Proceed);
    EXPECT_EQ(preflightPersistentBlockUpdate(2, 64, -64, 320, true, false), Action::FailInvalidLayer);
    EXPECT_EQ(preflightPersistentBlockUpdate(0, -65, -64, 320, true, false), Action::FailOutOfHeight);
    EXPECT_EQ(preflightPersistentBlockUpdate(1, 320, -64, 320, false, false), Action::FailOutOfHeight);
    EXPECT_EQ(preflightPersistentBlockUpdate(0, 64, -64, 320, false, false), Action::DeferMissingChunk);
    EXPECT_EQ(preflightPersistentBlockUpdate(0, 64, -64, 320, false, true), Action::DeferMissingChunk);
    EXPECT_EQ(preflightPersistentBlockUpdate(0, 64, -64, 320, true, true), Action::SkipIdempotent);
}

TEST(PersistentChunkCodecTest, EffectiveAppliedCountIncludesIdempotentUpdatesAndExcludesFailures) {
    EXPECT_EQ(format::effectiveAppliedBlockCount({.applied = 3, .idempotent = 2, .failed = 1}), 5u);
    EXPECT_EQ(format::effectiveAppliedBlockCount({.failed = 4}), 0u);
}

TEST(PersistentChunkCodecTest, ItemDecodeRequiresNbtOnlyForNonEmptyItems) {
    using format::PersistentItemDecodeMode;
    using format::planPersistentItemDecode;

    EXPECT_EQ(planPersistentItemDecode(false, false), PersistentItemDecodeMode::ClearEmpty);
    EXPECT_EQ(planPersistentItemDecode(false, true), PersistentItemDecodeMode::ClearEmpty);
    EXPECT_EQ(planPersistentItemDecode(true, true), PersistentItemDecodeMode::DecodeNonEmpty);
    EXPECT_EQ(planPersistentItemDecode(true, false), PersistentItemDecodeMode::InvalidMissingNbt);
}

TEST(PersistentChunkCodecTest, EquipmentContainersMapOnlyToHandSlots) {
    using format::PersistentItemSlotKind;
    using format::mapEquipmentContainerToPersistentSlot;

    EXPECT_EQ(mapEquipmentContainerToPersistentSlot(0), PersistentItemSlotKind::MainHand);
    EXPECT_EQ(mapEquipmentContainerToPersistentSlot(119), PersistentItemSlotKind::Offhand);
    EXPECT_FALSE(mapEquipmentContainerToPersistentSlot(120).has_value());
    EXPECT_FALSE(mapEquipmentContainerToPersistentSlot(1).has_value());
}

TEST(PersistentChunkCodecTest, PersistentBlockTargetLayerVersion) {
    using format::BlockNbtVersionAction;
    using format::planBlockNbtVersion;

    EXPECT_EQ(planBlockNbtVersion(false, false, std::nullopt, 20, 30).action, BlockNbtVersionAction::Fail);
    EXPECT_EQ(planBlockNbtVersion(true, true, std::nullopt, 20, 30).action, BlockNbtVersionAction::Fail);

    auto const encoded = planBlockNbtVersion(true, true, 10, 20, 30);
    EXPECT_EQ(encoded.action, BlockNbtVersionAction::Keep);
    EXPECT_EQ(encoded.targetVersion, 10);

    auto const existing = planBlockNbtVersion(true, false, std::nullopt, 20, 30);
    EXPECT_EQ(existing.action, BlockNbtVersionAction::Patch);
    EXPECT_EQ(existing.targetVersion, 20);

    auto const palette = planBlockNbtVersion(true, false, std::nullopt, std::nullopt, 30);
    EXPECT_EQ(palette.action, BlockNbtVersionAction::Patch);
    EXPECT_EQ(palette.targetVersion, 30);

    auto const missing = planBlockNbtVersion(true, false, std::nullopt, std::nullopt, std::nullopt);
    EXPECT_EQ(missing.action, BlockNbtVersionAction::Defer);
}

TEST(WorldDriverTest, ApplyPersistentBlockUpdatesFiltersOverriddenEntries) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, true);
    auto const guard = game::client::sessionState(gameTest.ctx).guard;

    model::BlockOverrideSet overrides;
    overrides.set({.dim = guard.dimensionId, .x = 1, .y = 64, .z = 2, .layer = 0u, .canonical = "minecraft:air"});
    driver.setBlockOverrides(overrides);
    EXPECT_TRUE(driver.hasBlockOverrides());

    // Batch with overridden entry, different layer, and different coord.
    driver.applyPersistentBlockUpdates(
        format::PersistentBlockUpdates{
            .dimensionId = guard.dimensionId,
            .entries     = {
                {1, 64, 2, 0u, "drop_layer0"},
                {1, 64, 2, 1u, "keep_layer1"},
                {2, 64, 2, 0u, "keep_other_coord"},
            },
        }
    );
    // Single-entry overload passes dimensionId == -1 and must still resolve against active guard dimension.
    driver.applyPersistentBlockUpdate({1, 64, 2, 0u, "drop_single"});
    // Enqueue before override is added, verify flush still filters it.
    driver.applyPersistentBlockUpdate({5, 65, 6, 0u, "drop_at_flush"});
    overrides.set({.dim = guard.dimensionId, .x = 5, .y = 65, .z = 6, .layer = 0u, .canonical = "minecraft:stone"});
    driver.setBlockOverrides(overrides);

    drainWorld(driver);
    auto const blocks = fake::tracePersistentBlocks(gameTest.ctx);
    ASSERT_EQ(blocks.size(), 4u);
    EXPECT_EQ(blocks[0].blockNbt, "keep_layer1");
    EXPECT_EQ(blocks[1].blockNbt, "keep_other_coord");
    EXPECT_EQ(blocks[2].x, 1);
    EXPECT_EQ(blocks[2].y, 64);
    EXPECT_EQ(blocks[2].z, 2);
    EXPECT_EQ(blocks[2].layer, 0u);
    EXPECT_EQ(blocks[2].blockNbt, encodeCanonicalBlockNbt("minecraft:air"));
    EXPECT_EQ(blocks[3].x, 5);
    EXPECT_EQ(blocks[3].y, 65);
    EXPECT_EQ(blocks[3].z, 6);
    EXPECT_EQ(blocks[3].layer, 0u);
    EXPECT_EQ(blocks[3].blockNbt, encodeCanonicalBlockNbt("minecraft:stone"));
}

TEST(BlockOverridePolicyTest, EncodeCanonicalBlockNbtHandlesSimpleStatesAndInvalid) {
    auto readU16Le = [](std::string_view& bytes) -> std::optional<uint16_t> {
        if (bytes.size() < 2u) return std::nullopt;
        auto const lo = static_cast<uint8_t>(bytes[0]);
        auto const hi = static_cast<uint8_t>(bytes[1]);
        bytes.remove_prefix(2u);
        return static_cast<uint16_t>(lo | (hi << 8));
    };
    auto readI32Le = [](std::string_view& bytes) -> std::optional<int32_t> {
        if (bytes.size() < 4u) return std::nullopt;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            v |= static_cast<uint32_t>(static_cast<uint8_t>(bytes[static_cast<std::size_t>(i)])) << (i * 8);
        }
        bytes.remove_prefix(4u);
        return static_cast<int32_t>(v);
    };
    auto readStr = [&](std::string_view& bytes) -> std::optional<std::string_view> {
        auto const len = readU16Le(bytes);
        if (!len || bytes.size() < *len) return std::nullopt;
        auto const s = bytes.substr(0, *len);
        bytes.remove_prefix(*len);
        return s;
    };

    // Simple block with empty states compound.
    auto const airNbt = encodeCanonicalBlockNbt("minecraft:air");
    ASSERT_FALSE(airNbt.empty());
    std::string_view airCursor = airNbt;
    ASSERT_EQ(static_cast<uint8_t>(airCursor.front()), 0x0au);
    airCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(airCursor), std::optional<std::string_view>{""});
    ASSERT_EQ(static_cast<uint8_t>(airCursor.front()), 0x08u);
    airCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(airCursor), std::optional<std::string_view>{"name"});
    EXPECT_EQ(readStr(airCursor), std::optional<std::string_view>{"minecraft:air"});
    ASSERT_EQ(static_cast<uint8_t>(airCursor.front()), 0x0au);
    airCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(airCursor), std::optional<std::string_view>{"states"});
    ASSERT_EQ(airCursor.size(), 2u);
    EXPECT_EQ(static_cast<uint8_t>(airCursor[0]), 0x00u);
    EXPECT_EQ(static_cast<uint8_t>(airCursor[1]), 0x00u);

    // Block with int and bool states.
    auto const stairNbt =
        encodeCanonicalBlockNbt("minecraft:oak_stairs[facing_direction=2,upside_down_bit=true]");
    ASSERT_FALSE(stairNbt.empty());
    std::string_view stairCursor = stairNbt;
    ASSERT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x0au);
    stairCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{""});
    ASSERT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x08u);
    stairCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{"name"});
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{"minecraft:oak_stairs"});
    ASSERT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x0au);
    stairCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{"states"});
    ASSERT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x03u);
    stairCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{"facing_direction"});
    EXPECT_EQ(readI32Le(stairCursor), std::optional<int32_t>{2});
    ASSERT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x01u);
    stairCursor.remove_prefix(1u);
    EXPECT_EQ(readStr(stairCursor), std::optional<std::string_view>{"upside_down_bit"});
    ASSERT_FALSE(stairCursor.empty());
    EXPECT_EQ(static_cast<uint8_t>(stairCursor.front()), 0x01u);
    stairCursor.remove_prefix(1u);
    ASSERT_EQ(stairCursor.size(), 2u);
    EXPECT_EQ(static_cast<uint8_t>(stairCursor[0]), 0x00u);
    EXPECT_EQ(static_cast<uint8_t>(stairCursor[1]), 0x00u);

    // Empty / invalid inputs return empty string.
    EXPECT_TRUE(encodeCanonicalBlockNbt("").empty());
    EXPECT_TRUE(encodeCanonicalBlockNbt("   ").empty());
    EXPECT_TRUE(encodeCanonicalBlockNbt("[facing_direction=2]").empty());
    EXPECT_TRUE(encodeCanonicalBlockNbt("minecraft:stone[").empty());
    EXPECT_TRUE(encodeCanonicalBlockNbt("minecraft:stone[bad_pair]").empty());
}

TEST(BlockOverridePolicyTest, DecodeCanonicalBlockFromNbtRoundTripsAndRejectsMalformed) {
    EXPECT_EQ(decodeCanonicalBlockFromNbt(encodeCanonicalBlockNbt("minecraft:air")), "minecraft:air");
    EXPECT_EQ(decodeCanonicalBlockFromNbt(encodeCanonicalBlockNbt("minecraft:stone")), "minecraft:stone");
    EXPECT_EQ(
        decodeCanonicalBlockFromNbt(
            encodeCanonicalBlockNbt("minecraft:oak_stairs[facing_direction=2,upside_down_bit=true]")
        ),
        "minecraft:oak_stairs[facing_direction=2,upside_down_bit=true]"
    );
    EXPECT_EQ(
        decodeCanonicalBlockFromNbt(encodeCanonicalBlockNbt("minecraft:stone[b=1,a=2]")),
        "minecraft:stone[a=2,b=1]"
    );

    auto const airNbt = encodeCanonicalBlockNbt("minecraft:air");
    ASSERT_GT(airNbt.size(), 1u);
    EXPECT_TRUE(decodeCanonicalBlockFromNbt("").empty());
    EXPECT_TRUE(decodeCanonicalBlockFromNbt(std::string_view(airNbt).substr(0, airNbt.size() - 1u)).empty());

    // CompoundTag with empty "states" and missing "name".
    std::string const missingNameNbt = {
        '\x0a', '\x00', '\x00',
        '\x0a', '\x06', '\x00', 's', 't', 'a', 't', 'e', 's',
        '\x00',
        '\x00',
    };
    EXPECT_TRUE(decodeCanonicalBlockFromNbt(missingNameNbt).empty());
}

TEST(BlockOverridePolicyTest, LocalBlockOverrideListenerSuppressesInternalWritesAndDeliversOutsideGuard) {
    struct ScopedListenerReset {
        ~ScopedListenerReset() { setLocalBlockOverrideListener({}); }
    } resetGuard;

    std::vector<model::BlockOverrideEntry> captured;
    setLocalBlockOverrideListener([&captured](model::BlockOverrideEntry entry) {
        captured.push_back(std::move(entry));
    });

    {
        ScopedInternalBlockWriteGuard internal;
        notifyLocalBlockOverride({.dim = 0, .x = 1, .y = 64, .z = 2, .layer = 0u, .canonical = "minecraft:stone"});
    }
    EXPECT_TRUE(captured.empty());

    notifyLocalBlockOverride({.dim = 0, .x = 1, .y = 64, .z = 2, .layer = 0u, .canonical = ""});
    EXPECT_TRUE(captured.empty());

    notifyLocalBlockOverride({.dim = 0, .x = 3, .y = 65, .z = -4, .layer = 1u, .canonical = "minecraft:water"});
    ASSERT_EQ(captured.size(), 1u);
    EXPECT_EQ(captured[0].dim, 0);
    EXPECT_EQ(captured[0].x, 3);
    EXPECT_EQ(captured[0].y, 65);
    EXPECT_EQ(captured[0].z, -4);
    EXPECT_EQ(captured[0].layer, 1u);
    EXPECT_EQ(captured[0].canonical, "minecraft:water");
}

TEST(WorldDriverTest, ReapplyBlockOverridesFiltersByDimAndWorksInSameVersionMode) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, false); // SameProtocol (mCrossVersionMode == false)
    auto const guard = game::client::sessionState(gameTest.ctx).guard;

    model::BlockOverrideSet overrides;
    overrides.set({.dim = guard.dimensionId, .x = 10, .y = 70, .z = -5, .layer = 0u, .canonical = "minecraft:air"});
    overrides.set(
        {.dim = guard.dimensionId + 1, .x = 11, .y = 70, .z = -5, .layer = 0u, .canonical = "minecraft:stone"}
    );
    overrides.set({.dim = guard.dimensionId, .x = 12, .y = 70, .z = -5, .layer = 0u, .canonical = ""});
    driver.setBlockOverrides(overrides);

    driver.reapplyBlockOverrides();
    auto blocks = fake::tracePersistentBlocks(gameTest.ctx);
    ASSERT_EQ(blocks.size(), 1u);
    EXPECT_EQ(blocks[0].x, 10);
    EXPECT_EQ(blocks[0].y, 70);
    EXPECT_EQ(blocks[0].z, -5);
    EXPECT_EQ(blocks[0].layer, 0u);
    EXPECT_EQ(blocks[0].blockNbt, encodeCanonicalBlockNbt("minecraft:air"));

    // Same revision & guard without force must not re-apply.
    driver.reapplyBlockOverrides(false);
    EXPECT_EQ(fake::tracePersistentBlocks(gameTest.ctx).size(), 1u);

    // Force re-applies immediately even when revision is unchanged.
    driver.reapplyBlockOverrides(true);
    EXPECT_EQ(fake::tracePersistentBlocks(gameTest.ctx).size(), 2u);
}

TEST(PacketStreamerTest, PumpOnGameThreadDrainsMultipleBatchesUnderDeadlineAndHonorsExpiry) {
    ReplayTestContext gameTest;
    PacketStreamer    streamer(gameTest.ctx);
    auto const        guard = game::client::sessionState(gameTest.ctx).guard;
    auto const        proto = game::system::protocolVersion(gameTest.ctx);

    auto encodeBlock = [proto](int32_t x) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        if (proto >= kSignedUpdateBlockYProtocolVersion) {
            buf.writeVarInt(64);
        } else {
            buf.writeUnsignedVarInt(64u);
        }
        buf.writeVarInt(0);
        buf.writeUnsignedVarInt(55u);
        buf.writeUnsignedVarInt(3u);
        buf.writeUnsignedVarInt(0u);
        return std::string(buf.view());
    };

    std::size_t const total = PacketStreamer::kDefaultMaxNormalBatch * 2u + 5u;
    streamer.beginExternalStream();
    for (std::size_t i = 0; i < total; ++i) {
        ASSERT_TRUE(streamer.enqueueTrackedPacket(PacketIds::UpdateBlock, encodeBlock(static_cast<int32_t>(i))));
    }

    auto const expired = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
    streamer.pumpOnGameThread(guard, true, expired);
    EXPECT_EQ(streamer.pendingNormalCount(), total);
    EXPECT_EQ(streamer.injectedOkCount(), 0u);

    // Without a deadline, a single call still drains at most one batch.
    streamer.pumpOnGameThread(guard, true);
    EXPECT_EQ(streamer.pendingNormalCount(), total - PacketStreamer::kDefaultMaxNormalBatch);
    EXPECT_EQ(streamer.injectedOkCount(), PacketStreamer::kDefaultMaxNormalBatch);

    auto const future = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    streamer.pumpOnGameThread(guard, true, future);
    EXPECT_EQ(streamer.pendingNormalCount(), 0u);
    EXPECT_EQ(streamer.injectedOkCount(), total);
}

TEST(ChunkInjectionQueueTest, InteractiveSeekDeadlineUncapsDrainAndRespectsExpiry) {
    auto makeBatch = [](int count) {
        std::vector<ChunkPacket> packets;
        packets.reserve(static_cast<std::size_t>(count));
        for (int i = 0; i < count; ++i) {
            auto const encoded = protocol::encodePersistentChunkPackets(makeTerrainColumn(i));
            packets.push_back({PacketIds::FullChunkData, encoded.levelChunkPayload});
        }
        return packets;
    };

    int                dispatched = 0;
    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [&](uint16_t, std::string_view) {
        ++dispatched;
        return true;
    };
    hooks.applySubChunk        = [](std::string_view) { return SubChunkApplyResult::Applied; };
    hooks.notifySubChunkLoaded = [](int32_t, int32_t, int32_t, int8_t) { return true; };
    hooks.markChunkDirty       = [](int32_t, int32_t, int32_t) { return true; };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    constexpr int kCount = 40;

    // Normal playback (no deadline, !exportSeek, !mBulk) still caps at 32 packets per drain.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeBatch(kCount), false));
        dispatched = 0;
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
        EXPECT_EQ(dispatched, 32);
        EXPECT_EQ(queue.pendingPacketCount(), static_cast<std::size_t>(kCount - 32));
    }

    // Already-expired deadline stops promptly without dispatching.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeBatch(kCount), false));
        dispatched = 0;
        EXPECT_EQ(queue.drain(kNowNs, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
        EXPECT_EQ(dispatched, 0);
        EXPECT_EQ(queue.pendingPacketCount(), static_cast<std::size_t>(kCount));
    }

    // Interactive seek with a future deadline drains all > 32 packets in a single call.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeBatch(kCount), false));
        dispatched = 0;
        auto const futureNs = kNowNs + 5'000'000'000LL;
        EXPECT_EQ(queue.drain(futureNs, false, kNowNs, hooks), ChunkDrainStatus::Completed);
        EXPECT_EQ(dispatched, kCount);
        EXPECT_EQ(queue.pendingPacketCount(), 0u);
    }
}

TEST(ChunkInjectionQueueTest, SubChunkBusyRetriesWithoutDroppingOrFailing) {
    auto const encoded = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
    std::vector<std::string> seenPayloads;
    std::vector<int8_t>      notified;
    int                      applyCalls = 0;
    int                      dirtyCalls = 0;

    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [&](std::string_view payload) {
        seenPayloads.emplace_back(payload);
        return ++applyCalls == 1 ? SubChunkApplyResult::Busy : SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int32_t, int32_t, int32_t, int8_t y) {
        notified.push_back(y);
        return true;
    };
    hooks.markChunkDirty       = [&](int32_t, int32_t, int32_t) {
        ++dirtyCalls;
        return true;
    };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(
        0,
        {{PacketIds::FullChunkData, encoded.levelChunkPayload}, {PacketIds::SubChunkPacket, encoded.subChunkPayload}},
        false
    ));

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(applyCalls, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    EXPECT_EQ(queue.pendingColumnCount(), 1u);
    EXPECT_TRUE(notified.empty());
    EXPECT_EQ(dirtyCalls, 0);

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 10'000'000LL, hooks), ChunkDrainStatus::Completed);
    EXPECT_EQ(applyCalls, 2);
    ASSERT_EQ(seenPayloads.size(), 2u);
    EXPECT_EQ(seenPayloads[0], encoded.subChunkPayload);
    EXPECT_EQ(seenPayloads[1], encoded.subChunkPayload);
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_EQ(queue.pendingColumnCount(), 0u);
    EXPECT_TRUE(queue.isSettled());
    EXPECT_EQ(notified.size(), 1u);
    EXPECT_EQ(dirtyCalls, 1);
}

TEST(ChunkInjectionQueueTest, SubChunkBusyPreservesPendingAndLeaseWithoutDuplicateApply) {
    auto col0 = makeTerrainColumn(0);
    col0.subChunks = {{.offsetY = 0, .serializedSubChunk = "sec0"}};
    auto col1 = makeTerrainColumn(0);
    col1.subChunks = {{.offsetY = 1, .serializedSubChunk = "sec1"}};
    auto const encoded0 = protocol::encodePersistentChunkPackets(col0);
    auto const encoded1 = protocol::encodePersistentChunkPackets(col1);

    int                 firstCalls  = 0;
    int                 secondCalls = 0;
    int                 dirtyCalls  = 0;
    std::vector<int8_t> notified;

    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [&](std::string_view payload) {
        if (payload == encoded0.subChunkPayload) {
            ++firstCalls;
            return SubChunkApplyResult::Applied;
        }
        ++secondCalls;
        return secondCalls == 1 ? SubChunkApplyResult::Busy : SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int32_t, int32_t, int32_t, int8_t y) {
        notified.push_back(y);
        return true;
    };
    hooks.markChunkDirty       = [&](int32_t, int32_t, int32_t) {
        ++dirtyCalls;
        return true;
    };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(
        0,
        {
            {PacketIds::FullChunkData, encoded0.levelChunkPayload},
            {PacketIds::SubChunkPacket, encoded0.subChunkPayload},
            {PacketIds::SubChunkPacket, encoded1.subChunkPayload},
        },
        false
    ));

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(firstCalls, 1);
    EXPECT_EQ(secondCalls, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    EXPECT_EQ(queue.pendingColumnCount(), 1u);
    EXPECT_TRUE(notified.empty());
    EXPECT_EQ(dirtyCalls, 0);

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 10'000'000LL, hooks), ChunkDrainStatus::Completed);
    EXPECT_EQ(firstCalls, 1);
    EXPECT_EQ(secondCalls, 2);
    ASSERT_EQ(notified.size(), 2u);
    EXPECT_EQ(notified[0], static_cast<int8_t>(col0.minimumSubChunkY));
    EXPECT_EQ(notified[1], static_cast<int8_t>(col1.minimumSubChunkY + 1));
    EXPECT_EQ(dirtyCalls, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_EQ(queue.pendingColumnCount(), 0u);
    EXPECT_TRUE(queue.isSettled());
}

TEST(ChunkInjectionQueueTest, SubChunkBusyTimesOutMonotonicallyAfterWaitLimit) {
    auto const encoded = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
    int applyCalls = 0;

    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [&](std::string_view) {
        ++applyCalls;
        return SubChunkApplyResult::Busy;
    };
    hooks.notifySubChunkLoaded = [](int32_t, int32_t, int32_t, int8_t) { return true; };
    hooks.markChunkDirty       = [](int32_t, int32_t, int32_t) { return true; };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    constexpr int64_t kWaitLimitNs = 30'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(
        0,
        {{PacketIds::FullChunkData, encoded.levelChunkPayload}, {PacketIds::SubChunkPacket, encoded.subChunkPayload}},
        false
    ));

    // Repeated Busy while isColumnReady returns true must not reset the first busy timestamp.
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(applyCalls, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + kWaitLimitNs / 2, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(applyCalls, 2);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    EXPECT_EQ(queue.pendingColumnCount(), 1u);

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + kWaitLimitNs - 1, hooks), ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(queue.pendingPacketCount(), 1u);
    int const callsBeforeTimeout = applyCalls;

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + kWaitLimitNs, hooks), ChunkDrainStatus::Failed);
    EXPECT_EQ(applyCalls, callsBeforeTimeout);
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_TRUE(queue.isSettled());
}

TEST(ChunkInjectionQueueTest, ColumnReadyAtWaitLimitCompletesOnSameDrain) {
    auto const encoded = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
    bool ready = false;
    ChunkDispatchHooks hooks;
    hooks.isColumnReady  = [&](int32_t, int32_t, int32_t) { return ready; };
    hooks.dispatchPacket = [](uint16_t, std::string_view) { return true; };
    hooks.markChunkDirty = [](int32_t, int32_t, int32_t) { return true; };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    constexpr int64_t kWaitLimitNs = 30'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(0, {{PacketIds::FullChunkData, encoded.levelChunkPayload}}, false));
    ASSERT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::StreamingContinue);
    ASSERT_EQ(queue.pendingColumnCount(), 1u);

    ready = true;
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + kWaitLimitNs, hooks), ChunkDrainStatus::Completed);
    EXPECT_TRUE(queue.isSettled());
}

TEST(ChunkInjectionQueueTest, SubChunkFailedCancelsImmediately) {
    auto const encoded = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
    int applyCalls = 0;

    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [&](std::string_view) {
        ++applyCalls;
        return SubChunkApplyResult::Failed;
    };
    hooks.notifySubChunkLoaded = [](int32_t, int32_t, int32_t, int8_t) { return true; };
    hooks.markChunkDirty       = [](int32_t, int32_t, int32_t) { return true; };

    constexpr int64_t kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(
        0,
        {{PacketIds::FullChunkData, encoded.levelChunkPayload}, {PacketIds::SubChunkPacket, encoded.subChunkPayload}},
        false
    ));

    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::Failed);
    EXPECT_EQ(applyCalls, 1);
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_EQ(queue.pendingColumnCount(), 0u);
    EXPECT_TRUE(queue.isSettled());
}

TEST(ChunkInjectionQueueTest, SnapshotReusesUnchangedColumnsAndFinishesCleanly) {
    auto makeSnapshot = []() {
        auto const col0 = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
        auto const col1 = protocol::encodePersistentChunkPackets(makeTerrainColumn(1));
        return std::vector<ChunkPacket>{
            {PacketIds::FullChunkData, col0.levelChunkPayload},
            {PacketIds::FullChunkData, col1.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0.subChunkPayload},
            {PacketIds::SubChunkPacket, col1.subChunkPayload},
        };
    };

    int                dispatched = 0;
    int                applied    = 0;
    int                notified   = 0;
    int                marked     = 0;
    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [&](uint16_t, std::string_view) {
        ++dispatched;
        return true;
    };
    hooks.applySubChunk        = [&](std::string_view) {
        ++applied;
        return SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int32_t, int32_t, int32_t, int8_t) {
        ++notified;
        return true;
    };
    hooks.markChunkDirty       = [&](int32_t, int32_t, int32_t) {
        ++marked;
        return true;
    };

    constexpr int64_t   kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(0, makeSnapshot(), true));
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(dispatched, 2);
    EXPECT_EQ(applied, 2);
    EXPECT_EQ(notified, 2);
    EXPECT_EQ(marked, 2);

    dispatched = applied = notified = marked = 0;
    ASSERT_TRUE(queue.enqueue(0, makeSnapshot(), true));
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_EQ(queue.pendingColumnCount(), 0u);
    EXPECT_FALSE(queue.holdsReplay());
    EXPECT_TRUE(queue.isSettled());
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 1, hooks), ChunkDrainStatus::Idle);
    EXPECT_EQ(dispatched, 0);
    EXPECT_EQ(applied, 0);
    EXPECT_EQ(notified, 0);
    EXPECT_EQ(marked, 0);
}

TEST(ChunkInjectionQueueTest, SnapshotReinjectsChangedAndRemovedColumnsWithoutTouchingUnchanged) {
    auto const col0Spec = makeTerrainColumn(0);
    auto const col1Spec = makeTerrainColumn(1);
    auto       col1Mod  = col1Spec;
    col1Mod.subChunks[0].serializedSubChunk = "changed";

    auto const col0Enc    = protocol::encodePersistentChunkPackets(col0Spec);
    auto const col1Enc    = protocol::encodePersistentChunkPackets(col1Spec);
    auto const col1ModEnc = protocol::encodePersistentChunkPackets(col1Mod);

    std::vector<int32_t> notifiedCols;
    std::vector<int32_t> dirtyCols;
    int                  dispatched = 0;
    int                  applied    = 0;
    ChunkDispatchHooks   hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [&](uint16_t, std::string_view) {
        ++dispatched;
        return true;
    };
    hooks.applySubChunk        = [&](std::string_view) {
        ++applied;
        return SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int32_t, int32_t x, int32_t, int8_t) {
        notifiedCols.push_back(x);
        return true;
    };
    hooks.markChunkDirty       = [&](int32_t, int32_t x, int32_t) {
        dirtyCols.push_back(x);
        return true;
    };

    constexpr int64_t   kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(
        0,
        {
            {PacketIds::FullChunkData, col0Enc.levelChunkPayload},
            {PacketIds::FullChunkData, col1Enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0Enc.subChunkPayload},
            {PacketIds::SubChunkPacket, col1Enc.subChunkPayload},
        },
        true
    ));
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);

    dispatched = applied = 0;
    notifiedCols.clear();
    dirtyCols.clear();
    ASSERT_TRUE(queue.enqueue(
        0,
        {
            {PacketIds::FullChunkData, col0Enc.levelChunkPayload},
            {PacketIds::FullChunkData, col1ModEnc.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0Enc.subChunkPayload},
            {PacketIds::SubChunkPacket, col1ModEnc.subChunkPayload},
        },
        true
    ));
    EXPECT_EQ(queue.pendingPacketCount(), 2u);
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 1, hooks), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(dispatched, 1);
    EXPECT_EQ(applied, 1);
    EXPECT_EQ(notifiedCols, (std::vector<int32_t>{1}));
    EXPECT_EQ(dirtyCols, (std::vector<int32_t>{1}));

    // Removing column 1 keeps unchanged column 0 intact and drops column 1 cache.
    ASSERT_TRUE(queue.enqueue(
        0,
        {
            {PacketIds::FullChunkData, col0Enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0Enc.subChunkPayload},
        },
        true
    ));
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_TRUE(queue.isSettled());
    EXPECT_FALSE(queue.holdsReplay());
    EXPECT_TRUE(queue.canReload(0, 0, -7, 0));
    EXPECT_FALSE(queue.canReload(0, 1, -7, 0));
}

TEST(ChunkInjectionQueueTest, CancelInvalidateAndDimensionSwitchClearSnapshotReuse) {
    auto const col0Spec = makeTerrainColumn(0);
    auto       col0Dim1 = col0Spec;
    col0Dim1.dimensionId = 1;
    auto       col0Mut   = col0Spec;
    col0Mut.subChunks[0].serializedSubChunk = "streamed";

    auto const col0Enc     = protocol::encodePersistentChunkPackets(col0Spec);
    auto const col0Dim1Enc = protocol::encodePersistentChunkPackets(col0Dim1);
    auto const col0MutEnc  = protocol::encodePersistentChunkPackets(col0Mut);

    auto makeCol0Batch = [&](protocol::EncodedPersistentChunkPackets const& enc) {
        return std::vector<ChunkPacket>{
            {PacketIds::FullChunkData, enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, enc.subChunkPayload},
        };
    };

    bool               returnBusy = false;
    ChunkDispatchHooks hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [&](std::string_view) {
        return returnBusy ? SubChunkApplyResult::Busy : SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [](int32_t, int32_t, int32_t, int8_t) { return true; };
    hooks.markChunkDirty       = [](int32_t, int32_t, int32_t) { return true; };

    constexpr int64_t kNowNs = 1'000'000'000LL;

    // cancel() invalidates reuse.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        queue.cancel();
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }

    // resetWorldState() invalidates reuse.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        queue.resetWorldState();
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }

    // invalidateReceipt() disqualifies column from reuse.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        EXPECT_TRUE(queue.invalidateReceipt(0, 0, -7, 0));
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }

    // Dimension switch clears reuse cache.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        ASSERT_TRUE(queue.enqueue(1, makeCol0Batch(col0Dim1Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 1, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }

    // Streaming non-snapshot update disqualifies mutated column from reuse.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        ASSERT_TRUE(queue.enqueue(0, {{PacketIds::SubChunkPacket, col0MutEnc.subChunkPayload}}, false));
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }

    // Partial/incomplete column is never reused.
    {
        ChunkInjectionQueue queue;
        returnBusy = true;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::HoldsReplay);
        returnBusy = false;
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }
}

TEST(ChunkInjectionQueueTest, CancelPendingForSnapshotPreservesOnlySettledColumns) {
    auto const col0Spec = makeTerrainColumn(0);
    auto const col1Spec = makeTerrainColumn(1);
    auto       col0Dim1 = col0Spec;
    col0Dim1.dimensionId = 1;

    auto const col0Enc     = protocol::encodePersistentChunkPackets(col0Spec);
    auto const col1Enc     = protocol::encodePersistentChunkPackets(col1Spec);
    auto const col0Dim1Enc = protocol::encodePersistentChunkPackets(col0Dim1);

    auto makeTwoColSnapshot = [&]() {
        return std::vector<ChunkPacket>{
            {PacketIds::FullChunkData, col0Enc.levelChunkPayload},
            {PacketIds::FullChunkData, col1Enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0Enc.subChunkPayload},
            {PacketIds::SubChunkPacket, col1Enc.subChunkPayload},
        };
    };
    auto makeCol0Batch = [](auto const& enc) {
        return std::vector<ChunkPacket>{
            {PacketIds::FullChunkData, enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, enc.subChunkPayload},
        };
    };

    bool                 col1Ready  = false;
    int                  dispatched = 0;
    int                  applied    = 0;
    std::vector<int32_t> notifiedCols;
    std::vector<int32_t> dirtyCols;
    ChunkDispatchHooks   hooks;
    hooks.isColumnReady = [&](int32_t, int32_t x, int32_t) { return x == 0 || col1Ready; };
    hooks.dispatchPacket = [&](uint16_t, std::string_view) {
        ++dispatched;
        return true;
    };
    hooks.applySubChunk = [&](std::string_view) {
        ++applied;
        return SubChunkApplyResult::Applied;
    };
    hooks.notifySubChunkLoaded = [&](int32_t, int32_t x, int32_t, int8_t) {
        notifiedCols.push_back(x);
        return true;
    };
    hooks.markChunkDirty = [&](int32_t, int32_t x, int32_t) {
        dirtyCols.push_back(x);
        return true;
    };

    constexpr int64_t kNowNs = 1'000'000'000LL;

    // Settled col0 is preserved while partially applied col1 is cleared and re-injected.
    {
        ChunkInjectionQueue queue;
        ASSERT_TRUE(queue.enqueue(0, makeTwoColSnapshot(), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::HoldsReplay);
        EXPECT_EQ(dirtyCols, (std::vector<int32_t>{0}));

        queue.cancelPendingForSnapshot();
        EXPECT_EQ(queue.pendingPacketCount(), 0u);
        EXPECT_EQ(queue.pendingColumnCount(), 0u);
        EXPECT_FALSE(queue.holdsReplay());
        EXPECT_TRUE(queue.isSettled());

        dispatched = applied = 0;
        notifiedCols.clear();
        dirtyCols.clear();
        col1Ready = true;
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 1, hooks), ChunkDrainStatus::Idle);
        EXPECT_EQ(dispatched, 0);
        EXPECT_EQ(applied, 0);

        ASSERT_TRUE(queue.enqueue(0, makeTwoColSnapshot(), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 2, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        EXPECT_EQ(dispatched, 1);
        EXPECT_EQ(applied, 1);
        EXPECT_EQ(notifiedCols, (std::vector<int32_t>{1}));
        EXPECT_EQ(dirtyCols, (std::vector<int32_t>{1}));

        // Dimension switch after cancelPendingForSnapshot() still clears reuse cache.
        queue.cancelPendingForSnapshot();
        ASSERT_TRUE(queue.enqueue(1, makeCol0Batch(col0Dim1Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 3, hooks), ChunkDrainStatus::CompletedYieldOneTick);
        ASSERT_TRUE(queue.enqueue(0, makeTwoColSnapshot(), true));
        EXPECT_EQ(queue.pendingPacketCount(), 4u);
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 4, hooks), ChunkDrainStatus::CompletedYieldOneTick);

        // Full cancel() still invalidates settled columns.
        queue.cancel();
        ASSERT_TRUE(queue.enqueue(0, makeTwoColSnapshot(), true));
        EXPECT_EQ(queue.pendingPacketCount(), 4u);
    }

    // Landing-only (not yet marked dirty) column is never reused after cancelPendingForSnapshot().
    {
        ChunkInjectionQueue queue;
        col1Ready = true;
        queue.setSeekBulkCatchUp(true);
        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::Completed);
        EXPECT_FALSE(queue.isSettled());

        queue.cancelPendingForSnapshot();
        EXPECT_TRUE(queue.isSettled());
        queue.setSeekBulkCatchUp(false);

        ASSERT_TRUE(queue.enqueue(0, makeCol0Batch(col0Enc), true));
        EXPECT_EQ(queue.pendingPacketCount(), 2u);
    }
}

TEST(ChunkInjectionQueueTest, InvalidateColumnForcesReinjectionAndPreservesSiblings) {
    auto const col0Enc = protocol::encodePersistentChunkPackets(makeTerrainColumn(0));
    auto const col1Enc = protocol::encodePersistentChunkPackets(makeTerrainColumn(1));
    auto const col2Enc = protocol::encodePersistentChunkPackets(makeTerrainColumn(2));

    auto makeBatch = [&]() {
        return std::vector<ChunkPacket>{
            {PacketIds::FullChunkData, col0Enc.levelChunkPayload},
            {PacketIds::FullChunkData, col1Enc.levelChunkPayload},
            {PacketIds::FullChunkData, col2Enc.levelChunkPayload},
            {PacketIds::SubChunkPacket, col0Enc.subChunkPayload},
            {PacketIds::SubChunkPacket, col1Enc.subChunkPayload},
            {PacketIds::SubChunkPacket, col2Enc.subChunkPayload},
        };
    };

    std::vector<int32_t> dirtyCols;
    ChunkDispatchHooks   hooks;
    hooks.isColumnReady        = [](int32_t, int32_t, int32_t) { return true; };
    hooks.dispatchPacket       = [](uint16_t, std::string_view) { return true; };
    hooks.applySubChunk        = [](std::string_view) { return SubChunkApplyResult::Applied; };
    hooks.notifySubChunkLoaded = [](int32_t, int32_t, int32_t, int8_t) { return true; };
    hooks.markChunkDirty       = [&](int32_t, int32_t x, int32_t) {
        dirtyCols.push_back(x);
        return true;
    };

    constexpr int64_t   kNowNs = 1'000'000'000LL;
    ChunkInjectionQueue queue;
    ASSERT_TRUE(queue.enqueue(0, makeBatch(), true));
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs, hooks), ChunkDrainStatus::CompletedYieldOneTick);

    // Invalidating one column re-injects only that column and keeps siblings reused.
    dirtyCols.clear();
    queue.invalidateColumn(0, 1, -7);
    ASSERT_TRUE(queue.enqueue(0, makeBatch(), true));
    EXPECT_EQ(queue.pendingPacketCount(), 2u);
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 1, hooks), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(dirtyCols, (std::vector<int32_t>{1}));

    // Once re-injected, the dirty mark is cleared and the next identical snapshot reuses all columns.
    ASSERT_TRUE(queue.enqueue(0, makeBatch(), true));
    EXPECT_EQ(queue.pendingPacketCount(), 0u);
    EXPECT_TRUE(queue.isSettled());

    // Dirty marks survive cancelPendingForSnapshot() and reset on full cancel().
    dirtyCols.clear();
    queue.invalidateColumn(0, 2, -7);
    queue.cancelPendingForSnapshot();
    ASSERT_TRUE(queue.enqueue(0, makeBatch(), true));
    EXPECT_EQ(queue.pendingPacketCount(), 2u);
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 2, hooks), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(dirtyCols, (std::vector<int32_t>{2}));

    // Residency predicate returning false disqualifies only the non-resident column.
    dirtyCols.clear();
    ASSERT_TRUE(queue.enqueue(
        0,
        makeBatch(),
        true,
        [](int32_t, int32_t x, int32_t) { return x != 0; }
    ));
    EXPECT_EQ(queue.pendingPacketCount(), 2u);
    EXPECT_EQ(queue.drain(std::nullopt, false, kNowNs + 3, hooks), ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(dirtyCols, (std::vector<int32_t>{0}));

    // Full cancel() clears both applied signatures and dirty marks.
    queue.invalidateColumn(0, 1, -7);
    queue.cancel();
    ASSERT_TRUE(queue.enqueue(0, makeBatch(), true));
    EXPECT_EQ(queue.pendingPacketCount(), 6u);
}

TEST(WorldDriverTest, BlockEditPacketsAndTileEventNeighborsForceSnapshotReinjection) {
    ReplayTestContext gameTest;
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver, false);

    auto makeCol = [](int32_t x, int32_t z) {
        return protocol::encodePersistentChunkPackets(
            format::PersistentChunkColumn{
                .chunkX           = x,
                .chunkZ           = z,
                .dimensionId      = 0,
                .biomesAndBorders = "bio",
                .subChunks        = {{.serializedSubChunk = "data"}},
            }
        );
    };

    std::vector<std::pair<int32_t, int32_t>> const coords = {
        {0, 0}, {-1, 0}, {1, 0}, {0, -1}, {0, 1}, {3, 3},
    };
    std::vector<protocol::EncodedPersistentChunkPackets> encoded;
    for (auto const& [x, z] : coords) {
        loadColumn(gameTest.ctx, x, z);
        encoded.push_back(makeCol(x, z));
    }

    auto applySnapshot = [&]() {
        auto const prevLevelCount = fake::actions(gameTest.ctx).levelChunks.size();
        PlaybackSnapshotContext ctx{};
        ctx.dimensionId = 0;
        driver.beginSnapshot(0, ctx);
        for (auto const& col : encoded) {
            driver.injectGamePacket(PacketIds::FullChunkData, col.levelChunkPayload);
            driver.injectGamePacket(PacketIds::SubChunkPacket, col.subChunkPayload);
        }
        driver.endSnapshot(0);
        drainWorld(driver);

        std::vector<std::pair<int32_t, int32_t>> reinjected;
        auto const& levels = fake::actions(gameTest.ctx).levelChunks;
        for (std::size_t i = prevLevelCount; i < levels.size(); ++i) {
            auto const parsed = protocol::parseLevelChunkPacket(levels[i]);
            EXPECT_TRUE(parsed.has_value());
            if (parsed) reinjected.emplace_back(parsed->chunkX, parsed->chunkZ);
        }
        std::sort(reinjected.begin(), reinjected.end());
        return reinjected;
    };

    auto encodeUpdateBlock = [](int32_t x, int32_t y, int32_t z, bool synced) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        buf.writeVarInt(y);
        buf.writeVarInt(z);
        buf.writeUnsignedVarInt(1u);
        buf.writeUnsignedVarInt(3u);
        buf.writeUnsignedVarInt(0u);
        if (synced) {
            buf.writeUnsignedVarInt(0u);
            buf.writeUnsignedVarInt(0u);
        }
        return std::move(buf.mBuffer);
    };

    auto encodeUpdateSubChunkBlocks = [](int32_t ox, int32_t oy, int32_t oz, int32_t bx, int32_t by, int32_t bz) {
        ByteBuffer buf;
        buf.writeVarInt(ox);
        buf.writeVarInt(oy);
        buf.writeVarInt(oz);
        buf.writeUnsignedVarInt(1u); // standard layer count
        buf.writeVarInt(bx);
        buf.writeVarInt(by);
        buf.writeVarInt(bz);
        buf.writeUnsignedVarInt(1u); // runtimeId
        buf.writeUnsignedVarInt(3u); // flags
        buf.writeUnsignedVarInt(0u); // actorUniqueId
        buf.writeUnsignedVarInt(0u); // transition
        buf.writeUnsignedVarInt(0u); // extra layer count
        return std::move(buf.mBuffer);
    };

    auto encodeBlockActorData = [](int32_t x, int32_t y, int32_t z) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        buf.writeVarInt(y);
        buf.writeVarInt(z);
        return std::move(buf.mBuffer);
    };

    auto encodeTileEvent = [](int32_t x, int32_t y, int32_t z) {
        ByteBuffer buf;
        buf.writeVarInt(x);
        buf.writeVarInt(y);
        buf.writeVarInt(z);
        buf.writeVarInt(1);
        buf.writeVarInt(1);
        return std::move(buf.mBuffer);
    };

    // Initial snapshot injects all 6 columns; second identical snapshot reuses all 6.
    EXPECT_EQ(applySnapshot().size(), 6u);
    EXPECT_TRUE(applySnapshot().empty());

    // UpdateBlock invalidates only the edited column (0, 0).
    driver.injectGamePacket(PacketIds::UpdateBlock, encodeUpdateBlock(2, 64, 3, false));
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{0, 0}}));

    // UpdateBlockSynced invalidates only the edited column (0, 0).
    driver.injectGamePacket(PacketIds::UpdateBlockSynced, encodeUpdateBlock(4, 64, 5, true));
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{0, 0}}));

    // BlockActorData invalidates only the edited column (0, 0).
    driver.injectGamePacket(PacketIds::BlockActorData, encodeBlockActorData(1, 64, 1));
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{0, 0}}));

    // UpdateSubChunkBlocks invalidates both origin column (0, 0) and edited entry column (-1, 0).
    driver.injectGamePacket(
        PacketIds::UpdateSubChunkBlocks, encodeUpdateSubChunkBlocks(0, 64, 0, -1, 64, 0)
    );
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{-1, 0}, {0, 0}}));

    // TileEvent invalidates center (0, 0) AND its 4 cardinal neighbors while reusing unmodified sibling (3, 3).
    driver.injectGamePacket(PacketIds::TileEvent, encodeTileEvent(5, 64, 5));
    drainWorld(driver);
    EXPECT_EQ(
        applySnapshot(),
        (std::vector<std::pair<int32_t, int32_t>>{{-1, 0}, {0, -1}, {0, 0}, {0, 1}, {1, 0}})
    );

    // Unmodified sibling remains reusable on subsequent identical snapshot.
    EXPECT_TRUE(applySnapshot().empty());
}

TEST(WorldDriverTest, CrossVersionDroppedBlockEditAndPersistentUpdatesInvalidateSnapshotColumns) {
    ReplayTestContext gameTest;
    WorldDriver driver(gameTest.ctx);
    joinWorld(driver, true);

    auto makeCol = [](int32_t x, int32_t z) {
        return protocol::encodePersistentChunkPackets(
            format::PersistentChunkColumn{
                .chunkX           = x,
                .chunkZ           = z,
                .dimensionId      = 0,
                .biomesAndBorders = "bio",
                .subChunks        = {{.serializedSubChunk = "data"}},
            }
        );
    };

    loadColumn(gameTest.ctx, 0, 0);
    loadColumn(gameTest.ctx, 1, 0);
    auto const col0 = makeCol(0, 0);
    auto const col1 = makeCol(1, 0);

    auto applySnapshot = [&]() {
        auto const prevLevelCount = fake::actions(gameTest.ctx).levelChunks.size();
        PlaybackSnapshotContext ctx{};
        ctx.dimensionId = 0;
        driver.beginSnapshot(0, ctx);
        driver.injectGamePacket(PacketIds::FullChunkData, col0.levelChunkPayload);
        driver.injectGamePacket(PacketIds::SubChunkPacket, col0.subChunkPayload);
        driver.injectGamePacket(PacketIds::FullChunkData, col1.levelChunkPayload);
        driver.injectGamePacket(PacketIds::SubChunkPacket, col1.subChunkPayload);
        driver.endSnapshot(0);
        drainWorld(driver);

        std::vector<std::pair<int32_t, int32_t>> reinjected;
        auto const& levels = fake::actions(gameTest.ctx).levelChunks;
        for (std::size_t i = prevLevelCount; i < levels.size(); ++i) {
            auto const parsed = protocol::parseLevelChunkPacket(levels[i]);
            EXPECT_TRUE(parsed.has_value());
            if (parsed) reinjected.emplace_back(parsed->chunkX, parsed->chunkZ);
        }
        std::sort(reinjected.begin(), reinjected.end());
        return reinjected;
    };

    EXPECT_EQ(applySnapshot().size(), 2u);
    EXPECT_TRUE(applySnapshot().empty());

    // Cross-version UpdateBlock dropped by PacketStreamer still invalidates col (0, 0).
    ByteBuffer dropBlock;
    dropBlock.writeVarInt(3);
    dropBlock.writeVarInt(64);
    dropBlock.writeVarInt(4);
    dropBlock.writeUnsignedVarInt(1u);
    dropBlock.writeUnsignedVarInt(3u);
    dropBlock.writeUnsignedVarInt(0u);
    driver.injectGamePacket(PacketIds::UpdateBlock, dropBlock.mBuffer);
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{0, 0}}));

    // Persistent block update on col (1, 0) forces re-injection of col (1, 0) only.
    driver.applyPersistentBlockUpdates(
        format::PersistentBlockUpdates{
            .dimensionId = 0,
            .entries     = {{16, 64, 0, 0u, "nbt"}},
        }
    );
    drainWorld(driver);
    EXPECT_EQ(applySnapshot(), (std::vector<std::pair<int32_t, int32_t>>{{1, 0}}));
}

TEST(WorldDriverTest, TelemetryReportsInitialAndUpdatedCountersReadOnly) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, true);

    auto const initial = driver.telemetry();
    EXPECT_EQ(initial.currentTick, 0);
    EXPECT_EQ(initial.totalTicks, 0);
    EXPECT_FLOAT_EQ(initial.playbackSpeed, 1.0f);
    EXPECT_FALSE(initial.paused);
    EXPECT_FALSE(initial.bulkSeekMode);
    EXPECT_FALSE(initial.inSnapshot);
    EXPECT_FALSE(initial.seekDrainActive);
    EXPECT_EQ(initial.seekTargetTick, -1);
    EXPECT_FALSE(initial.sessionFailed);
    EXPECT_FALSE(initial.waitingForScreenClose);
    EXPECT_TRUE(initial.replaySettled);
    EXPECT_FALSE(initial.chunkInjectionHoldsReplay);
    EXPECT_EQ(initial.droppedPackets, 0u);
    EXPECT_EQ(initial.droppedFrames, 0u);
    EXPECT_EQ(initial.droppedBlocks, 0u);
    EXPECT_EQ(initial.droppedItems, 0u);
    EXPECT_EQ(initial.pendingPersistentOps, 0u);
    EXPECT_EQ(initial.deferredOverrides, 0u);
    EXPECT_EQ(initial.blockOverrideRetries, 0u);
    EXPECT_FALSE(initial.blockOverrideFailed);
    EXPECT_FALSE(initial.blockOverrideExhausted);
    EXPECT_EQ(initial.pendingChunkPackets, 0u);
    EXPECT_EQ(initial.pendingChunkColumns, 0u);
    EXPECT_EQ(initial.dirtyChunkColumns, 0u);
    EXPECT_FALSE(initial.hasActiveScreenPreview);
    EXPECT_EQ(initial.screenPreviewTicks, 0);
    EXPECT_EQ(initial.screenPreviewTriedOpenTick, -1);
    EXPECT_EQ(initial.screenPreviewCloseWaitTicks, 0);
    EXPECT_EQ(initial.recordedScreenCount, 0u);

    driver.injectGamePacket(PacketIds::UpdateBlock, "bad", true);
    driver.applyPersistentBlockUpdates(
        format::PersistentBlockUpdates{
            .dimensionId = 0,
            .entries     = {{16, 64, 0, 0u, "nbt"}, {32, 64, 0, 0u, "nbt"}},
        }
    );
    driver.applyPersistentBlockUpdates(
        format::PersistentBlockUpdates{
            .dimensionId = 99,
            .entries     = {{0, 64, 0, 0u, "nbt"}},
        }
    );

    auto const dirty = driver.telemetry();
    auto const dirtyRepeat = driver.telemetry();
    EXPECT_EQ(dirty.droppedPackets, 1u);
    EXPECT_EQ(dirty.droppedBlocks, 1u);
    EXPECT_EQ(dirty.droppedFrames, 0u);
    EXPECT_EQ(dirty.droppedItems, 0u);
    EXPECT_EQ(dirty.dirtyChunkColumns, 2u);
    EXPECT_EQ(dirty.pendingPersistentOps, 1u);
    EXPECT_FALSE(dirty.replaySettled);
    EXPECT_EQ(dirtyRepeat.dirtyChunkColumns, dirty.dirtyChunkColumns);
    EXPECT_EQ(dirtyRepeat.pendingPersistentOps, dirty.pendingPersistentOps);

    driver.onPausedChanged(true);
    driver.onPlaybackSpeedChanged(2.0f);
    driver.setBulkSeekMode(true);
    driver.onTickAdvanced(7, true);

    auto const updated = driver.telemetry();
    EXPECT_EQ(updated.currentTick, 7);
    EXPECT_FLOAT_EQ(updated.playbackSpeed, 2.0f);
    EXPECT_TRUE(updated.paused);
    EXPECT_TRUE(updated.bulkSeekMode);
    EXPECT_TRUE(updated.seekDrainActive);
    EXPECT_EQ(updated.dirtyChunkColumns, 2u);
    EXPECT_EQ(updated.droppedPackets, 1u);
    EXPECT_EQ(updated.droppedBlocks, 1u);
    EXPECT_EQ(updated.droppedFrames, 0u);
    EXPECT_EQ(updated.droppedItems, 0u);

    format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, updated.droppedPackets);
    EXPECT_EQ(report.droppedBlocks, updated.droppedBlocks);
    EXPECT_EQ(report.droppedFrames, updated.droppedFrames);
    EXPECT_EQ(report.droppedItems, updated.droppedItems);
}

TEST(ReplayArchiveDispatchTest, FallsBackToNativeChunksWhenCrossVersionSnapshotLacksPersistentChunks) {
    namespace ActionNames = core::action::ActionNames;
    auto const                  native = protocol::encodePersistentChunkPackets(makeTerrainColumn(4));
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

    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(playback::io::writeArchive(
        dir.child("native_chunk_fallback.playback"),
        {
            playback::io::ZipWriteEntry{"metadata.json",            toByteVector(meta.toJson())     },
            playback::io::ZipWriteEntry{"chunk_0.bin",              toByteVector(writer.popBuffer())},
            playback::io::ZipWriteEntry{"chunk_1.bin",              toByteVector(later.popBuffer()) },
            playback::io::ZipWriteEntry{"level_chunk_caches/0.bin", toByteVector(cache)             },
    },
        err
    )) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver, true);
    loadColumn(gameTest.ctx, 4, -7);

    ASSERT_TRUE(dispatch.open(dir.child("native_chunk_fallback.playback"), "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.usingPersistentChunks());
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    drainWorld(driver);
    auto chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 1u);
    EXPECT_EQ(chunks.front().packetId, PacketIds::FullChunkData);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    drainWorld(driver);
    chunks = nativePackets(gameTest.ctx);
    ASSERT_EQ(chunks.size(), 2u);
    EXPECT_EQ(chunks[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(chunks[1].payload, native.subChunkPayload);
    EXPECT_TRUE(packets(gameTest.ctx, PacketIds::FullChunkData).empty());
    // Route the next snapshot through the streamer so its reconstructed payloads are observable separately.
    useStreamedChunks(gameTest.ctx);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    drainWorld(driver);
    EXPECT_EQ(dispatch.currentChunkIndex(), 1);
    EXPECT_EQ(dispatch.appliedTick(), 2);
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    EXPECT_EQ(nativePackets(gameTest.ctx).size(), 2u);
    auto const laterTick = protocol::encodePersistentChunkPackets(makeTerrainColumn(5));
    EXPECT_EQ(
        packets(gameTest.ctx, PacketIds::FullChunkData),
        (std::vector<std::string>{native.levelChunkPayload, laterTick.levelChunkPayload})
    );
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

    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(playback::io::writeArchive(
        dir.child("r2_mod_sound.playback"),
        {
            playback::io::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())},
            playback::io::ZipWriteEntry{"chunk_0.bin",   toByteVector(chunk0Bytes)  },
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

    ASSERT_TRUE(dispatch.open(dir.child("r2_mod_sound.playback"), "1.26.60", 944, &err)) << err;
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
    testing::ScopedTempDir dir;
    std::string    err;
    ASSERT_TRUE(writeForwardSeekArchive(dir.child("r2_deferred_snapshot.playback"), &err, true)) << err;

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    loadColumn(gameTest.ctx, 0, 0);
    auto session        = game::client::sessionState(gameTest.ctx);
    session.guard.dimensionId = 1;
    fake::setSessionState(gameTest.ctx, session);

    ASSERT_TRUE(dispatch.open(dir.child("r2_deferred_snapshot.playback"), "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 0);
    EXPECT_TRUE(nativePackets(gameTest.ctx).empty());

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_TRUE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(driver.streamer().appliedTick(), 0);
    EXPECT_EQ(dispatch.appliedTick(), 0);
    completeDimension(driver);
    ASSERT_TRUE(dispatch.flushDeferredSnapshot(driver, &err)) << err;
    EXPECT_FALSE(dispatch.hasDeferredSnapshot());
    EXPECT_EQ(calls(gameTest.ctx, "clearParticles"), 1);
    drainWorld(driver);
    EXPECT_EQ(nativePackets(gameTest.ctx).size(), 1u);

    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &err)) << err;
    EXPECT_EQ(driver.streamer().appliedTick(), 1);
    EXPECT_EQ(dispatch.appliedTick(), 1);
}

TEST(ReplayArchiveDispatchTest, InterruptsAndResumesMidTickWithoutReplayingPackets) {
    testing::ScopedTempDir dir;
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
        ASSERT_TRUE(writer.finishAndSave(dir.child("r2_interrupt_tick.playback"), &err)) << err;
    }

    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(dir.child("r2_interrupt_tick.playback"), "1.26.60", 944, &err)) << err;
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

// --- R2 Replayer hooks & tickClientTick contract tests ---

enum class SnapshotTerrain { None, Initial, EveryChunk };

[[nodiscard]] bool writeMultiChunkR2Archive(
    std::filesystem::path const& path,
    int                          ticksPerChunk,
    int                          chunkCount,
    bool                         includeConfigPacket,
    std::string*                 error,
    bool                         forceChunkSnapshots = false,
    bool                         includePlayer       = false,
    SnapshotTerrain              terrain             = SnapshotTerrain::None
) {
    std::vector<playback::io::ZipWriteEntry> entries;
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
        if (terrain == SnapshotTerrain::EveryChunk || (chunk == 0 && terrain == SnapshotTerrain::Initial)) {
            writer.writeGamePacket(
                PacketIds::SubChunkPacket,
                makeSingleEntrySubChunkPacket(0, 4, 0, "terrain", chunk % 2)
            );
        }
        if (includePlayer) {
            MinimalAddPlayerSpec player{};
            player.uuid      = kAliceUuid;
            player.name      = "Alice";
            player.uniqueId  = 2001;
            player.runtimeId = 5001;
            writer.writeGamePacket(PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(player));
        }
        writer.endSnapshot();
        for (int t = 0; t < ticksPerChunk; ++t) {
            writer.writeGamePacket(PacketIds::UpdateBlock, "tick_pkt");
            writer.writeNextTick();
        }
        std::string const chunkName = "chunk_" + std::to_string(chunk) + ".bin";
        meta.chunks.insert(chunkName, format::PlaybackChunkMeta{ticksPerChunk, forceChunkSnapshots && chunk > 0});
        entries.push_back(playback::io::ZipWriteEntry{chunkName, toByteVector(writer.popBuffer())});
    }
    entries.push_back(playback::io::ZipWriteEntry{"metadata.json", toByteVector(meta.toJson())});
    std::string localErr;
    bool const  ok = playback::io::writeArchive(path, entries, localErr);
    if (!ok && error != nullptr) *error = std::move(localErr);
    return ok;
}

TEST(ReplayArchiveDispatchTest, ChunkStartSeekSkipsCatchUpAndDeferredSeekResumesAfterFlush) {
    testing::ScopedTempDir dir;
    std::string    err;
    auto const     path = dir.child("seek_catch_up.playback");
    ASSERT_TRUE(writeMultiChunkR2Archive(path, 4, 2, false, &err)) << err;
    ReplayArchiveDispatch dispatch;
    ReplayTestContext     gameTest;
    WorldDriver           driver(gameTest.ctx);
    joinWorld(driver);
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;

    ASSERT_TRUE(dispatch.seekToTick(4, driver, &err)) << err;
    ASSERT_TRUE(dispatch.hasDeferredSnapshot());
    completeDimension(driver);
    ASSERT_TRUE(dispatch.flushDeferredSnapshot(driver, &err)) << err;
    EXPECT_EQ(dispatch.currentChunkIndex(), 1);
    EXPECT_EQ(dispatch.appliedTick(), 4);
    EXPECT_EQ(dispatch.currentTick(), dispatch.appliedTick());
    // A snapshot sets the archive cursor without invoking onTickAdvanced.
    EXPECT_EQ(dispatch.schedule().chunkStartTick(dispatch.currentChunkIndex()), dispatch.appliedTick());
    drainWorld(driver);
    EXPECT_EQ(driver.streamer().appliedTick(), 0);
    EXPECT_TRUE(packets(gameTest.ctx, PacketIds::UpdateBlock).empty());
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
    EXPECT_EQ(driver.streamer().appliedTick(), dispatch.appliedTick());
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
    testing::ScopedTempDir dir;
    std::string           err;
    auto const            path = dir.child("long_seek.playback");
    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(writer.finishAndSave(path, &err)) << err;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &err)) << err;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &err)) << err;
    drainWorld(driver);
    ASSERT_TRUE(dispatch.seekToTick(42, driver, ReplayArchiveDispatch::SeekOptions{.exportSeek = exportSeek}, &err))
        << err;
    EXPECT_FALSE(driver.shouldInterruptCurrentTick());
    EXPECT_EQ(dispatch.appliedTick(), 42);
    EXPECT_EQ(driver.streamer().appliedTick(), 42);
    auto const moves = fake::traceEntityMoves(gameTest.ctx);
    ASSERT_EQ(moves.size(), exportSeek ? 42u : 41u);
    for (std::size_t i = 0; i < moves.size(); ++i)
        EXPECT_FLOAT_EQ(moves[i].x, static_cast<float>(i + (exportSeek ? 1u : 2u)));
}

TEST(ReplayArchiveDispatchTest, PreviewSeekFlushesBulkMovesBeforeFinalFortyTicks) { checkLongSeekCatchUp(false); }

TEST(ReplayArchiveDispatchTest, LongExportSeekNeverEntersBulkMode) { checkLongSeekCatchUp(true); }

// A tick queues its packets after the injection phase. Drain on the next tick
// with the playhead held, so the assertion sees exactly the committed interval.
void drainCommittedTick(Replayer& engine) {
    int const tick = engine.appliedTick();
    ASSERT_TRUE(engine.setPaused(true));
    driveTick(engine);
    ASSERT_EQ(engine.appliedTick(), tick);
    ASSERT_EQ(engine.getCurrentTick(), tick);
}

void finishWorldCleanup(Replayer& engine) {
    // The real lifecycle clock caps each update at 250 ms; deletion has a one-second grace period.
    driveUpdate(engine);
    for (int i = 0; i < 8 && engine.isReplayWorldTransitioning() && !engine.isActive(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        driveUpdate(engine);
    }
}

struct ReplaySession {
    testing::ScopedTempDir dir;
    ReplayTestContext      env;
    Replayer               engine{env.ctx};
    std::filesystem::path  path{dir.child("client_ticks.playback")};

    ReplaySession() { useClientObserver(env.ctx); }

    void launch(
        int ticks, int chunks, bool force = false, bool config = false, SnapshotTerrain terrain = SnapshotTerrain::None
    ) {
        std::string err;
        if (terrain != SnapshotTerrain::None) loadColumn(env.ctx, 0, 0);
        ASSERT_TRUE(writeMultiChunkR2Archive(path, ticks, chunks, config, &err, force, false, terrain)) << err;
        ASSERT_TRUE(engine.start(path));
    }
    void start(int ticks, int chunks, bool force = false, bool config = false) {
        launch(ticks, chunks, force, config);
        makeReadyReplayWorld(engine);
        ASSERT_TRUE(engine.isReplayWorldReady());
        ASSERT_TRUE(engine.isPaused());
        ASSERT_EQ(engine.appliedTick(), 0);
    }
    void inPlaceReload() {
        auto caps                  = game::client::capabilities(env.ctx);
        caps.worldLaunch.available = false;
        fake::setCapabilities(env.ctx, caps);
    }
};

void settleSeek(Replayer& engine) {
    for (int i = 0; i < 32 && (engine.isSeekPending() || engine.isSeekDrainPending()); ++i) {
        if (engine.isDimensionTransitionPending()) completeDimension(engine);
        driveTick(engine);
        driveUpdate(engine);
    }
    ASSERT_FALSE(engine.isSeekPending());
    ASSERT_FALSE(engine.isSeekDrainPending());
}

void landFreezeJump(Replayer& engine) {
    // Playback resumes on landing. The tick that drains the last packet also advances the playhead.
    ASSERT_TRUE(engine.isSeekPending());
    for (int i = 0; i < 32 && engine.isSeekPending(); ++i) driveTick(engine);
    ASSERT_FALSE(engine.isSeekPending());
    ASSERT_TRUE(engine.isSeekDrainPending());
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
    ASSERT_TRUE(writer.finishAndSave(session.path, &error)) << error;
    ASSERT_TRUE(session.engine.start(session.path));
    makeReadyReplayWorld(session.engine);
}

TEST(ReplayerTest, ControlPlaneAllowsSynchronousStartFromPendingReload) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.requestReloadCurrentReplay(3));
    ASSERT_TRUE(engine.hasPendingReload());
    auto menu    = game::client::sessionState(ctx);
    menu.inWorld = menu.worldReady = menu.networkReady = menu.playerAvailable = false;
    menu.clientAvailable   = true;
    menu.leaveDone         = true;
    menu.onStartMenu       = true;
    menu.screenModelReady  = true;
    menu.scheduledPopCount = 0;
    fake::setSessionState(ctx, menu);
    finishWorldCleanup(engine);
    driveUpdate(engine);
    ASSERT_TRUE(engine.isActive());
    EXPECT_FALSE(engine.hasPendingReload());
    EXPECT_EQ(calls(ctx, "launchReplayWorld"), 2);
    makeReadyReplayWorld(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 3);
}

TEST(ReplayerTest, LiveWorldExitStopsActiveSessionOnNextControlPlaneTick) {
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

TEST(ReplayerTest, NewLiveSessionIgnoresStaleWorldExit) {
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

TEST(ReplayerTest, LiveSeekAndExportCutCommitOnOneClientTickWithoutDriverDrain) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.isActive());
    engine.requestSeek(17);
    ASSERT_TRUE(engine.isSeekPending());
    ASSERT_FALSE(engine.isSeekDrainPending());
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 17);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_FALSE(engine.isSeekDrainPending());
    ASSERT_TRUE(engine.beginExportTimeline(17));
    ASSERT_FALSE(engine.isSeekDrainPending());
    driveTick(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_TRUE(engine.beginExportCutSeek(31, true));
    ASSERT_FALSE(engine.isSeekDrainPending());
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 31);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_FALSE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.prepareExportTick(31), ReplayExportTickState::Ready);
    engine.endExportTimeline();
    engine.exitLiveSession();
}

TEST(ReplayerTest, ContinuousLiveExportAdvancesPausedClockOnOneClientTick) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    makeReadyReplayWorld(ctx);
    engine.enterLiveSession();
    ASSERT_TRUE(engine.beginExportTimeline(17));
    driveTick(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    ASSERT_EQ(engine.appliedTick(), 17);
    ASSERT_EQ(engine.prepareExportTick(18), ReplayExportTickState::Waiting);
    ASSERT_EQ(engine.appliedTick(), 17);
    driveTick(engine);
    EXPECT_EQ(engine.prepareExportTick(18), ReplayExportTickState::Ready);
    EXPECT_EQ(engine.getCurrentTick(), 18);
    EXPECT_EQ(engine.appliedTick(), 18);
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_TRUE(engine.isPaused());
    engine.endExportTimeline();
    engine.exitLiveSession();
}

TEST(ReplayerTest, ControlPlaneSettlesWorldWithoutAdvancingReplay) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1);
    driveUpdate(engine);
    EXPECT_FALSE(engine.hasJoinedReplayWorld());
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.hasJoinedReplayWorld());
    EXPECT_EQ(engine.getCurrentTick(),0);
    ASSERT_TRUE(engine.setPaused(false));
    fake::setSteadyNowNs(ctx, 90'000'000'000);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
}

TEST(ReplayerTest, CancellingPendingArchiveCutClearsDriverDrainWithoutRestoreSeek) {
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
    EXPECT_FALSE(fake::replayState(ctx).simulation.exportTimeline);
}

TEST(ReplayerTest, ExportCapturesCommittedBoundaryBeforeNextChunkSnapshotIsReady) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(2, 2, true);
    using TickState = ReplayExportTickState;
    ASSERT_TRUE(engine.beginExportTimeline(0));
    settleSeek(engine);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    for (int tick = 1; tick <= 2; ++tick) {
        ASSERT_EQ(engine.prepareExportTick(tick), TickState::Waiting);
        driveTick(engine);
        driveUpdate(engine);
        ASSERT_EQ(engine.appliedTick(), tick);
        ASSERT_EQ(engine.prepareExportTick(tick), TickState::Waiting);
        drainCommittedTick(engine);
        ASSERT_EQ(engine.prepareExportTick(tick), TickState::Ready);
    }
    EXPECT_TRUE(engine.hasPendingChunkBoundary());
    EXPECT_TRUE(engine.isReadyForExport());
    EXPECT_EQ(engine.appliedTick(), 2);
    ASSERT_EQ(engine.prepareExportTick(3), TickState::Waiting);
    setWorldReady(ctx, false);
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 2);
    setWorldReady(ctx, true);
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    completeDimension(engine);
    for (int i = 0; i < 6 && engine.appliedTick() < 3; ++i) {
        driveTick(engine);
        driveUpdate(engine);
    }
    drainCommittedTick(engine);
    EXPECT_EQ(engine.prepareExportTick(3), TickState::Ready);
    EXPECT_EQ(engine.appliedTick(), 3);
    EXPECT_FALSE(engine.hasPendingChunkBoundary());
    engine.endExportTimeline();
}

struct ReplayerChestSeekTest : ::testing::Test {
    ReplaySession session;
    Replayer&     engine = session.engine;
    game::Context& ctx   = session.env.ctx;

    void top(std::string name, bool open) {
        auto state              = game::client::sessionState(ctx);
        state.screenName        = std::move(name);
        state.screenOpen        = open;
        state.scheduledPopCount = 0;
        fake::setSessionState(ctx, state);
    }

    enum class MiddleChunk { Ordinary, ForcedSnapshot, DifferentDimension, MissingContext, TimelineTransition };

    void startChest(MiddleChunk middle = MiddleChunk::Ordinary) {
        ByteBuffer chest;
        chest.writeByte(2);
        chest.writeByte(0);
        chest.writeVarInt(1);
        chest.writeVarInt(64);
        chest.writeVarInt(3);
        chest.writeVarInt64(-1);

        constexpr int ticksPerChunk = 8;
        constexpr int chunkCount    = 3;
        format::PlaybackMeta meta;
        meta.replayUuid      = "chest-seek";
        meta.name            = "Chest";
        meta.gameVersion     = "1.26.60";
        meta.protocolVersion = 944;
        meta.totalTicks      = ticksPerChunk * chunkCount;
        std::vector<playback::io::ZipWriteEntry> entries;
        for (int chunk = 0; chunk < chunkCount; ++chunk) {
            format::PlaybackChunkWriter writer;
            writer.startSnapshot();
            if (chunk != 1 || middle != MiddleChunk::MissingContext) {
                writer.writeSnapshotContext(PlaybackSnapshotContext{
                    .dimensionId = chunk == 1 && middle == MiddleChunk::DifferentDimension ? 1 : 0,
                    .y           = 64.0f,
                    .hasView     = true,
                    .viewY       = 65.62f,
                });
            }
            writer.endSnapshot();
            for (int tick = 0; tick < ticksPerChunk; ++tick) {
                if (chunk == 0 && tick == 1) writer.writeGamePacket(PacketIds::ContainerOpen, chest.mBuffer);
                if (chunk == 1 && tick == 1 && middle == MiddleChunk::TimelineTransition) {
                    writer.writeGamePacket(PacketIds::ChangeDimension, dimensionPacket(1));
                }
                writer.writeNextTick();
            }
            auto const name  = "chunk_" + std::to_string(chunk) + ".bin";
            bool const force = chunk == 1 && middle == MiddleChunk::ForcedSnapshot;
            meta.chunks.insert(name, format::PlaybackChunkMeta{ticksPerChunk, force});
            entries.push_back({name, toByteVector(writer.popBuffer())});
        }
        entries.push_back({"metadata.json", toByteVector(meta.toJson())});
        std::string error;
        ASSERT_TRUE(playback::io::writeArchive(session.path, entries, error)) << error;
        ASSERT_TRUE(engine.start(session.path));
        makeReadyReplayWorld(engine);
        top("hud_screen", false);
    }

    void openInPreview(MiddleChunk middle = MiddleChunk::Ordinary) {
        startChest(middle);
        engine.setFollowRecordedPlayer(true);
        driveTick(engine);
        engine.requestSeek(3);
        settleSeek(engine);
        ASSERT_EQ(engine.appliedTick(), 3);
        observeChest();
    }

    void openInExport() {
        startChest();
        ASSERT_TRUE(engine.beginExportTimeline(3));
        engine.setExportCompatCamera(model::CameraKeyframeMode::FirstPerson, std::nullopt);
        settleSeek(engine);
        ASSERT_TRUE(engine.finishExportTimelineInitialization());
        observeChest();
    }

    void observeChest() {
        ASSERT_TRUE(engine.worldDriverTelemetry().hasActiveScreenPreview);
        ASSERT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
        top("small_chest_screen", true);
        driveTick(engine);
    }

    void expectReload(int target) {
        auto const revision = engine.entityBindingRevision();
        driveTick(engine);
        ASSERT_TRUE(engine.isWaitingForScreenClose());
        EXPECT_FALSE(engine.worldDriverTelemetry().hasActiveScreenPreview);
        EXPECT_EQ(packets(ctx, PacketIds::ContainerClose).size(), 1u);
        EXPECT_EQ(calls(ctx, "popTopScreenIfExpected"), 1);
        EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
        top("hud_screen", false);
        settleSeek(engine);
        EXPECT_EQ(engine.appliedTick(), target);
        EXPECT_GT(engine.entityBindingRevision(), revision);
        EXPECT_FALSE(engine.isWaitingForScreenClose());
        if (engine.exportPhase() == ReplayExportTimelinePhase::Initializing) {
            EXPECT_FALSE(engine.worldDriverTelemetry().hasActiveScreenPreview);
            EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
            ASSERT_TRUE(engine.finishExportTimelineInitialization());
        }
        EXPECT_TRUE(engine.worldDriverTelemetry().hasActiveScreenPreview);
        std::vector<std::string> const closes{
            protocol::encodeContainerClose(2, 0, true), protocol::encodeContainerClose(2, -9, false)
        };
        EXPECT_EQ(packets(ctx, PacketIds::ContainerClose), closes);
        EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 2u);
    }
};

TEST_F(ReplayerChestSeekTest, NoOpSeekResyncsDismissedPreviewWithoutReplayingArchive) {
    openInPreview();
    top("hud_screen", false);
    driveTicks(engine, 2);
    ASSERT_FALSE(engine.worldDriverTelemetry().hasActiveScreenPreview);
    ASSERT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
    auto const finishes = engine.seekFinishCount();
    engine.requestSeek(3);
    driveTick(engine);
    EXPECT_EQ(engine.seekFinishCount(), finishes + 1);
    EXPECT_EQ(engine.appliedTick(), 3);
    EXPECT_TRUE(engine.worldDriverTelemetry().hasActiveScreenPreview);
    EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 2u);
    EXPECT_TRUE(packets(ctx, PacketIds::ContainerClose).empty());
}

TEST_F(ReplayerChestSeekTest, ForwardSeekRetainsMatchingPreviewWithinLoadedChunk) {
    openInPreview();
    engine.requestSeek(6);
    settleSeek(engine);
    EXPECT_EQ(engine.appliedTick(), 6);
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    EXPECT_TRUE(engine.worldDriverTelemetry().hasActiveScreenPreview);
    EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
    EXPECT_TRUE(packets(ctx, PacketIds::ContainerClose).empty());
    EXPECT_EQ(calls(ctx, "popTopScreenIfExpected"), 0);
}

TEST_F(ReplayerChestSeekTest, ForwardSeekAcrossOrdinaryChunksRetainsMatchingPreviewWithoutReload) {
    openInPreview();
    auto const revision = engine.entityBindingRevision();
    engine.requestSeek(19);
    settleSeek(engine);
    EXPECT_EQ(engine.appliedTick(), 19);
    EXPECT_EQ(engine.currentChunkIndex(), 2);
    EXPECT_EQ(engine.entityBindingRevision(), revision);
    EXPECT_TRUE(engine.worldDriverTelemetry().hasActiveScreenPreview);
    EXPECT_EQ(packets(ctx, PacketIds::ContainerOpen).size(), 1u);
    EXPECT_TRUE(packets(ctx, PacketIds::ContainerClose).empty());
    EXPECT_EQ(calls(ctx, "popTopScreenIfExpected"), 0);
}

TEST_F(ReplayerChestSeekTest, ForwardSeekAcrossIntermediateForcedSnapshotClosesAndReopensMatchingPreview) {
    openInPreview(MiddleChunk::ForcedSnapshot);
    engine.requestSeek(19);
    expectReload(19);
    EXPECT_EQ(engine.currentChunkIndex(), 2);
}

TEST_F(ReplayerChestSeekTest, ForwardSeekAcrossDifferentDimensionReloadsEvenWhenLandingDimensionMatches) {
    openInPreview(MiddleChunk::DifferentDimension);
    engine.requestSeek(19);
    expectReload(19);
    EXPECT_EQ(engine.currentChunkIndex(), 2);
}

TEST_F(ReplayerChestSeekTest, ForwardSeekAcrossUnknownDimensionReloads) {
    openInPreview(MiddleChunk::MissingContext);
    engine.requestSeek(19);
    expectReload(19);
    EXPECT_EQ(engine.currentChunkIndex(), 2);
}

TEST_F(ReplayerChestSeekTest, ForwardSeekAcrossTimelineDimensionChangeReloads) {
    openInPreview(MiddleChunk::TimelineTransition);
    engine.requestSeek(19);
    expectReload(19);
    EXPECT_EQ(engine.currentChunkIndex(), 2);
}

TEST_F(ReplayerChestSeekTest, ForcedSameChunkExportCutClosesAndReopensMatchingPreview) {
    openInExport();
    ASSERT_TRUE(engine.beginExportCutSeek(6, true));
    expectReload(6);
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    engine.endExportTimeline();
}

TEST_F(ReplayerChestSeekTest, ForcedCrossChunkExportCutClosesAndReopensMatchingPreview) {
    openInExport();
    ASSERT_TRUE(engine.beginExportCutSeek(11, true));
    expectReload(11);
    EXPECT_EQ(engine.currentChunkIndex(), 1);
    engine.endExportTimeline();
}

TEST(ReplayerTest, ClientTickWaitsAtForcedSnapshotBoundaryUntilMutationReady) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(2, 2, true);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    ASSERT_TRUE(engine.hasPendingChunkBoundary());
    setWorldReady(ctx, false);
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 2);
    EXPECT_EQ(engine.currentChunkIndex(), 0);
    EXPECT_TRUE(engine.hasPendingChunkBoundary());
    setWorldReady(ctx, true);
    driveTick(engine);
    ASSERT_TRUE(engine.hasDeferredSnapshot());
    EXPECT_EQ(engine.appliedTick(), 2);
    completeDimension(engine);
    driveTicks(engine, 2);
    EXPECT_EQ(engine.currentChunkIndex(), 1);
    EXPECT_EQ(engine.appliedTick(), 3);
    EXPECT_FALSE(engine.hasDeferredSnapshot());
}

TEST(ReplayerTest, ClientTickReportsFailedForcedSnapshotMutation) {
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

TEST(ReplayerTest, ClientTickSeekFinishesOnceAfterDimensionTransitionAndCatchUp) {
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
    completeDimension(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.appliedTick(), 6);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock).size(), 2u);
    driveTick(engine);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
}

TEST(ReplayerTest, ClientTickWorldFailureStopsSessionAndReportsOnce) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(4, 2, true);
    engine.requestSeek(6);
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    auto result = game::world::dimensionStatus(ctx);
    ASSERT_TRUE(game::isOk(result));
    auto status = std::get<0>(result);
    status.progress = game::NativeProgress::Failed;
    fake::setDimensionChangeStatus(ctx, status);
    auto const before = fake::logMessages(ctx).size();
    driveUpdate(engine);
    driveTick(engine);
    ASSERT_FALSE(engine.isActive());
    auto const logs = fake::logMessages(ctx);
    ASSERT_FALSE(logs.empty());
    EXPECT_GT(logs.size(), before);
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(fake::logMessages(ctx), logs);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
}

TEST(ReplayerTest, ClientTickPausesAtFinalTickAndNotifiesDriverOnce) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(3, 1);
    ASSERT_TRUE(engine.setPaused(false));
    fake::clearTrace(ctx);
    driveTicks(engine, 4);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_EQ(engine.getCurrentTick(), 3);
    EXPECT_EQ(engine.appliedTick(), 3);
    driveTick(engine);
    EXPECT_EQ(calls(ctx, "setSimulationMode"), 1);
}

TEST(ReplayerTest, ClientTickFreezeAdvancesPlayheadThenSeeksWorldOnRelease) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 4);
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.appliedTick(), 2);
    EXPECT_EQ(engine.seekFinishCount(), 0u);
    EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
    driveTick(engine);
    landFreezeJump(engine);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.appliedTick(), 5);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_FALSE(engine.isPaused());
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.appliedTick(), 6);
}

TEST(ReplayerTest, InPlaceReloadMountsAndUnmountsServerPacks) {
    ReplaySession session;
    auto&         engine                                      = session.engine;
    auto&         ctx                                         = session.env.ctx;
    setPackOptOut(ctx, false);
    std::string err;
    ASSERT_TRUE(startArchiveWithPackPackets(
        session.engine,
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
    EXPECT_EQ(calls(ctx, "mountResourcePacks"), 1);
    EXPECT_EQ(calls(ctx, "unmountResourcePacks"), 1);
    EXPECT_FALSE(engine.loadedWithServerResourcePacksDisabled());
    fake::clearTrace(ctx);
    setPackOptOut(ctx, true);
    ASSERT_TRUE(engine.requestReloadCurrentReplay(0));
    EXPECT_EQ(calls(ctx, "unmountResourcePacks"), 1);
    EXPECT_TRUE(engine.loadedWithServerResourcePacksDisabled());
}

TEST(ReplayerTest, InPlaceReloadRejectsCorruptMetadataAndReportsLandingFailure) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(4, 2, true);
    session.inPlaceReload();
    std::string err;
    ASSERT_TRUE(playback::io::replaceEntry(session.path, "metadata.json", "bad", err));
    EXPECT_FALSE(engine.requestReloadCurrentReplay(2));
    EXPECT_TRUE(engine.isActive());
    ASSERT_TRUE(writeMultiChunkR2Archive(session.path, 4, 2, false, &err, true));
    ASSERT_TRUE(engine.requestReloadCurrentReplay(6));
    fake::failNextReplayCall(ctx, "changeDimension");
    driveTicks(engine, 3);
    EXPECT_FALSE(engine.isActive());
    EXPECT_FALSE(fake::logMessages(ctx).empty());
}

TEST(ReplayerTest, R2ArchiveOpenCompatStatsAndPassThroughHooks) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(5, 1, false, true);
    drainCommittedTick(engine); // Deliver the snapshot configuration before querying export readiness.
    auto const launch = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(launch);
    EXPECT_EQ(engine.getReplayFilePath(), session.path);
    EXPECT_EQ(launch->networkVersion, 944);
    EXPECT_EQ(engine.getTotalTicks(), 5);
    EXPECT_EQ(engine.recordedGameVersion(), "1.26.60");
    EXPECT_EQ(engine.compatibilityReport().mode, format::ReplayCompatibilityMode::SameProtocol);
    auto const before = engine.compatibilityReport().droppedPackets;
    ReplayTestContext badContext;
    WorldDriver driver(badContext.ctx);
    joinWorld(driver);
    driver.applyLocalPlayerPayload("bad");
    auto report = engine.compatibilityReport();
    driver.mergeCompatibilityStats(report);
    EXPECT_GT(report.droppedPackets, before);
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

TEST(ReplayerTest, StartsPausedAndHoldsFirstSnapshotAtTickZeroUntilResumed) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1, false, false, SnapshotTerrain::Initial);
    driveTick(engine);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_TRUE(nativePackets(ctx).empty());
    makeReadyReplayWorld(engine);
    drainCommittedTick(engine);
    ASSERT_EQ(nativePackets(ctx).size(), 1u);
    driveTicks(engine, 4);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.appliedTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
}

TEST(ReplayerTest, R2TickClientTickWorldReadyInjectionHoldAndDeferredSnapshot) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(4, 2, true, false, SnapshotTerrain::EveryChunk);
    driveTick(engine);
    EXPECT_FALSE(engine.isReplayWorldReady());
    EXPECT_TRUE(nativePackets(ctx).empty());
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.isReplayWorldReady());
    drainCommittedTick(engine);
    ASSERT_TRUE(engine.setPaused(false));
    setWorldReady(ctx, false);
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    setWorldReady(ctx, true);
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    engine.requestSeek(6);
    driveTick(engine);
    ASSERT_TRUE(engine.hasDeferredSnapshot());
    driveTick(engine);
    EXPECT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(nativePackets(ctx).size(), 1u);
    completeDimension(engine);
    settleSeek(engine);
    EXPECT_EQ(nativePackets(ctx).size(), 2u);
    EXPECT_EQ(engine.getCurrentTick(), 6);
}

TEST(ReplayerTest, ClientTickHoldsClockAndPacketsUntilSeekDrainCompletes) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.setPaused(false));
    engine.requestSeek(0);
    ASSERT_TRUE(engine.isSeekDrainPending());
    driveTicks(engine, 3);
    driveUpdate(engine);
    EXPECT_EQ(engine.appliedTick(), 0);
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    settleSeek(engine);
    ASSERT_TRUE(engine.setPaused(false));
    ASSERT_FALSE(engine.isSeekDrainPending());
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.appliedTick(), 1);
    drainCommittedTick(engine);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), std::vector<std::string>{"tick_pkt"});
}

TEST(ReplayerTest, R2TickClientTickSteppingSeekAndFreezeTrack) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.start(8, 1);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_EQ(engine.appliedTick(), 2);
    EXPECT_FALSE(fake::replayState(ctx).simulation.levelPaused);
    ASSERT_TRUE(engine.setPaused(true));
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
    ASSERT_TRUE(engine.setPaused(false));
    engine.requestSeek(6);
    ASSERT_TRUE(engine.isSeekPending());
    settleSeek(engine);
    EXPECT_FALSE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.appliedTick(), 6);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    engine.requestSeek(2);
    settleSeek(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.appliedTick(), 2);
    EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
}

TEST(ReplayerTest, R3PrepClientTickContinuousExportAndCutSeek) {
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
    EXPECT_EQ(engine.prepareExportTick(3), ReplayExportTickState::Waiting);
    EXPECT_EQ(engine.getCurrentTick(), 2);

    EXPECT_TRUE(engine.setPaused(false));
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 3);
    ASSERT_EQ(engine.prepareExportTick(3), ReplayExportTickState::Waiting);
    drainCommittedTick(engine);
    EXPECT_EQ(engine.prepareExportTick(3), ReplayExportTickState::Ready);

    ASSERT_TRUE(engine.beginExportCutSeek(5, true));
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Initializing);
    EXPECT_TRUE(engine.isExportSeekRequested());
    ASSERT_TRUE(engine.isSeekDrainPending());
    settleSeek(engine);
    EXPECT_TRUE(fake::replayState(ctx).simulation.exportTimeline);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    EXPECT_EQ(engine.prepareExportTick(5), ReplayExportTickState::Ready);

    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    EXPECT_EQ(engine.activeSeekTarget(), -1);
    engine.requestStop();
}

TEST(ReplayerTest, R3PrepClientTickMidTickInterruptSkipsAfterAdvanceUntilResumed) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    startInterruptedReplay(session, 1);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(engine.getCurrentTick(), 0);
    EXPECT_EQ(engine.appliedTick(), 0);
    EXPECT_TRUE(packets(ctx, PacketIds::UpdateBlock).empty());
    completeDimension(engine);
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(engine.appliedTick(), 1);
    drainCommittedTick(engine);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), std::vector<std::string>{"1"});
    engine.requestSeek(1);
    settleSeek(engine);
    EXPECT_EQ(engine.appliedTick(), 1);
    EXPECT_TRUE(engine.isPaused());
}

[[nodiscard]] bool
writeMultiTickRecordedMotionArchive(std::filesystem::path const& path, std::string* error) {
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
    return writer.finishAndSave(path, error);
}

TEST(ReplayerTest, SlowFollowDistinguishesSkippedLevelTicksFromFreezeKeysAtTheSamePlayhead) {
    ReplaySession session;
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    engine.setFollowRecordedPlayer(true);
    engine.setPlaybackSpeed(0.5f);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 4);
    ASSERT_EQ(engine.appliedTick(), 2);
    state::EditorContext editor(engine);
    PreviewFrameState    state;
    PreviewFrameInputs   inputs;
    inputs.source.following = inputs.source.freeView = true;
    auto const id                                    = engine.presentation().observer.subjectActorId;
    auto       check = [&](float offset, float native, bool levelPaused, bool frozen, float x) {
        inputs.clock       = editor.liveRenderClock();
        inputs.levelPaused = fake::replayState(session.env.ctx).simulation.levelPaused;
        EXPECT_EQ(inputs.levelPaused, levelPaused);
        EXPECT_EQ(inputs.clock.freezeTrackActive, frozen);
        EXPECT_FLOAT_EQ(inputs.clock.effectiveSpeed, 0.5f);
        // Keep the real driver flags and tick pair, replacing only the wall-clock reading.
        inputs.clock.cameraOffset   = offset;
        inputs.clock.previewPartial = offset;
        auto const frame            = resolvePreviewFrame(state, inputs, native);
        EXPECT_FLOAT_EQ(frame.worldPartial, levelPaused ? 0.0f : native);
        auto const sample = editor.sampleFollowCamera(frame, id, false);
        ASSERT_TRUE(sample);
        EXPECT_NEAR(sample->state.x, x, 1e-5f);
    };
    check(0.4f, 0.8f, true, false, 4.0f);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    check(0.45f, 0.9f, true, true, 0.0f);
    driveTick(engine);
    check(0.6f, 0.2f, true, true, 0.0f);
    engine.setPreviewFreezeTrack({});
    check(0.6f, 0.2f, true, false, 6.0f);
    driveTick(engine);
    check(0.2f, 0.4f, true, false, 12.0f);
    driveTick(engine);
    check(0.6f, 0.2f, false, false, 16.0f);
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.liveRenderClock().freezeTrackActive);
    engine.requestSeek(1);
    settleSeek(engine);
    EXPECT_FALSE(engine.liveRenderClock().freezeTrackActive);
}

TEST(ReplayerTest, ManualFollowSamplesTheCommittedIntervalAndPreservesTheOrbit) {
    ReplaySession session;
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    engine.setFollowRecordedPlayer(true);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    state::EditorContext editor(engine);
    PreviewFrameState    progress;
    PreviewFrameInputs   inputs;
    inputs.clock            = editor.liveRenderClock();
    inputs.source.following = inputs.source.freeView = true;
    auto const first                                 = resolvePreviewFrame(progress, inputs, 0.25f);
    auto const last                                  = resolvePreviewFrame(progress, inputs, 0.75f);
    auto const view                                  = engine.presentation();
    auto const id                                    = view.observer.subjectActorId;
    ASSERT_EQ(id, kRecordedPlayerUniqueId);
    auto const a = editor.sampleFollowCamera(first, id, false);
    auto const b = editor.sampleFollowCamera(last, id, false);
    ASSERT_TRUE(a && b);
    EXPECT_FLOAT_EQ(a->state.x, 2.5f);
    EXPECT_FLOAT_EQ(b->state.x, 7.5f);
    EXPECT_FLOAT_EQ(b->state.y, 64.0f);
    EXPECT_FLOAT_EQ(b->state.yaw, 45.0f);
    EXPECT_FALSE(editor.sampleFollowCamera(first, 1234, false));
    EXPECT_FALSE(editor.sampleFollowCamera(first, id, true));

    engine.setFollowThirdPerson(true);
    engine.adjustThirdPersonOrbit(-45.0f, 0.0f, 2.0f);
    engine.evaluateCameraPresentation();
    ASSERT_TRUE(engine.presentation().camera.thirdPerson);
    auto const orbit = editor.sampleFollowCamera(first, id, true);
    ASSERT_TRUE(orbit);
    EXPECT_NEAR(orbit->state.x, a->state.x, 1e-4f);
    EXPECT_NEAR(orbit->state.z, a->state.z - 6.0f, 1e-4f);
    EXPECT_FALSE(editor.sampleFollowCamera(first, id, false));
    auto invalid = first;
    invalid.entityTime.reset();
    EXPECT_FALSE(editor.sampleFollowCamera(invalid, id, true));
    invalid.entityTime = ReplaySampleTime{1, 0};
    EXPECT_FALSE(editor.sampleFollowCamera(invalid, id, true));
    invalid.entityTime = ReplaySampleTime{3, 1};
    EXPECT_FALSE(editor.sampleFollowCamera(invalid, id, true));
    invalid            = first;
    invalid.followTime = ReplaySampleTime{7, 1};
    EXPECT_FALSE(editor.sampleFollowCamera(invalid, id, true));
    engine.requestSeek(4);
    EXPECT_FALSE(editor.sampleFollowCamera(first, id, true));
}

TEST(ReplayerTest, FollowTracksKeepThePublishedShotAndAdvanceCustomOrbitOverFrozenEntities) {
    ReplaySession session;
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    state::EditorContext                  editor(engine);
    state::editing::model::EditorStateExt project;
    project.totalTicks                      = 6;
    auto& track                             = project.cameras.emplace_back();
    track.id                                = "follow";
    track.keysByTick[0].mode                = model::CameraKeyframeMode::FirstPerson;
    track.keysByTick[3].mode                = model::CameraKeyframeMode::ThirdPerson;
    auto& custom                            = track.keysByTick[4];
    custom.mode                             = model::CameraKeyframeMode::ThirdPerson;
    custom.thirdPersonCustom                = true;
    custom.thirdPersonCollideBlocks         = false;
    custom.interpolationType                = state::editing::model::CameraInterpolationType::Linear;
    track.keysByTick[6]                     = custom;
    track.keysByTick[6].thirdPersonDistance = 8.0f;
    PreviewCameraFrames preview;
    preview.timeline = std::make_shared<keyframe::CameraTimelineEvaluator>(
        std::move(project),
        std::nullopt,
        false,
        std::vector<int>{},
        keyframe::SubjectViewSampler{},
        [&engine](auto const& time, auto const& subject) { return engine.sampleEntityAnchor(time, subject); }
    );
    preview.publish();
    driveTicks(engine, 2);
    PreviewFrameState  progress;
    PreviewFrameInputs inputs;
    inputs.source.following = inputs.source.hasTimeline = true;
    inputs.clock                                        = editor.liveRenderClock();
    auto       frame                                    = resolvePreviewFrame(progress, inputs, 0.25f);
    auto const id                                       = engine.presentation().observer.subjectActorId;
    auto const first                                    = editor.sampleFollowCamera(frame, id, false);
    ASSERT_TRUE(first);
    EXPECT_FLOAT_EQ(first->state.x, 2.5f);
    EXPECT_FALSE(editor.sampleFollowCamera(frame, 1234, false));
    frame.followTime = ReplaySampleTime{3, 1};
    EXPECT_FALSE(editor.sampleFollowCamera(frame, id, false));
    driveTick(engine);
    inputs.clock     = editor.liveRenderClock();
    frame            = resolvePreviewFrame(progress, inputs, 0.5f);
    auto const third = editor.sampleFollowCamera(frame, id, true);
    ASSERT_TRUE(third);
    EXPECT_NEAR(third->state.x, 15.0f + std::sqrt(8.0f), 1e-4f);
    frame.followTime = ReplaySampleTime{4, 1};
    EXPECT_FALSE(editor.sampleFollowCamera(frame, id, true));

    driveTick(engine);
    auto const view = engine.presentation();
    ASSERT_TRUE(view.camera.thirdPerson);
    EXPECT_FALSE(view.visibility.hideSubject);
    inputs.clock                = editor.liveRenderClock();
    inputs.levelPaused          = true;
    inputs.overridePartial      = 0.25f;
    inputs.clock.previewPartial = 0.25f;
    auto const a                = editor.sampleFollowCamera(resolvePreviewFrame(progress, inputs, 0.25f), id, true);
    inputs.clock.previewPartial = 0.75f;
    auto const b                = editor.sampleFollowCamera(resolvePreviewFrame(progress, inputs, 0.75f), id, true);
    ASSERT_TRUE(a && b);
    EXPECT_FLOAT_EQ(a->state.x, 22.5f);
    EXPECT_FLOAT_EQ(b->state.x, a->state.x);
    EXPECT_NEAR(a->state.z, 11.25f - 4.5f, 1e-4f);
    EXPECT_NEAR(b->state.z, 11.25f - 5.5f, 1e-4f);
    engine.setFollowRecordedPlayer(true);
    engine.evaluateCameraPresentation();
    auto const manual = editor.sampleFollowCamera(resolvePreviewFrame(progress, inputs, 0.8f), id, false);
    ASSERT_TRUE(manual);
    EXPECT_FLOAT_EQ(manual->state.z, 11.25f);
    inputs.previewPaused = true;
    EXPECT_FALSE(editor.sampleFollowCamera(resolvePreviewFrame(progress, inputs, 0.9f), id, false));
}

TEST(CameraPresentationTest, InvalidClearModeLeavesPreviousPresentationIntact) {
    fake::ScopedFakeContext ctx;
    auto const guard = game::client::sessionState(ctx).guard;
    game::Presentation view;
    view.camera.clearMode = game::ClearCameraMode::PreserveLiveUserInput;
    ASSERT_TRUE(game::isOk(game::view::applyPresentation(ctx, guard, view)));
    auto const before = fake::replayState(ctx);
    view.camera.clearMode = static_cast<game::ClearCameraMode>(3);
    view.visibility.hideHud = !view.visibility.hideHud;
    auto const status = game::view::applyPresentation(ctx, guard, view);
    ASSERT_TRUE(game::errorOf(status));
    EXPECT_EQ(game::errorOf(status)->code, game::ErrorCode::InvalidArgument);
    auto const after = fake::replayState(ctx);
    EXPECT_EQ(after.view.visibility.hideHud, before.view.visibility.hideHud);
    EXPECT_EQ(after.view.camera.clearMode, before.view.camera.clearMode);
    EXPECT_EQ(after.lastClearCameraMode, before.lastClearCameraMode);
    EXPECT_EQ(after.clearCameraModeHistory, before.clearCameraModeHistory);
}

void prepareNativeCameraRelease(ReplaySession& session) {
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    engine.setFullscreenNativeControl(true, true);
    makeReadyReplayWorld(engine);
    driveTick(engine);
    driveUpdate(engine);
    auto const seed = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(seed);
    fake::setClientCameraCapture(ctx, *seed);
    ASSERT_TRUE(engine.isPaused());
}

TEST(ReplayerTest, FailedRestoreRetriesOriginalModeWhenWorldBecomesReady) {
    ReplaySession session;
    prepareNativeCameraRelease(session);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    auto const before = fake::replayState(ctx).clearCameraModeHistory;
    setWorldReady(ctx, false);
    fake::failNextCall(ctx, "applyPresentation");
    engine.evaluateCameraPresentation();
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    ASSERT_EQ(fake::replayState(ctx).clearCameraModeHistory, before);

    setWorldReady(ctx, true);
    engine.evaluateCameraPresentation();
    auto const after = fake::replayState(ctx).clearCameraModeHistory;
    ASSERT_GT(after.size(), before.size());
    EXPECT_EQ(after[before.size()], game::ClearCameraMode::RestoreAndCancel);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
}

TEST(ReplayerTest, FailedObserverPoseCommitPreservesArmedTakeover) {
    ReplaySession session;
    prepareNativeCameraRelease(session);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    engine.noteUserCameraTakeover();
    engine.setFullscreenNativeControl(false, false);

    // Reject both the follow refresh and the subsequent setObserverPose presentation.
    auto const caps = game::client::capabilities(ctx);
    auto limited = caps;
    limited.observerPose.available = false;
    fake::setCapabilities(ctx, limited);
    fake::clearTrace(ctx);
    engine.evaluateCameraPresentation();
    fake::setCapabilities(ctx, caps);
    ASSERT_GE(calls(ctx, "applyPresentation"), 2);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));

    auto const before = fake::replayState(ctx).clearCameraModeHistory.size();
    engine.setFullscreenNativeControl(true, true);
    engine.evaluateCameraPresentation();
    auto const after = fake::replayState(ctx).clearCameraModeHistory;
    ASSERT_GT(after.size(), before);
    EXPECT_EQ(after[before], game::ClearCameraMode::PreserveLiveUserInput);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
}

TEST(ReplayerTest, FailedTakeoverClearPreservesInputOnRetryAfterResume) {
    ReplaySession session;
    prepareNativeCameraRelease(session);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    ASSERT_TRUE(engine.setPaused(false));
    engine.noteUserCameraTakeover();
    ASSERT_TRUE(engine.setPaused(true));
    auto const before = fake::replayState(ctx).clearCameraModeHistory;

    // Reject the preceding pose refresh so the one-shot failure reaches the pose-free clear.
    auto const caps = game::client::capabilities(ctx);
    auto limited = caps;
    limited.observerPose.available = false;
    fake::setCapabilities(ctx, limited);
    fake::failNextCall(ctx, "applyPresentation");
    engine.evaluateCameraPresentation();
    fake::setCapabilities(ctx, caps);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    ASSERT_EQ(fake::replayState(ctx).clearCameraModeHistory, before);

    ASSERT_TRUE(engine.setPaused(false));
    engine.evaluateCameraPresentation();
    auto const after = fake::replayState(ctx).clearCameraModeHistory;
    ASSERT_GT(after.size(), before.size());
    EXPECT_EQ(after[before.size()], game::ClearCameraMode::PreserveLiveUserInput);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
}

TEST(ReplayerTest, PausedTakeoverDoesNotLeakIntoUnrelatedCameraRelease) {
    for (bool resume : {false, true}) {
        ReplaySession session;
        prepareNativeCameraRelease(session);
        auto& engine = session.engine;
        auto& ctx    = session.env.ctx;
        if (resume) {
            engine.noteUserCameraTakeover();
            ASSERT_TRUE(engine.setPaused(false));
        } else {
            engine.evaluateCameraPresentation();
            ASSERT_FALSE(fake::activeCameraOverride(ctx));
            engine.noteUserCameraTakeover();
            engine.setFullscreenNativeControl(false, false);
            engine.evaluateCameraPresentation();
            engine.setFullscreenNativeControl(true, true);
        }
        ASSERT_TRUE(fake::activeCameraOverride(ctx));
        auto const before = fake::replayState(ctx).clearCameraModeHistory.size();
        engine.evaluateCameraPresentation();
        auto const after = fake::replayState(ctx).clearCameraModeHistory;
        ASSERT_GT(after.size(), before);
        EXPECT_EQ(after[before], game::ClearCameraMode::ParkAtPose);
        EXPECT_FALSE(fake::activeCameraOverride(ctx));
    }
}

TEST(ReplayerTest, PausedTakeoverPreservesInputAndStopRestoresCamera) {
    using Clear = game::ClearCameraMode;
    ReplaySession session;
    prepareNativeCameraRelease(session);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    ASSERT_TRUE(engine.setPaused(false));
    auto const before = fake::replayState(ctx).clearCameraModeHistory;
    engine.noteUserCameraTakeover();
    ASSERT_TRUE(engine.setPaused(true));
    driveTick(engine);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
    auto const paused = fake::replayState(ctx).clearCameraModeHistory;
    EXPECT_EQ(std::ranges::count(paused, Clear::PreserveLiveUserInput),
              std::ranges::count(before, Clear::PreserveLiveUserInput) + 1);
    engine.noteUserCameraTakeover();
    engine.requestStop();
    auto const stopped = fake::replayState(ctx).clearCameraModeHistory;
    EXPECT_GT(std::ranges::count(stopped, Clear::RestoreAndCancel), std::ranges::count(paused, Clear::RestoreAndCancel));
    EXPECT_EQ(std::ranges::count(stopped, Clear::PreserveLiveUserInput),
              std::ranges::count(paused, Clear::PreserveLiveUserInput));
}

TEST(ReplayerTest, NativeEditReleasesCameraAfterSyncWhilePausedAndPlaying) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    engine.setFullscreenNativeControl(true, true);
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    driveTick(engine);
    driveUpdate(engine);
    auto seed = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(seed);
    fake::setClientCameraCapture(ctx, *seed);
    fake::clearTrace(ctx);
    driveTick(engine);
    EXPECT_FALSE(fake::activeCameraOverride(ctx));
    // The unified presentation also publishes world time and native follow state every tick.
    constexpr int basePresentations = 2;
    EXPECT_EQ(calls(ctx, "applyPresentation"), basePresentations + 1); // Release the camera once.
    for (bool paused : {true, false}) {
        ASSERT_TRUE(engine.setPaused(paused));
        for (int i = 0; i < 2; ++i) {
            seed->position.x += 4;
            seed->yaw        += 10;
            fake::setClientCameraCapture(ctx, *seed);
            fake::clearTrace(ctx);
            driveTick(engine);
            EXPECT_FALSE(fake::activeCameraOverride(ctx));
            EXPECT_EQ(calls(ctx, "applyPresentation"), basePresentations + (paused ? 0 : 1)); // Time after advance.
            EXPECT_EQ(calls(ctx, "setObserverFeet"), 0);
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

TEST(ReplayerTest, SeekInvalidatesDisplayedPreviewBeforePauseCanParkIt) {
    ReplaySession session;
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    engine.setFullscreenNativeControl(true, false);
    auto const timeline = makeConstantPreviewTimeline();
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    driveTick(engine);
    EXPECT_TRUE(engine.observerRenderSnapshot().evaluatedCamera);
    EXPECT_TRUE(keyframe::wasPreviewCameraApplied());
    engine.requestSeek(6);
    EXPECT_TRUE(engine.isSeekPending());
    EXPECT_FALSE(engine.observerRenderSnapshot().evaluatedCamera);
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    EXPECT_TRUE(engine.setPaused(true));
    EXPECT_FALSE(engine.observerRenderSnapshot().parkPending);
    EXPECT_FALSE(engine.observerRenderSnapshot().evaluatedCamera);
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    engine.requestStop();
}

TEST(ReplayerTest, PauseInTimelineFirstPersonStaysActiveWhenAppliedFlagCleared) {
    ReplaySession session;
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    ASSERT_TRUE(engine.setPaused(false));
    engine.setFullscreenNativeControl(true, false);
    auto const timeline = makePersonPreviewTimeline(playback::state::editing::model::CameraKeyframeMode::FirstPerson);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    driveTick(engine);
    ASSERT_TRUE(engine.timelinePreviewActive());
    ASSERT_TRUE(engine.observerRenderSnapshot().followViewActive);
    ASSERT_FALSE(engine.observerRenderSnapshot().thirdPerson);
    ASSERT_TRUE(engine.observerRenderSnapshot().evaluatedCamera.has_value());

    // Simulate a render hook dropping the preview-applied flag right before pausing.
    (void)keyframe::takeLastPreviewPose();
    keyframe::setPreviewCameraApplied(false);

    ASSERT_TRUE(engine.setPaused(true));
    EXPECT_TRUE(engine.observerRenderSnapshot().parkPending);
    EXPECT_TRUE(engine.observerRenderSnapshot().followViewActive);
    EXPECT_FALSE(engine.observerRenderSnapshot().thirdPerson);
    EXPECT_TRUE(engine.timelinePreviewActive());

    engine.evaluateCameraPresentation();
    EXPECT_TRUE(engine.timelinePreviewActive());
    EXPECT_TRUE(engine.observerRenderSnapshot().followViewActive);
    EXPECT_FALSE(engine.observerRenderSnapshot().thirdPerson);
    EXPECT_TRUE(keyframe::wasPreviewCameraApplied());

    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    keyframe::setPreviewCameraApplied(false);
    engine.requestStop();
}

TEST(ReplayerTest, PausedDegradedFollowRetriesWithBackoffAndLatches) {
    DegradedFollowRetryState state;
    DegradedFollowKey const  key{
        .sessionId         = 1,
        .dimensionId       = 0,
        .bindingRevision   = 1,
        .subjectId         = -1,
        .runtimeId         = 42,
        .followActive      = true,
        .followingRecorder = true,
        .thirdPerson       = false,
        .paused            = true,
        .seekFinishCount   = 0,
    };
    auto const t0 = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};

    // Initial paused attempt runs immediately and schedules a 1s retry on failure.
    auto const initial = state.evaluate(key, t0);
    EXPECT_FALSE(initial.skip);
    EXPECT_FALSE(initial.retryDue);
    state.recordOutcome(key, true, initial.retryDue, t0);
    EXPECT_EQ(state.retries, 0u);
    EXPECT_EQ(state.retryAt, t0 + std::chrono::seconds{1});

    // Retry delays follow 1s -> 2s -> 4s backoff while paused.
    std::array<std::chrono::seconds, 3> const delays{
        std::chrono::seconds{1}, std::chrono::seconds{2}, std::chrono::seconds{4}
    };
    auto expectedAt = t0;
    for (size_t i = 0; i < delays.size(); ++i) {
        expectedAt += delays[i];
        auto const tooEarly = state.evaluate(key, expectedAt - std::chrono::milliseconds{1});
        EXPECT_TRUE(tooEarly.skip);
        EXPECT_FALSE(tooEarly.retryDue);

        auto const due = state.evaluate(key, expectedAt);
        EXPECT_FALSE(due.skip);
        EXPECT_TRUE(due.retryDue);
        state.recordOutcome(key, true, due.retryDue, expectedAt);
        EXPECT_EQ(state.retries, static_cast<uint32_t>(i + 1));
    }

    // After 3 consecutive retries, the same paused key stays latched.
    EXPECT_EQ(state.retryAt, std::chrono::steady_clock::time_point{});
    auto const latched = state.evaluate(key, expectedAt + std::chrono::hours{1});
    EXPECT_TRUE(latched.skip);
    EXPECT_FALSE(latched.retryDue);

    // Changing the key (or recovering) clears the latch.
    auto nextKey = key;
    ++nextKey.seekFinishCount;
    auto const changed = state.evaluate(nextKey, expectedAt);
    EXPECT_FALSE(changed.skip);
    EXPECT_FALSE(changed.retryDue);
    state.recordOutcome(nextKey, false, changed.retryDue, expectedAt);
    EXPECT_FALSE(state.key.has_value());
    EXPECT_EQ(state.retries, 0u);
}

TEST(ReplayerTest, PreviewFollowAndExportRetainCameraOwnershipDuringNativeEdit) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    engine.setFullscreenNativeControl(true, false);
    auto const timeline = makeConstantPreviewTimeline();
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
makeCustomThirdPersonAndLookAtTimeline(Replayer const& engine, int& entitySamplerCalls, int& validAnchorCalls) {
    state::editing::model::EditorStateExt project;
    project.totalTicks = 200;

    // Checked first by shotAt(): the look-at interval spans the clip.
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
    lookAtTrack.keysByTick.emplace(10, lookAtKf);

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

struct ScopedPreviewCameraTimeline {
    std::shared_ptr<keyframe::CameraTimelineEvaluator> timeline;

    explicit ScopedPreviewCameraTimeline(std::shared_ptr<keyframe::CameraTimelineEvaluator> activeTimeline)
        : timeline(std::move(activeTimeline)) {}
    ScopedPreviewCameraTimeline(ScopedPreviewCameraTimeline const&)            = delete;
    ScopedPreviewCameraTimeline& operator=(ScopedPreviewCameraTimeline const&) = delete;
    ~ScopedPreviewCameraTimeline() { reset(); }

    void reset() {
        if (!timeline) {
            return;
        }
        keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
        keyframe::setPreviewCameraApplied(false);
        timeline.reset();
    }
};

TEST(ReplayerTest, ClientTickPreviewSamplesCustomThirdPersonAndLookAtWithoutDeadlock) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    ScopedPreviewCameraTimeline previewTimeline(timeline);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    fake::clearTrace(ctx);
    // Each step publishes time before and after advancing, native follow state, and one camera pose.
    constexpr int presentationsPerStep = 4;
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_GE(entitySamplerCalls, 1);
    EXPECT_GE(validAnchorCalls, 1);
    EXPECT_EQ(calls(ctx, "applyPresentation"), presentationsPerStep);
    ASSERT_TRUE(engine.observerRenderSnapshot().evaluatedCamera);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    int const callsAfterCustomTp = entitySamplerCalls;
    int const anchorsAfterCustom = validAnchorCalls;
    driveTick(engine);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    EXPECT_GT(entitySamplerCalls, callsAfterCustomTp);
    EXPECT_GT(validAnchorCalls, anchorsAfterCustom);
    EXPECT_EQ(calls(ctx, "applyPresentation"), 2 * presentationsPerStep);
    ASSERT_TRUE(engine.observerRenderSnapshot().evaluatedCamera);
    auto const pose = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(pose);
    EXPECT_NEAR(pose->position.x, 0.0f, 1e-3f);
    EXPECT_NEAR(pose->position.y, 75.0f, 1e-3f);
    EXPECT_NEAR(pose->position.z, 0.0f, 1e-3f);
    previewTimeline.reset();
    engine.requestStop();
}

TEST(ReplayerTest, ClientTickSkipsPreviewCameraAndSamplingDuringActiveExport) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    fake::clearTrace(ctx);
    ASSERT_TRUE(engine.setPaused(false));
    int        entitySamplerCalls = 0;
    int        validAnchorCalls   = 0;
    auto const timeline = makeCustomThirdPersonAndLookAtTimeline(engine, entitySamplerCalls, validAnchorCalls);
    ScopedPreviewCameraTimeline previewTimeline(timeline);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    driveTick(engine);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    ASSERT_TRUE(engine.beginExportTimeline(2));
    ASSERT_TRUE(fake::replayState(ctx).simulation.exportTimeline);
    keyframe::CameraRenderState const exportPose{500.0f, 120.0f, -300.0f, 33.0f, -12.0f, 0.0f, 50.0f};
    engine.updateExportObserver(exportPose);
    fake::clearTrace(ctx);
    int const before = entitySamplerCalls;
    settleSeek(engine);
    EXPECT_EQ(entitySamplerCalls, before);
    ASSERT_EQ(fake::replayState(ctx).view.camera.mode, game::CameraMode::ExportDriven);
    ASSERT_TRUE(fake::activeCameraOverride(ctx));
    EXPECT_FLOAT_EQ(fake::activeCameraOverride(ctx)->position.x, exportPose.x);
    // World time: tick entry, advances to ticks 1 and 2 after snapshot reload, seek landing, then post-seek sync.
    EXPECT_EQ(calls(ctx, "applyPresentation"), 5);
    ASSERT_TRUE(engine.finishExportTimelineInitialization());
    auto const beforeTick = calls(ctx, "applyPresentation");
    // Finishing initialization runs the post-seek time sync once more.
    EXPECT_EQ(beforeTick, 6);
    driveTick(engine);
    EXPECT_EQ(entitySamplerCalls, before);
    // Only tick-entry time changes. The export observer already committed pose and follow state together.
    EXPECT_EQ(calls(ctx, "applyPresentation"), beforeTick + 1);
    EXPECT_FALSE(engine.observerRenderSnapshot().evaluatedCamera);
    EXPECT_EQ(fake::replayState(ctx).view.camera.mode, game::CameraMode::ExportDriven);
    auto const pose = fake::activeCameraOverride(ctx);
    ASSERT_TRUE(pose);
    EXPECT_FLOAT_EQ(pose->position.x, 500.0f);
    EXPECT_FLOAT_EQ(pose->position.y, 120.0f);
    EXPECT_FLOAT_EQ(pose->position.z, -300.0f);
    engine.endExportTimeline();
    EXPECT_EQ(engine.exportPhase(), ReplayExportTimelinePhase::Inactive);
    previewTimeline.reset();
    engine.requestStop();
}

TEST(ReplayCameraControllerTest, UnrelatedAudioEditPreservesPausedRelease) {
    ReplaySession session;
    auto&         activeCtx = game::activeContext();
    auto const    previousStorageResult = game::system::storagePaths(activeCtx);
    struct RestoreStorage {
        game::Context&     ctx;
        game::StoragePaths previous;
        ~RestoreStorage() { fake::setStoragePaths(ctx, std::move(previous)); }
    } restoreStorage{
        activeCtx,
        game::isOk(previousStorageResult) ? std::get<game::StoragePaths>(previousStorageResult) : game::StoragePaths{},
    };
    {
        auto const root = util::pathToUtf8(session.dir.path());
        fake::setStoragePaths(
            activeCtx,
            {
                .root    = root,
                .replays = root,
                .cache   = util::pathToUtf8(session.dir.child("cache")),
                .config  = util::pathToUtf8(session.dir.child("config")),
                .exports = util::pathToUtf8(session.dir.child("exports")),
            }
        );
    }
    struct RestoreCatalog {
        playback::i18n::Catalog& catalog;
        explicit RestoreCatalog(playback::i18n::Catalog& c) : catalog(c) {
            (void)catalog.loadLocaleJson(
                "en_US",
                R"({
                    "playback": {
                        "refactorEditor": {
                            "defaults": {
                                "camera": "Camera {}",
                                "clip": "Clip {}",
                                "scene": "Scene {}",
                                "sceneCopy": "{} Copy"
                            },
                            "audio": {
                                "defaultTrackName": "Audio {}"
                            }
                        }
                    }
                })"
            );
            catalog.setActiveLocale("en_US");
        }
        ~RestoreCatalog() { catalog.clear(); }
    } restoreCatalog{playback::i18n::Catalog::instance()};
    auto&         engine = session.engine;
    std::string   err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);

    exporting::ExportSession exports(session.env.ctx, engine);
    state::EditorContext     context(engine);
    state::EditorController  editor(context, engine, exports);

    editor.tick(true);
    state::EditorAction addCam{};
    addCam.type = state::EditorActionType::AddFreeCamera;
    addCam.name = "Cam1";
    context.submit(std::move(addCam));
    editor.tick(true);
    auto const camSnap = context.snapshot();
    ASSERT_TRUE(camSnap.project);
    ASSERT_FALSE(camSnap.project->cameras.empty());
    auto const camId = camSnap.project->cameras.front().id;

    state::EditorAction addKey{};
    addKey.type = state::EditorActionType::AddCameraKeyframe;
    addKey.id   = camId;
    addKey.tick = 0;
    state::editing::model::CameraKeyframe kf;
    kf.mode         = state::editing::model::CameraKeyframeMode::FirstPerson;
    addKey.keyframe = kf;
    context.submit(std::move(addKey));
    editor.tick(true);

    auto const genAfterCamera = keyframe::previewTimelineGeneration();
    ASSERT_GT(genAfterCamera, 0u);

    ReplayCameraController cam;
    cam.setFullscreenNativeControl(true, false);
    keyframe::CameraRenderState eye{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 0.0f, 70.0f};
    auto const                  sampleEye =
        [&](ReplaySampleTime const&, std::string const&) -> std::optional<keyframe::CameraRenderState> { return eye; };
    LivePose                           live{10.0f, 70.0f, 20.0f, 0.0f, 0.0f, 70.0f, true, true, true};
    ReplayCameraController::FrameInput in{.isPaused = false};
    auto                               eval = [&]() {
        return cam.evaluateFrame(true, false, ReplaySampleTime{0, 1}, std::nullopt, sampleEye, live, {}, {}, {}, in);
    };

    ASSERT_TRUE(eval().applyOverride);
    in.isPaused = true;
    ASSERT_TRUE(eval().applyOverride);
    live.x = 18.0f;
    ASSERT_TRUE(eval().clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Audio track creation, mute, and volume edits must NOT republish the camera timeline or re-enter 1P.
    state::EditorAction addAudio{};
    addAudio.type = state::EditorActionType::AddAudioTrack;
    addAudio.name = "BGM";
    context.submit(std::move(addAudio));
    editor.tick(true);
    auto const audioSnap = context.snapshot();
    ASSERT_TRUE(audioSnap.project);
    ASSERT_FALSE(audioSnap.project->audioTracks.empty());
    auto const audioId = audioSnap.project->audioTracks.front().id;

    state::EditorAction muteAudio{};
    muteAudio.type  = state::EditorActionType::SetAudioTrackMuted;
    muteAudio.id    = audioId;
    muteAudio.value = true;
    context.submit(std::move(muteAudio));
    editor.tick(true);

    state::EditorAction volAudio{};
    volAudio.type   = state::EditorActionType::SetAudioTrackVolume;
    volAudio.id     = audioId;
    volAudio.volume = 0.5f;
    context.submit(std::move(volAudio));
    editor.tick(true);

    EXPECT_EQ(keyframe::previewTimelineGeneration(), genAfterCamera);
    auto const stillFree = eval();
    EXPECT_FALSE(stillFree.applyOverride);
    EXPECT_FALSE(stillFree.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Explicit 1P camera re-select while paused keeps free-cam until playback resumes.
    state::EditorAction reselect{};
    reselect.type = state::EditorActionType::SetPreviewCamera;
    reselect.id   = camId;
    context.submit(std::move(reselect));
    editor.tick(true);

    auto const genAfterReselect = keyframe::previewTimelineGeneration();
    EXPECT_GT(genAfterReselect, genAfterCamera);
    auto const stillReleased = eval();
    EXPECT_FALSE(stillReleased.applyOverride);
    EXPECT_FALSE(stillReleased.clearOverride);
    EXPECT_FALSE(cam.timelinePreviewActive());

    // Resuming playback enters the re-selected 1P camera.
    in.isPaused = false;
    auto const resumed = eval();
    EXPECT_TRUE(resumed.applyOverride);
    EXPECT_FALSE(resumed.clearOverride);
    EXPECT_TRUE(cam.timelinePreviewActive());

    // Speed and timelapse track edits affect precomputed unscaled camera spans and must republish.
    state::EditorAction addSpeed{};
    addSpeed.type       = state::EditorActionType::AddSpeedKeyframe;
    addSpeed.tick       = 0;
    addSpeed.speedValue = 2.0f;
    context.submit(std::move(addSpeed));
    editor.tick(true);
    auto const genAfterSpeed = keyframe::previewTimelineGeneration();
    EXPECT_GT(genAfterSpeed, genAfterReselect);

    state::EditorAction addTimelapseStart{};
    addTimelapseStart.type          = state::EditorActionType::AddTimelapseKeyframe;
    addTimelapseStart.tick          = 0;
    addTimelapseStart.secondaryTick = 10;
    context.submit(std::move(addTimelapseStart));
    editor.tick(true);
    state::EditorAction addTimelapseEnd{};
    addTimelapseEnd.type          = state::EditorActionType::AddTimelapseKeyframe;
    addTimelapseEnd.tick          = 2;
    addTimelapseEnd.secondaryTick = 20;
    context.submit(std::move(addTimelapseEnd));
    editor.tick(true);
    EXPECT_GT(keyframe::previewTimelineGeneration(), genAfterSpeed);

    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview);
    keyframe::setPreviewCameraApplied(false);
}

TEST(ReplayerTest, EditorContextRevisionAndSubmitBackCompat) {
    ReplaySession        session;
    state::EditorContext context(session.engine);

    EXPECT_EQ(context.revision(), 0u);
    EXPECT_EQ(context.frameSeq(), 0u);
    context.publish(state::EditorState{});
    EXPECT_EQ(context.revision(), 1u);
    EXPECT_EQ(context.frameSeq(), 1u);
    context.publish(state::EditorState{});
    EXPECT_EQ(context.revision(), 1u);
    EXPECT_EQ(context.frameSeq(), 2u);
    state::EditorState visible{};
    visible.editorVisible = true;
    context.publish(visible);
    EXPECT_EQ(context.revision(), 2u);
    EXPECT_EQ(context.frameSeq(), 3u);

    state::EditorAction action{};
    action.type = state::EditorActionType::ToggleEditorUi;
    context.submit(action);
    auto const actions = context.takeActions();
    ASSERT_EQ(actions.size(), 1u);
    EXPECT_EQ(actions.front().type, state::EditorActionType::ToggleEditorUi);

    context.submit(action);
    context.reset();
    EXPECT_EQ(context.revision(), 3u);
    EXPECT_TRUE(context.takeActions().empty());
}

namespace {

struct ScopedActiveStoragePaths {
    game::Context&     ctx;
    game::StoragePaths previous;

    explicit ScopedActiveStoragePaths(std::filesystem::path const& rootDir)
        : ctx(game::activeContext()) {
        auto const existing = game::system::storagePaths(ctx);
        if (game::isOk(existing)) previous = std::get<game::StoragePaths>(existing);
        auto const root = util::pathToUtf8(rootDir);
        fake::setStoragePaths(
            ctx,
            {
                .root    = root,
                .replays = root,
                .cache   = util::pathToUtf8(rootDir / "cache"),
                .config  = util::pathToUtf8(rootDir / "config"),
                .exports = util::pathToUtf8(rootDir / "exports"),
            }
        );
    }

    ~ScopedActiveStoragePaths() { fake::setStoragePaths(ctx, std::move(previous)); }
};

} // namespace

TEST(ReplayerTest, EditorControllerEnforcesRevisionAndIdempotencyReceipts) {
    ReplaySession            session;
    ScopedActiveStoragePaths storageGuard(session.dir.path());
    auto&                    engine = session.engine;
    std::string              err;
    ASSERT_TRUE(writeMultiTickRecordedMotionArchive(session.path, &err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);

    exporting::ExportSession exports(session.env.ctx, engine);
    state::EditorContext     context(engine);
    state::EditorController  editor(context, engine, exports);

    editor.tick(true);
    auto const initialRev = context.revision();
    EXPECT_GT(initialRev, 0u);
    ASSERT_TRUE(context.snapshot().project);
    const std::size_t initialCameraCount = context.snapshot().project->cameras.size();

    state::EditorAction addCam{};
    addCam.type = state::EditorActionType::AddFreeCamera;
    addCam.name = "StaleCam";
    context.submitCommand(state::CommandEnvelope{
        .action            = addCam,
        .request_id        = "req-stale",
        .expected_revision = initialRev + 99,
        .idempotency_key   = "idem-rev-retry",
    });
    editor.tick(true);

    auto const staleReceipt = context.findReceipt("req-stale");
    ASSERT_TRUE(staleReceipt.has_value());
    EXPECT_EQ(staleReceipt->status, state::CommandStatus::Rejected);
    ASSERT_TRUE(staleReceipt->error.has_value());
    EXPECT_EQ(staleReceipt->error->code, state::kRevisionConflict);
    EXPECT_EQ(staleReceipt->error->next_action, "control.snapshot");
    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount);

    // Transient REVISION_CONFLICT must NOT be cached: retrying the same idempotency_key with a fresh revision succeeds.
    context.submitCommand(state::CommandEnvelope{
        .action            = addCam,
        .request_id        = "req-rev-retry-ok",
        .expected_revision = context.revision(),
        .idempotency_key   = "idem-rev-retry",
    });
    editor.tick(true);
    auto const retryOkReceipt = context.findReceipt("req-rev-retry-ok");
    ASSERT_TRUE(retryOkReceipt.has_value());
    EXPECT_EQ(retryOkReceipt->status, state::CommandStatus::Executed);
    EXPECT_FALSE(retryOkReceipt->error.has_value());
    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount + 1u);

    // Same-batch duplicate idempotency_key: same payload returns 409 conflict; different payload returns 422 mismatch.
    state::EditorAction addOnce{};
    addOnce.type = state::EditorActionType::AddFreeCamera;
    addOnce.name = "IdemCam";
    state::EditorAction addDifferent{};
    addDifferent.type = state::EditorActionType::AddFreeCamera;
    addDifferent.name = "DifferentCam";
    context.submitCommand(state::CommandEnvelope{
        .action          = addOnce,
        .request_id      = "req-idem-1",
        .idempotency_key = "idem-add-cam",
    });
    context.submitCommand(state::CommandEnvelope{
        .action          = addOnce,
        .request_id      = "req-idem-dup-batch",
        .idempotency_key = "idem-add-cam",
    });
    context.submitCommand(state::CommandEnvelope{
        .action          = addDifferent,
        .request_id      = "req-idem-mismatch-inflight",
        .idempotency_key = "idem-add-cam",
    });
    editor.tick(true);

    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount + 2u);
    auto const firstReceipt = context.findReceipt("req-idem-1");
    ASSERT_TRUE(firstReceipt.has_value());
    EXPECT_EQ(firstReceipt->status, state::CommandStatus::Executed);
    auto const dupBatchReceipt = context.findReceipt("req-idem-dup-batch");
    ASSERT_TRUE(dupBatchReceipt.has_value());
    EXPECT_EQ(dupBatchReceipt->status, state::CommandStatus::Rejected);
    ASSERT_TRUE(dupBatchReceipt->error.has_value());
    EXPECT_EQ(dupBatchReceipt->error->code, state::kIdempotencyConflict);
    auto const mismatchInflightReceipt = context.findReceipt("req-idem-mismatch-inflight");
    ASSERT_TRUE(mismatchInflightReceipt.has_value());
    EXPECT_EQ(mismatchInflightReceipt->status, state::CommandStatus::Rejected);
    ASSERT_TRUE(mismatchInflightReceipt->error.has_value());
    EXPECT_EQ(mismatchInflightReceipt->error->code, state::kIdempotencyPayloadMismatch);

    // Post-execution duplicate idempotency_key replays cached receipt for matching payload,
    // and rejects mismatched payload with kIdempotencyPayloadMismatch.
    context.submitCommand(state::CommandEnvelope{
        .action          = addOnce,
        .request_id      = "req-idem-2",
        .idempotency_key = "idem-add-cam",
    });
    context.submitCommand(state::CommandEnvelope{
        .action          = addDifferent,
        .request_id      = "req-idem-mismatch-cached",
        .idempotency_key = "idem-add-cam",
    });
    editor.tick(true);

    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount + 2u);
    auto const replayReceipt = context.findReceipt("req-idem-2");
    ASSERT_TRUE(replayReceipt.has_value());
    EXPECT_EQ(replayReceipt->status, state::CommandStatus::Executed);
    EXPECT_EQ(replayReceipt->revision, firstReceipt->revision);
    EXPECT_FALSE(replayReceipt->error.has_value());
    auto const mismatchCachedReceipt = context.findReceipt("req-idem-mismatch-cached");
    ASSERT_TRUE(mismatchCachedReceipt.has_value());
    EXPECT_EQ(mismatchCachedReceipt->status, state::CommandStatus::Rejected);
    ASSERT_TRUE(mismatchCachedReceipt->error.has_value());
    EXPECT_EQ(mismatchCachedReceipt->error->code, state::kIdempotencyPayloadMismatch);

    // Failed EditorController actions must report Rejected, never fake Executed.
    state::EditorAction missingTeleport{};
    missingTeleport.type = state::EditorActionType::TeleportToEntity;
    missingTeleport.id   = "entity:999999";
    context.submitCommand(state::CommandEnvelope{
        .action     = missingTeleport,
        .request_id = "req-fail-teleport",
    });
    state::EditorAction openWhileActive{};
    openWhileActive.type = state::EditorActionType::OpenReplayBrowser;
    context.submitCommand(state::CommandEnvelope{
        .action     = openWhileActive,
        .request_id = "req-fail-browser",
    });
    state::EditorAction loadEmpty{};
    loadEmpty.type = state::EditorActionType::LoadProject;
    context.submitCommand(state::CommandEnvelope{
        .action     = loadEmpty,
        .request_id = "req-fail-load",
    });
    state::EditorAction badPreview{};
    badPreview.type = state::EditorActionType::SetPreviewCamera;
    badPreview.id   = "missing-preview-cam";
    context.submitCommand(state::CommandEnvelope{
        .action     = badPreview,
        .request_id = "req-fail-preview",
    });
    editor.tick(true);

    for (char const* reqId : {"req-fail-teleport", "req-fail-browser", "req-fail-load", "req-fail-preview"}) {
        auto const r = context.findReceipt(reqId);
        ASSERT_TRUE(r.has_value()) << reqId;
        EXPECT_EQ(r->status, state::CommandStatus::Rejected) << reqId;
        ASSERT_TRUE(r->error.has_value()) << reqId;
        EXPECT_FALSE(r->error->code.empty()) << reqId;
    }

    // reset() clears receipts/idempotency cache and increments revision().
    auto const revBeforeReset = context.revision();
    context.reset();
    EXPECT_GT(context.revision(), revBeforeReset);
    EXPECT_FALSE(context.findReceipt("req-idem-1").has_value());
    editor.tick(true);
    auto const camsBeforeReexec = context.snapshot().project->cameras.size();
    context.submitCommand(state::CommandEnvelope{
        .action          = addOnce,
        .request_id      = "req-idem-after-reset",
        .idempotency_key = "idem-add-cam",
    });
    editor.tick(true);
    auto const afterResetReceipt = context.findReceipt("req-idem-after-reset");
    ASSERT_TRUE(afterResetReceipt.has_value());
    EXPECT_EQ(afterResetReceipt->status, state::CommandStatus::Executed);
    EXPECT_EQ(context.snapshot().project->cameras.size(), camsBeforeReexec + 1u);
}

TEST(ReplayerTest, EditorControllerRejectsNonWhitelistedActionsWhileExportActive) {
    ReplaySession            session;
    ScopedActiveStoragePaths storageGuard(session.dir.path());
    auto&                    engine = session.engine;
    auto&                    ctx    = session.env.ctx;
    testing::ScopedTempDir   dir;
    auto const               archivePath = dir.child("export_contract.playback");
    PlaybackArchiveWriter    writer;
    writer.begin({"ExportContract", "1.26.60", 944}, {.dimensionId = 0, .dimensionName = "overworld"});
    for (int i = 0; i < 40; ++i) writer.recordTick();
    std::string err;
    ASSERT_TRUE(writer.finishAndSave(archivePath, &err)) << err;
    fake::setSurfaceMetrics(ctx, {16, 16});
    ASSERT_TRUE(engine.start(archivePath));
    makeReadyReplayWorld(engine);
    while (fake::runNextTask(ctx)) {}
    for (int i = 0; i < 16 && !engine.isReadyForExport(); ++i) {
        driveTick(engine);
        driveUpdate(engine);
        while (fake::runNextTask(ctx)) {}
    }
    ASSERT_TRUE(engine.isReadyForExport());

    exporting::ExportSession              exports(ctx, engine);
    exporting::ExportSettings             settings;
    state::editing::model::EditorStateExt project;
    project.totalTicks       = 40;
    settings.outputDirectory = dir.path();
    settings.container       = exporting::ExportContainer::PngSequence;
    settings.videoCodec      = exporting::ExportVideoCodec::Png;
    settings.rangeMode       = exporting::ExportRangeMode::SequenceInOut;
    settings.endTick         = 40;
    settings.frameRate       = {1, 1};
    settings.audio           = false;
    settings.externalAudio   = false;
    ASSERT_TRUE(exports.startExport(settings, project));
    ASSERT_TRUE(exports.isExportActive());

    state::EditorContext    context(engine);
    state::EditorController editor(context, engine, exports);
    editor.tick(true);
    ASSERT_TRUE(context.snapshot().project);
    const std::size_t initialCameraCount = context.snapshot().project->cameras.size();

    state::EditorAction addCam{};
    addCam.type = state::EditorActionType::AddFreeCamera;
    addCam.name = "BlockedCam";
    context.submitCommand(state::CommandEnvelope{
        .action          = addCam,
        .request_id      = "req-blocked",
        .idempotency_key = "idem-export-retry",
    });
    editor.tick(true);

    auto const blockedReceipt = context.findReceipt("req-blocked");
    ASSERT_TRUE(blockedReceipt.has_value());
    EXPECT_EQ(blockedReceipt->status, state::CommandStatus::Rejected);
    ASSERT_TRUE(blockedReceipt->error.has_value());
    EXPECT_EQ(blockedReceipt->error->code, state::kExportActive);
    EXPECT_EQ(blockedReceipt->error->next_action, "export.status");
    EXPECT_EQ(blockedReceipt->error->valid_options.size(), 4u);
    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount);

    context.submitCommand(state::CommandEnvelope{
        .action     = {state::EditorActionType::PauseExport},
        .request_id = "req-pause-export",
    });
    editor.tick(true);
    auto const pauseReceipt = context.findReceipt("req-pause-export");
    ASSERT_TRUE(pauseReceipt.has_value());
    EXPECT_EQ(pauseReceipt->status, state::CommandStatus::Executed);
    EXPECT_FALSE(pauseReceipt->error.has_value());

    context.submitCommand(state::CommandEnvelope{
        .action     = {state::EditorActionType::CancelExport},
        .request_id = "req-cancel-export",
    });
    editor.tick(true);
    auto const cancelReceipt = context.findReceipt("req-cancel-export");
    ASSERT_TRUE(cancelReceipt.has_value());
    EXPECT_EQ(cancelReceipt->status, state::CommandStatus::Executed);

    auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (exports.isExportActive() && std::chrono::steady_clock::now() < deadline) {
        while (fake::runNextTask(ctx)) {}
        driveUpdate(engine);
        exports.onClientUpdate({game::system::steadyNowNs(ctx), game::client::sessionState(ctx).guard});
        std::this_thread::yield();
    }
    EXPECT_FALSE(exports.isExportActive());

    // Transient EXPORT_ACTIVE must NOT be cached: retrying the same idempotency_key after export ends succeeds.
    context.submitCommand(state::CommandEnvelope{
        .action          = addCam,
        .request_id      = "req-after-export",
        .idempotency_key = "idem-export-retry",
    });
    editor.tick(true);
    auto const afterExportReceipt = context.findReceipt("req-after-export");
    ASSERT_TRUE(afterExportReceipt.has_value());
    EXPECT_EQ(afterExportReceipt->status, state::CommandStatus::Executed);
    EXPECT_FALSE(afterExportReceipt->error.has_value());
    ASSERT_TRUE(context.snapshot().project);
    EXPECT_EQ(context.snapshot().project->cameras.size(), initialCameraCount + 1u);
}

TEST(ReplayerTest, StagedReloadPropagatesPackAndScheduleFailures) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    std::string err;
    setPackOptOut(ctx, false);
    ASSERT_TRUE(writeMultiChunkR2Archive(session.path, 5, 1, false, &err)) << err;
    ASSERT_TRUE(embedTestPack(ctx, session.path, err)) << err;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    ASSERT_EQ(calls(ctx, "mountResourcePacks"), 1);
    session.inPlaceReload();
    fake::failNextReplayCall(ctx, "unmountResourcePacks");
    EXPECT_FALSE(engine.requestReloadCurrentReplay(2));
    EXPECT_TRUE(engine.isActive());
    EXPECT_EQ(engine.getTotalTicks(), 5);
    EXPECT_FALSE(WorldSync(ctx).schedulePendingReload({}, 2, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_FALSE(engine.hasPendingReload());
}

TEST(ReplayerTest, SnapshotQueriesRemainConsistentUnderConcurrentReads) {
    testing::ScopedTempDir dir;

    std::string err;
    auto const  path = dir.child("concurrent_snapshot_reads.playback");
    ASSERT_TRUE(writeMultiChunkR2Archive(path, 6, 3, false, &err, false, true)) << err;

    ReplayTestContext gameTest;
    Replayer      engine(gameTest.ctx);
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
            if (engine.isDimensionTransitionPending()) completeDimension(engine);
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
TEST(ReplayerTest, FailedInitialSnapshotPrimeNotifiesAndRetriesWithoutAdvancing) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    session.launch(8, 1, false, false, SnapshotTerrain::Initial);
    // Join without the initial client tick: the dimension fault must precede priming.
    makeReadyReplayWorld(ctx);
    engine.onSessionChanged(game::client::sessionState(ctx));
    for (int i = 0; i < 4 && !engine.hasJoinedReplayWorld(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        driveUpdate(engine);
    }
    ASSERT_TRUE(engine.hasJoinedReplayWorld());
    auto world        = game::client::sessionState(ctx);
    world.guard.dimensionId = 1;
    fake::setSessionState(ctx, world);
    engine.onSessionChanged(world);
    fake::failNextReplayCall(ctx, "changeDimension");
    driveTick(engine);
    EXPECT_FALSE(engine.isActive());
    EXPECT_EQ(engine.appliedTick(), 0);
    EXPECT_TRUE(nativePackets(ctx).empty());
    EXPECT_FALSE(fake::logMessages(ctx).empty());
    finishWorldCleanup(engine);
    ASSERT_FALSE(engine.isReplayWorldTransitioning());
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    drainCommittedTick(engine);
    EXPECT_TRUE(engine.isActive());
    EXPECT_EQ(engine.appliedTick(), 0);
    EXPECT_EQ(nativePackets(ctx).size(), 1u);
}

TEST(ReplayerTest, FailedSeekAndFailedStepStopBeforeDeliveringNextTick) {
    for (bool seek : {false, true}) {
        ReplaySession session;
        session.start(2, 2, true);
        auto& engine = session.engine;
        auto& ctx    = session.env.ctx;
        ASSERT_TRUE(engine.setPaused(false));
        driveTicks(engine, 2);
        ASSERT_EQ(engine.appliedTick(), 2);
        fake::failNextReplayCall(ctx, "changeDimension");
        if (seek) engine.requestSeek(3);
        driveTick(engine);
        EXPECT_FALSE(engine.isActive());
        EXPECT_FALSE(engine.isSeekPending());
        EXPECT_FALSE(fake::logMessages(ctx).empty());
        EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock).size(), 2u);
    }
}

TEST(ReplayerTest, ClientTickMidTickInterruptAdvancesPlayheadOnlyByCommittedTicks) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    startInterruptedReplay(session, 2);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    ASSERT_TRUE(engine.isDimensionTransitionPending());
    EXPECT_EQ(engine.appliedTick(), 1);
    EXPECT_EQ(engine.getCurrentTick(), 1);
    EXPECT_EQ(calls(ctx, "changeDimension"), 1);
    completeDimension(engine);
    driveTick(engine);
    driveUpdate(engine);
    EXPECT_EQ(engine.appliedTick(), 2);
    EXPECT_EQ(engine.getCurrentTick(), 2);
    drainCommittedTick(engine);
    EXPECT_EQ(packets(ctx, PacketIds::UpdateBlock), (std::vector<std::string>{"1", "2"}));
}

TEST(ReplayerTest, SeekAndAdvanceToTotalTicksWorkCleanly) {
    ReplaySession session;
    auto&         engine = session.engine;
    session.start(8, 1);
    engine.requestSeek(8);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 8);
    EXPECT_EQ(engine.appliedTick(), 8);
    EXPECT_TRUE(engine.isPaused());
    engine.requestSeek(7);
    settleSeek(engine);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 2);
    EXPECT_EQ(engine.getCurrentTick(), 8);
    EXPECT_EQ(engine.appliedTick(), 8);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_FALSE(engine.isSeekDrainPending());
}

TEST(ReplayerTest, OrdinarySeekLandsPausedWhileFreezeJumpResumesPlayback) {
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
        EXPECT_EQ(engine.appliedTick(), target);
        EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
    }
    engine.setPreviewFreezeTrack(freezeFromTickTwoUntilFive());
    ASSERT_TRUE(engine.setPaused(false));
    auto const count = engine.seekFinishCount();
    driveTicks(engine, 3);
    landFreezeJump(engine);
    EXPECT_EQ(engine.seekFinishCount(), count + 1);
    EXPECT_FALSE(engine.isPaused());
    EXPECT_EQ(engine.appliedTick(), 5);
    EXPECT_EQ(engine.getCurrentTick(), 5);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 6);
    EXPECT_EQ(engine.appliedTick(), 6);
}

TEST(ReplayerTest, ClientTickAutoPauseAtEndNotifiesDriverOnce) {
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
        EXPECT_EQ(engine.appliedTick(), 8);
        EXPECT_EQ(calls(ctx, "setSimulationMode"), 1);
    }
}

TEST(ReplayerTest, MissingClientTickBlocksArchiveAndLiveStartWithDiagnostic) {
    ReplaySession session;
    auto&         ctx    = session.env.ctx;
    auto&         engine = session.engine;
    std::string   error;
    ASSERT_TRUE(writeMultiChunkR2Archive(session.path, 8, 1, false, &error)) << error;
    auto caps                 = game::client::capabilities(ctx);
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

TEST(ReplayerTest, PendingSeekStaysUnconsumedAcrossUpdatesUntilClientTick) {
    ReplaySession session;
    session.start(20, 1);
    auto&      engine  = session.engine;
    auto const applied = engine.appliedTick();
    engine.requestSeek(7);
    for (int i = 0; i < 20; ++i) {
        driveUpdate(engine);
        ASSERT_TRUE(engine.isSeekPending());
        EXPECT_EQ(engine.appliedTick(), applied);
        EXPECT_EQ(engine.seekFinishCount(), 0u);
    }
    driveTick(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 7);
    EXPECT_EQ(engine.appliedTick(), 7);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
    EXPECT_TRUE(engine.isPaused());
    EXPECT_FALSE(engine.isSeekDrainPending());
}

TEST(ReplayerTest, ConcurrentSeekRequestsSettleAfterControlPlaneDrain) {
    ReplaySession session;
    session.start(40, 1);
    auto& engine = session.engine;
    engine.requestSeek(4);
    for (int i = 0; i < 16 && engine.isSeekPending(); ++i) driveTick(engine);
    ASSERT_EQ(engine.seekFinishCount(), 1u);
    ASSERT_TRUE(engine.isSeekDrainPending());
    setWorldReady(session.env.ctx, false);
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
        EXPECT_EQ(engine.appliedTick(), 4);
    }
    requester.join();
    ASSERT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.appliedTick(), 4);
    setWorldReady(session.env.ctx, true);
    driveUpdate(engine);
    settleSeek(engine);
    EXPECT_EQ(engine.getCurrentTick(), 24);
    EXPECT_EQ(engine.appliedTick(), 24);
    EXPECT_EQ(engine.seekFinishCount(), 2u);
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    EXPECT_EQ(engine.appliedTick(), 25);
}

TEST(ReplayerTest, DeterministicTickTracesAgreeAcrossProviderProfiles) {
    testing::ScopedTempDir dir;
    auto const             path = dir.child("provider_profiles.playback");
    std::string            error;
    ASSERT_TRUE(writeMultiChunkR2Archive(path, 8, 2, false, &error, true, true, SnapshotTerrain::Initial)) << error;

    using TickTrace = std::vector<std::tuple<std::size_t, int, int, bool, uint64_t, std::size_t, std::size_t>>;
    auto const run  = [&](bool native, TickTrace& trace) {
        ReplayTestContext env;
        auto&             ctx = env.ctx;
        useClientObserver(ctx);
        if (native) {
            loadColumn(ctx, 0, 0);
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
        Replayer engine(ctx);
        ASSERT_TRUE(engine.start(path));
        makeReadyReplayWorld(engine);
        auto const tick = [&] {
            for (int frame = 0; frame < (native ? 1 : 6); ++frame) driveUpdate(engine);
            driveTick(engine);
            trace.emplace_back(
                trace.size(),
                engine.getCurrentTick(),
                engine.appliedTick(),
                engine.isPaused(),
                engine.seekFinishCount(),
                engine.replayPlayers().size(),
                engine.replayEntities().size()
            );
        };
        tick();
        ASSERT_TRUE(engine.isReplayWorldReady());
        ASSERT_EQ(game::isOk(game::view::readRenderedCamera(ctx, game::client::sessionState(ctx).guard)), native);
        ASSERT_TRUE(engine.captureClientCamera());
        auto const request = makeSubChunkRequestPacket(
            0,
            0,
            4,
            0,
            {
                SubChunkRequestOffset{0, 0, 0}
        }
        );
        auto const session = game::client::sessionState(ctx);
        game::PacketView packet;
        packet.guard        = session.guard;
        packet.connectionId = session.connectionId;
        packet.direction    = game::PacketDirection::Outbound;
        packet.packetId     = PacketIds::SubChunkRequestPacket;
        packet.payload      = request;
        engine.onPacket(packet);
        ASSERT_TRUE(engine.setPaused(false));
        tick();
        tick();
        ASSERT_EQ(engine.appliedTick(), 2);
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
                completeDimension(engine);
            }
            for (int i = 0; i < 4; ++i) tick();
            ASSERT_FALSE(engine.isSeekPending());
            ASSERT_FALSE(engine.isSeekDrainPending());
            EXPECT_TRUE(engine.isPaused());
            EXPECT_EQ(engine.getCurrentTick(), target);
            EXPECT_EQ(engine.appliedTick(), target);
        }
        ASSERT_EQ(engine.seekFinishCount(), 3u);
        ASSERT_EQ(game::client::sessionState(ctx).guard.dimensionId, 1);
        ASSERT_TRUE(engine.setPaused(false));
        tick();
        tick();
        EXPECT_EQ(engine.appliedTick(), 12);
    };
    TickTrace nativeTrace;
    TickTrace wireTrace;
    run(true, nativeTrace);
    run(false, wireTrace);
    ASSERT_EQ(nativeTrace.size(), 22u);
    EXPECT_EQ(nativeTrace, wireTrace);
}

TEST(ReplayerTest, ClientUpdateNeverAdvancesReplayTick) {
    ReplaySession session;
    session.start(200, 1);
    auto& engine = session.engine;
    ASSERT_TRUE(engine.setPaused(false));
    driveTick(engine);
    ASSERT_EQ(engine.getCurrentTick(), 1);
    for (int i = 0; i < 100; ++i) {
        driveUpdate(engine);
        EXPECT_EQ(engine.getCurrentTick(), 1);
        EXPECT_EQ(engine.appliedTick(), 1);
    }
    EXPECT_TRUE(packets(session.env.ctx, PacketIds::UpdateBlock).empty());
    drainCommittedTick(engine);
    EXPECT_EQ(packets(session.env.ctx, PacketIds::UpdateBlock).size(), 1u);
}

TEST(ReplayerTest, OnlyClientTickAdvancesPlayheadAndPausedHoldsTick) {
    ReplaySession session;
    session.start(20, 1);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    ASSERT_TRUE(engine.setPaused(false));
    for (int i = 1; i <= 5; ++i) {
        driveTick(engine);
        EXPECT_EQ(engine.getCurrentTick(), i);
        EXPECT_EQ(engine.appliedTick(), i);
    }
    ASSERT_TRUE(engine.setPaused(true));
    driveTicks(engine, 10);
    driveUpdate(engine);
    ASSERT_TRUE(engine.isReadyForExport());
    auto const sent = packets(ctx, PacketIds::UpdateBlock);
    ASSERT_EQ(sent.size(), 5u);
    EXPECT_EQ(sent.back(), "tick_pkt");
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.appliedTick(), 5);
}

TEST(ReplayerTest, SeekBlocksNormalAdvanceWhileDrainPending) {
    ReplaySession session;
    session.start(20, 1);
    auto& engine = session.engine;
    auto& ctx    = session.env.ctx;
    engine.requestSeek(4);
    for (int i = 0; i < 16 && engine.isSeekPending(); ++i) driveTick(engine);
    ASSERT_EQ(engine.seekFinishCount(), 1u);
    ASSERT_EQ(engine.appliedTick(), 4);
    ASSERT_EQ(engine.getCurrentTick(), 4);
    ASSERT_TRUE(engine.isSeekDrainPending());
    setWorldReady(ctx, false);
    ASSERT_TRUE(engine.setPaused(false));
    driveTicks(engine, 5);
    ASSERT_TRUE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.getCurrentTick(), 4);
    EXPECT_EQ(engine.appliedTick(), 4);
    setWorldReady(ctx, true);
    driveUpdate(engine);
    ASSERT_TRUE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.getCurrentTick(), 4);
    driveTick(engine);
    ASSERT_FALSE(engine.isSeekDrainPending());
    EXPECT_EQ(engine.getCurrentTick(), 5);
    EXPECT_EQ(engine.appliedTick(), 5);
}

TEST(ReplayerTest, CameraCaptureUnavailableNeverTreatsLivePoseAsFreeCamera) {
    ReplaySession session;
    auto&         engine = session.engine;
    auto&         ctx    = session.env.ctx;
    // Keep export readiness independent of packet injection while sampling each playing tick.
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{.displayName = "Camera", .gameVersion = "1.26.60", .protocolVersion = 944},
        PlaybackSnapshotContext{.x = 12.0f, .y = 65.0f, .z = -4.0f}
    );
    for (int i = 0; i < 20; ++i) writer.recordTick();
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(session.path, &error)) << error;
    ASSERT_TRUE(engine.start(session.path));
    makeReadyReplayWorld(engine);
    settleSeek(engine);
    WorldDriver camera(ctx);
    camera.enterLiveSession();
    game::CameraPose parked{
        {900.0f, 120.0f, -400.0f},
        135.0f,
        30.0f,
        0.0f,
        85.0f,
        true
    };
    auto const setPlayerPose = [&] {
        auto inputs = fake::recordingInputs(ctx);
        inputs.playerPose = game::PlayerPose{
            parked.position.x, parked.position.y, parked.position.z, parked.yaw, parked.pitch, parked.fov, parked.valid
        };
        fake::setRecordingInputs(ctx, std::move(inputs));
        auto const pose = game::view::readPlayerPose(ctx, game::client::sessionState(ctx).guard);
        ASSERT_TRUE(game::isOk(pose));
        ASSERT_TRUE(std::get<0>(pose).positionValid());
        EXPECT_FLOAT_EQ(std::get<0>(pose).x, parked.position.x);
    };
    setPlayerPose();
    ASSERT_FALSE(camera.captureClientCamera());
    auto const seed = engine.currentCameraViewpoint();
    ASSERT_TRUE(seed);
    ASSERT_NE(seed->x, parked.position.x);
    engine.setFullscreenNativeControl(true, true);
    for (bool paused : {true, false}) {
        ASSERT_TRUE(engine.setPaused(paused));
        for (int i = 0; i < 3; ++i) {
            parked.position.x += 1.0f;
            setPlayerPose();
            driveTick(engine);
            driveUpdate(engine);
            ASSERT_FALSE(camera.captureClientCamera());
            auto const view = engine.currentCameraViewpoint();
            ASSERT_TRUE(view);
            EXPECT_FLOAT_EQ(view->x, seed->x);
            EXPECT_FLOAT_EQ(view->yaw, seed->yaw);
            EXPECT_NE(view->x, parked.position.x);
        }
    }
}

TEST(UiSemanticTreeTest, DisabledByDefaultRecordsNothingAndReportsEmpty) {
    playback::state::UiSemanticTree tree;
    EXPECT_FALSE(tree.isEnabled());

    tree.beginFrame(42);
    tree.record(
        playback::state::UiWidgetNode{
            .path  = "editor/play",
            .id    = "btn_play",
            .label = "Play",
            .kind  = "button",
        }
    );
    tree.endFrame();

    EXPECT_EQ(tree.snapshot(), nullptr);
    auto const doc = nlohmann::json::parse(tree.toJson(), nullptr, false);
    ASSERT_FALSE(doc.is_discarded());
    EXPECT_FALSE(doc.at("enabled").get<bool>());
    EXPECT_EQ(doc.at("frame").get<std::uint64_t>(), 0u);
    EXPECT_EQ(doc.at("count").get<std::size_t>(), 0u);
    EXPECT_FALSE(doc.at("truncated").get<bool>());
    EXPECT_TRUE(doc.at("nodes").empty());

    EXPECT_FALSE(tree.takeCaptureRequested());
    tree.requestCaptureNextFrame();
    EXPECT_TRUE(tree.takeCaptureRequested());
    EXPECT_FALSE(tree.takeCaptureRequested());
}

TEST(UiSemanticTreeTest, RecordsImmutableSnapshotTruncatesSanitizesAndClearsOnDisable) {
    playback::state::UiSemanticTree tree;
    tree.setEnabled(true);
    EXPECT_TRUE(tree.isEnabled());

    tree.beginFrame(7);
    tree.record(
        playback::state::UiWidgetNode{
            .path    = "modal/confirm",
            .id      = "btn_ok",
            .label   = std::string("Play\n\t\x01\x7F") + "Replay",
            .kind    = "button",
            .visible = true,
            .enabled = false,
            .modal   = true,
            .value   = std::string("v\r\x1f") + "1",
            .rect    = playback::state::UiRect{10.0f, 20.0f, 120.0f, 32.0f},
        }
    );
    tree.record(playback::state::UiWidgetNode{.path = "editor/timeline", .id = "tl", .label = "Timeline", .kind = "panel"});
    tree.record(playback::state::UiWidgetNode{.path = "editor/export", .id = "btn_exp", .label = "Export", .kind = "button"});
    EXPECT_EQ(tree.snapshot(), nullptr);
    tree.endFrame();

    auto const snap1 = tree.snapshot();
    ASSERT_TRUE(snap1 != nullptr);
    EXPECT_EQ(snap1->frameIndex, 7u);
    EXPECT_EQ(snap1->nodes.size(), 3u);

    auto const fullJson = tree.toJson();
    EXPECT_EQ(fullJson.find('\x01'), std::string::npos);
    EXPECT_EQ(fullJson.find('\x7F'), std::string::npos);
    EXPECT_EQ(fullJson.find("\\u0001"), std::string::npos);
    EXPECT_EQ(fullJson.find("\\u001f"), std::string::npos);
    auto const doc = nlohmann::json::parse(fullJson, nullptr, false);
    ASSERT_FALSE(doc.is_discarded());
    EXPECT_TRUE(doc.at("enabled").get<bool>());
    EXPECT_EQ(doc.at("frame").get<std::uint64_t>(), 7u);
    EXPECT_EQ(doc.at("count").get<std::size_t>(), 3u);
    EXPECT_FALSE(doc.at("truncated").get<bool>());
    auto const& n0 = doc.at("nodes").at(0);
    EXPECT_EQ(n0.at("path").get<std::string>(), "modal/confirm");
    EXPECT_EQ(n0.at("id").get<std::string>(), "btn_ok");
    EXPECT_EQ(n0.at("label").get<std::string>(), "Play    Replay");
    EXPECT_EQ(n0.at("kind").get<std::string>(), "button");
    EXPECT_TRUE(n0.at("visible").get<bool>());
    EXPECT_FALSE(n0.at("enabled").get<bool>());
    EXPECT_TRUE(n0.at("modal").get<bool>());
    EXPECT_EQ(n0.at("value").get<std::string>(), "v  1");
    EXPECT_FLOAT_EQ(n0.at("rect").at("x").get<float>(), 10.0f);
    EXPECT_FLOAT_EQ(n0.at("rect").at("y").get<float>(), 20.0f);
    EXPECT_FLOAT_EQ(n0.at("rect").at("w").get<float>(), 120.0f);
    EXPECT_FLOAT_EQ(n0.at("rect").at("h").get<float>(), 32.0f);

    auto const truncatedDoc = nlohmann::json::parse(tree.toJson(2), nullptr, false);
    ASSERT_FALSE(truncatedDoc.is_discarded());
    EXPECT_EQ(truncatedDoc.at("frame").get<std::uint64_t>(), 7u);
    EXPECT_EQ(truncatedDoc.at("count").get<std::size_t>(), 2u);
    EXPECT_TRUE(truncatedDoc.at("truncated").get<bool>());
    EXPECT_EQ(truncatedDoc.at("nodes").size(), 2u);

    tree.beginFrame(8);
    tree.record(playback::state::UiWidgetNode{.path = "editor/pause", .id = "btn_pause", .label = "Pause", .kind = "button"});
    tree.endFrame();
    EXPECT_EQ(snap1->frameIndex, 7u);
    EXPECT_EQ(snap1->nodes.size(), 3u);
    ASSERT_TRUE(tree.snapshot() != nullptr);
    EXPECT_EQ(tree.snapshot()->frameIndex, 8u);
    EXPECT_EQ(tree.snapshot()->nodes.size(), 1u);

    tree.requestCaptureNextFrame();
    tree.setEnabled(false);
    EXPECT_FALSE(tree.isEnabled());
    EXPECT_FALSE(tree.takeCaptureRequested());
    EXPECT_EQ(tree.snapshot(), nullptr);
    auto const clearedDoc = nlohmann::json::parse(tree.toJson(), nullptr, false);
    ASSERT_FALSE(clearedDoc.is_discarded());
    EXPECT_FALSE(clearedDoc.at("enabled").get<bool>());
    EXPECT_EQ(clearedDoc.at("frame").get<std::uint64_t>(), 0u);
    EXPECT_EQ(clearedDoc.at("count").get<std::size_t>(), 0u);
    EXPECT_TRUE(clearedDoc.at("nodes").empty());
}

TEST(HandSimUnpauseGateTest, TriggersOnActiveBlockingOrUsingWhenHoldingItem) {
    HandSimUnpauseGate gate;
    HandSimUnpauseKey const idle{
        .session = 1,
        .player  = 0x1000,
        .subject = 0x2000,
        .bareHand = false,
        .paused   = true,
    };
    EXPECT_FALSE(gate.shouldUnpause(idle));

    auto blocking = idle;
    blocking.blocking = true;
    EXPECT_TRUE(gate.shouldUnpause(blocking));
    EXPECT_FALSE(gate.shouldUnpause(blocking));

    auto transition = idle;
    transition.transitionBlocking = true;
    EXPECT_TRUE(gate.shouldUnpause(transition));
    EXPECT_FALSE(gate.shouldUnpause(transition));

    auto usingItem = idle;
    usingItem.usingItem = true;
    EXPECT_TRUE(gate.shouldUnpause(usingItem));
    EXPECT_FALSE(gate.shouldUnpause(usingItem));

    EXPECT_FALSE(gate.shouldUnpause(idle));
    EXPECT_TRUE(gate.shouldUnpause(blocking));
}

TEST(WorldDriverTest, PausedWorldStaysUnfrozenUntilSeekDrainSettles) {
    ReplayTestContext gameTest;
    WorldDriver       driver(gameTest.ctx);
    joinWorld(driver, false);
    driver.beginSnapshot(0, {});
    driver.endSnapshot(0);
    (void)driver.drainPendingInjection(std::nullopt, false);
    driver.onPausedChanged(true);
    EXPECT_TRUE(driver.sync().simulationMode().levelPaused);

    // Hold settlement open by queuing a persistent block update that has not been flushed yet.
    driver.applyPersistentBlockUpdate({4, 64, 4, 0, "sand"});
    EXPECT_FALSE(driver.isReplaySettled());

    driver.onSeekFinished(5, false);
    EXPECT_TRUE(driver.isSeekDrainPending());
    EXPECT_FALSE(driver.sync().simulationMode().levelPaused);

    // Even if paused is re-notified while draining, simulation must stay unfrozen.
    driver.onPausedChanged(true);
    EXPECT_FALSE(driver.sync().simulationMode().levelPaused);

    // Once drainPendingInjection flushes ops and settles, finishSeekDrainIfSettled freezes the paused world.
    (void)driver.drainPendingInjection(std::nullopt, false);
    EXPECT_TRUE(driver.isReplaySettled());
    EXPECT_FALSE(driver.isSeekDrainPending());
    EXPECT_TRUE(driver.sync().simulationMode().levelPaused);
}

TEST(RecorderHotbarOverrideTest, SuppressesRestoreWhileActiveThenRestoresOnExit) {
    RecorderHotbarOverride selection;
    int                    live = 2;
    std::vector<int>       writes;
    auto                   select = [&](int slot) {
        writes.push_back(slot);
        live = slot;
        return true;
    };

    EXPECT_TRUE(selection.sync(live, 5, select, false));
    EXPECT_EQ(live, 5);
    // Transient unset (e.g. snapshot reset during active replay) must not bounce back to slot 2.
    EXPECT_TRUE(selection.sync(live, std::nullopt, select, false));
    EXPECT_EQ(live, 5);
    EXPECT_EQ(writes, (std::vector<int>{5}));

    // Real exit (default restoreWhenUnset = true) restores the original saved slot.
    EXPECT_TRUE(selection.sync(live, std::nullopt, select));
    EXPECT_EQ(live, 2);
    EXPECT_EQ(writes, (std::vector<int>{5, 2}));
}

} // namespace
} // namespace playback::core::replay
