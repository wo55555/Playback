#include "playback/io/ZipArchive.h"
#include "testing/scoped_temp_dir.h"
#include "testing/replay_tick_driver.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/DeferredSeekMoveCoalescer.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayCameraController.h"
#include "playback/core/replay/ReplayChunkSchedule.h"
#include "playback/core/replay/ReplayConfigPacketFilter.h"
#include "playback/core/replay/ReplayDimensionState.h"
#include "playback/core/replay/ReplayMemorySoundCache.h"
#include "playback/core/replay/ReplayModDataRouter.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/keyframe/CameraTimelineRegistry.h"
#include "playback/keyframe/ThirdPersonPullBack.h"
#include "playback/core/protocol/PacketCodec.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {


std::string indexedSubChunkPayload() {
    protocol::SubChunkEntryData entry{};
    entry.coord              = {0, 0, 4, 0};
    entry.result             = 1;
    entry.serializedSubChunk = std::string("\x09\x00\x01\x02", 4);
    return protocol::encodeSubChunkPacket(0, 0, 4, 0, std::span{&entry, 1});
}

TEST(PacketStreamerTest, IndexedSnapshotTicketCompletesAtCacheInsertion) {
    testing::ReplayTestContext runtime;
    testing::makeReadyReplayWorld(runtime.ctx);
    PacketStreamer streamer(runtime.ctx);
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    auto const ticket =
        streamer.enqueueTrackedPacket(protocol::PacketIds::SubChunkPacket, indexedSubChunkPayload(), false, false, false);
    ASSERT_TRUE(ticket.has_value());
    EXPECT_EQ(streamer.packetTicketState(*ticket), PacketStreamer::PacketTicketState::Pending);
    streamer.endExternalSnapshot();
    ASSERT_EQ(streamer.indexedSubChunkCount(), 1u);
    EXPECT_EQ(streamer.packetTicketState(*ticket), PacketStreamer::PacketTicketState::Indexed);
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);
}

TEST(PacketStreamerTest, MixedSnapshotSettlesIndexedAndFallbackTickets) {
    testing::ReplayTestContext runtime;
    testing::makeReadyReplayWorld(runtime.ctx);
    PacketStreamer streamer(runtime.ctx);
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    auto const push = [&](std::string_view payload) {
        return streamer.enqueueTrackedPacket(protocol::PacketIds::SubChunkPacket, payload, false, false, false);
    };
    auto const indexed  = push(indexedSubChunkPayload());
    auto const fallback = push("bad");
    ASSERT_TRUE(indexed.has_value());
    ASSERT_TRUE(fallback.has_value());
    streamer.endExternalSnapshot();
    ASSERT_EQ(streamer.indexedSubChunkCount(), 1u);
    EXPECT_EQ(streamer.packetTicketState(*indexed), PacketStreamer::PacketTicketState::Indexed);
    EXPECT_EQ(streamer.packetTicketState(*fallback), PacketStreamer::PacketTicketState::Pending);
    streamer.tickSubChunkWaves(2.0f, 0);
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    streamer.dispatchInjectBatch(true);
    while (game::fake::runNextTask(runtime.ctx)) {}
    EXPECT_EQ(streamer.injectedOkCount(), 1u);
    EXPECT_EQ(streamer.packetTicketState(*indexed), PacketStreamer::PacketTicketState::Indexed);
    EXPECT_TRUE(streamer.isPacketTicketCompleted(*fallback));
    EXPECT_TRUE(streamer.isInitialSnapshotDrained());
}

TEST(ReplayArchiveDispatchTest, MatchesStreamerSubjectPrecedenceWhenPlayerListPrecedesAddPlayer) {
    format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(format::PlaybackSnapshotContext{.dimensionId = 0, .dimensionName = "overworld"});
    testing::ReplayTestContext runtime;
    testing::makeReadyReplayWorld(runtime.ctx);
    PacketStreamer streamer(runtime.ctx);
    streamer.beginExternalStream();
    auto const preparePlayer = [&](uint8_t tag, bool listed) {
        protocol::MinimalAddPlayerSpec player{};
        player.uuid[0]   = tag;
        player.name      = "Player" + std::to_string(tag);
        player.runtimeId = 5000 + tag;
        player.uniqueId  = 2000 + tag;
        if (listed) {
            format::ByteBuffer list;
            list.writeByte(0);
            list.writeUnsignedVarInt(1);
            list.write(player.uuid.data(), player.uuid.size());
            list.writeVarInt64(player.uniqueId);
            list.writeString(player.name);
            writer.writeGamePacket(protocol::PacketIds::PlayerList, list.view());
            streamer.enqueueTrackedPacket(protocol::PacketIds::PlayerList, list.view(), false, false, false);
        }
        return player;
    };
    auto const addPlayer = [&](protocol::MinimalAddPlayerSpec const& player, bool local) {
        auto const payload = protocol::encodeMinimalAddPlayer(player);
        if (local) writer.writeCreateLocalPlayer(payload);
        else writer.writeGamePacket(protocol::PacketIds::AddPlayer, payload);
        streamer.enqueueTrackedPacket(protocol::PacketIds::AddPlayer, payload, false, local, false);
        return protocol::formatUuidString(player.uuid);
    };
    auto const listedPlayer = preparePlayer(1, true);
    auto const localPlayer  = preparePlayer(3, true);
    auto const listed       = addPlayer(listedPlayer, false);
    auto const fallback     = addPlayer(preparePlayer(2, false), false);
    auto const local        = addPlayer(localPlayer, true);
    for (int batch = 0; batch < 2 && !streamer.isSettled(); ++batch) {
        streamer.dispatchInjectBatch(true);
        while (game::fake::runNextTask(runtime.ctx)) {}
        auto const sent = game::fake::traceSentPackets(runtime.ctx);
        if (batch == 0) {
            ASSERT_EQ(sent.size(), 2u);
            EXPECT_EQ(sent[0].packetId, protocol::PacketIds::PlayerList);
            EXPECT_EQ(sent[1].packetId, protocol::PacketIds::PlayerList);
            ASSERT_FALSE(streamer.isSettled());
        } else {
            ASSERT_EQ(sent.size(), 5u);
            for (std::size_t i = 2; i < sent.size(); ++i) {
                EXPECT_EQ(sent[i].packetId, protocol::PacketIds::AddPlayer);
            }
        }
    }
    ASSERT_TRUE(streamer.isSettled());
    ASSERT_EQ(streamer.injectedOkCount(), 5u);
    writer.endSnapshot();
    writer.writeNextTick();

    format::PlaybackMeta meta;
    meta.schemaVersion   = format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "subject-precedence";
    meta.name            = "SubjectPrecedence";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert("chunk_0.bin", format::PlaybackChunkMeta{1, false});
    testing::ScopedTempDir dir;
    auto path = dir.child("subjects.playback");
    auto metadata = meta.toJson();
    auto chunk = writer.popBuffer();
    std::string zipError;
    ASSERT_TRUE(playback::io::writeArchive(path, {{"metadata.json", {metadata.begin(), metadata.end()}}, {"chunk_0.bin", {chunk.begin(), chunk.end()}}}, zipError)) << zipError;
    testing::ReplayTestContext world;
    WorldDriver driver(world.ctx);
    ASSERT_TRUE(driver.onArchiveOpened({.filePath=path}));
    ASSERT_TRUE(driver.enterReplayWorld({}));
    testing::makeReadyReplayWorld(driver);
    ReplayArchiveDispatch dispatch;
    std::string           error;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &error)) << error;
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    auto const check = [&](std::string_view uuid, int64_t expected) {
        EXPECT_EQ(streamer.resolveSubjectRawId(uuid), std::optional<int64_t>{expected});
        EXPECT_EQ(dispatch.resolveSubjectRawId(uuid), std::optional<int64_t>{expected});
    };
    check(listed, 2001);
    check(fallback, 5002);
    check(local, protocol::kRecordedPlayerUniqueId);
}

ReplayChunkSchedule makeSampleSchedule() {
    ReplayChunkSchedule                          schedule;
    std::vector<format::PlaybackChunkMeta> const chunks{
        format::PlaybackChunkMeta{.duration = 100, .forcePlaySnapshot = false},
        format::PlaybackChunkMeta{.duration = 50,  .forcePlaySnapshot = true },
        format::PlaybackChunkMeta{.duration = 30,  .forcePlaySnapshot = false},
    };
    schedule.load(chunks, 180, {100});
    return schedule;
}

constexpr keyframe::CameraRenderState followEye{2.0f, 64.0f, -3.0f, 50.0f, -30.0f, 0.0f, 70.0f};

// Check the full ray and its clipped endpoint independently of the camera output.
ReplayCameraController::CameraRayClipFn followClip(float yaw, float pitch) {
    auto eye            = followEye;
    eye.yaw             = yaw;
    eye.pitch           = pitch;
    auto const expected = keyframe::thirdPersonFollowPose(eye, nullptr);
    return [expected](auto const& anchor, auto const& target) {
        EXPECT_FLOAT_EQ(anchor.x, followEye.x);
        EXPECT_FLOAT_EQ(anchor.y, followEye.y);
        EXPECT_FLOAT_EQ(anchor.z, followEye.z);
        EXPECT_NEAR(target.x, expected.x, 0.0001f);
        EXPECT_NEAR(target.y, expected.y, 0.0001f);
        EXPECT_NEAR(target.z, expected.z, 0.0001f);
        return anchor;
    };
}

void expectClippedFollow(auto const& pose, float yaw, float pitch) {
    EXPECT_FLOAT_EQ(pose.x, followEye.x);
    EXPECT_FLOAT_EQ(pose.y, followEye.y);
    EXPECT_FLOAT_EQ(pose.z, followEye.z);
    EXPECT_FLOAT_EQ(pose.yaw, yaw);
    EXPECT_FLOAT_EQ(pose.pitch, pitch);
}

TEST(ReplayCameraControllerTest, ManualThirdPersonSeedsFromEyeOnFirstAdjustmentOrFrame) {
    ReplayCameraController camera;
    camera.setFollowRecordedPlayer(true);
    camera.setFollowThirdPerson(true);
    camera.adjustThirdPersonOrbit(10.0f, 5.0f, 0.0f, followEye);
    auto frame = camera.evaluateFrame(true, false, {}, followEye, {}, {}, {}, followClip(60.0f, -25.0f));
    EXPECT_TRUE(frame.applyOverride);
    expectClippedFollow(frame, 60.0f, -25.0f);

    camera.resetThirdPersonOrbit();
    frame = camera.evaluateFrame(true, false, {}, followEye, {}, {}, {}, followClip(followEye.yaw, followEye.pitch));
    expectClippedFollow(frame, followEye.yaw, followEye.pitch);
    EXPECT_FLOAT_EQ(camera.thirdPersonOrbitSnapshot().yaw, followEye.yaw);
    EXPECT_FLOAT_EQ(camera.thirdPersonOrbitSnapshot().pitch, followEye.pitch);
}

TEST(ReplayCameraControllerTest, CapturesClippedThirdPersonPoseBeforeFirstFrame) {
    ReplayCameraController camera;
    camera.setFollowRecordedPlayer(true);
    camera.setFollowThirdPerson(true);
    auto const pose = camera.captureClientCamera(followEye, {}, followClip(followEye.yaw, followEye.pitch));
    expectClippedFollow(pose, followEye.yaw, followEye.pitch);
}

TEST(ReplayCameraControllerTest, PlayingPreviewRestoresNativeControlImmediatelyAfterLastKey) {
    state::editing::model::EditorStateExt project;
    project.totalTicks           = 10;
    auto& track                  = project.cameras.emplace_back();
    track.id                     = "camera";
    track.keysByTick[0].position = {1.0f, 2.0f, 3.0f};
    track.keysByTick[5].position = {5.0f, 6.0f, 7.0f};
    auto const timeline = std::make_shared<keyframe::CameraTimelineEvaluator>(project, track.id);
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    ReplayCameraController camera;
    camera.setFullscreenNativeControl(true);
    auto const last = camera.evaluateFrame(true, false, ReplaySampleTime{5, 1}, {}, {}, {});
    EXPECT_TRUE(last.applyOverride);
    EXPECT_FLOAT_EQ(last.x, 5.0f);
    auto const after = camera.evaluateFrame(true, false, ReplaySampleTime{11, 2}, {}, {}, {});
    EXPECT_TRUE(after.clearOverride);
    EXPECT_FALSE(after.applyOverride);
    EXPECT_FALSE(keyframe::wasPreviewCameraApplied());
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
}

TEST(ReplayCameraControllerTest, ThirdPersonPreviewClipsAlongSubjectViewRay) {
    namespace model = state::editing::model;
    model::EditorStateExt project;
    project.totalTicks       = 10;
    auto& track              = project.cameras.emplace_back();
    track.id                 = "camera";
    auto& clip               = track.clips.emplace_back();
    clip.inTick              = 0;
    clip.outTick             = 10;
    track.keysByTick[0].mode = model::CameraKeyframeMode::ThirdPerson;
    auto timeline            = std::make_shared<keyframe::CameraTimelineEvaluator>(project, track.id);
    ASSERT_FALSE(timeline->shotAt(1).isEvaluatorDriven());
    keyframe::publishCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    ReplayCameraController camera;
    auto const             frame = camera.evaluateFrame(
        true,
        false,
        ReplaySampleTime{1, 1},
        {},
        [](auto const&, auto const&) { return followEye; },
        {},
        {},
        followClip(followEye.yaw, followEye.pitch)
    );
    keyframe::clearCameraTimeline(keyframe::CameraTimelineSource::Preview, timeline);
    EXPECT_TRUE(frame.thirdPersonValue);
    expectClippedFollow(frame, followEye.yaw, followEye.pitch);
}

TEST(ChunkInjectionQueueTest, TerrainColumnReadiness) {
    for (bool allowPlaceholder : {false, true}) {
        EXPECT_FALSE(terrainColumnReady(false, false, allowPlaceholder));
        EXPECT_FALSE(terrainColumnReady(false, true, allowPlaceholder));
        EXPECT_TRUE(terrainColumnReady(true, false, allowPlaceholder));
        EXPECT_EQ(terrainColumnReady(true, true, allowPlaceholder), allowPlaceholder);
        EXPECT_EQ(
            terrainInjectionColumnReady(false, false, allowPlaceholder),
            terrainColumnReady(false, false, allowPlaceholder)
        );
        EXPECT_EQ(
            terrainInjectionColumnReady(false, true, allowPlaceholder),
            terrainColumnReady(false, true, allowPlaceholder)
        );
        EXPECT_EQ(
            terrainInjectionColumnReady(true, false, allowPlaceholder),
            terrainColumnReady(true, false, allowPlaceholder)
        );
        EXPECT_EQ(
            terrainInjectionColumnReady(true, true, allowPlaceholder),
            terrainColumnReady(true, true, allowPlaceholder)
        );
    }
    EXPECT_FALSE(terrainSerializationColumnReady(false, false));
    EXPECT_FALSE(terrainSerializationColumnReady(false, true));
    EXPECT_TRUE(terrainSerializationColumnReady(true, false));
    EXPECT_FALSE(terrainSerializationColumnReady(true, true));
    EXPECT_FALSE((core::recording::ColumnState{false, false, {}}.ready()));
    EXPECT_FALSE((core::recording::ColumnState{false, true, {}}.ready()));
    EXPECT_TRUE((core::recording::ColumnState{true, false, {}}.ready()));
    EXPECT_FALSE((core::recording::ColumnState{true, true, {}}.ready()));
}

TEST(ChunkInjectionQueueTest, TerrainSerializationPlaceholderAndRealAirMatrix) {
    using State  = TerrainSectionState;
    using Action = TerrainSerializeAction;
    // Loaded placeholder column is injection-ready only during isolated replay, never serializable.
    EXPECT_TRUE(terrainInjectionColumnReady(true, true, true));
    EXPECT_FALSE(terrainInjectionColumnReady(true, true, false));
    EXPECT_FALSE(terrainSerializationColumnReady(true, true));
    // Real air section is non-placeholder, so serialization stays enabled for Normal/Processed/Finished.
    EXPECT_TRUE(terrainSerializationColumnReady(true, false));
    for (State state : {State::Normal, State::Processed, State::Finished}) {
        EXPECT_EQ(planTerrainSerialization(false, state), Action::Serialize);
        EXPECT_EQ(planTerrainSerialization(true, state), Action::SkipPlaceholder);
    }
    for (State state : {State::NeedsRequest, State::Received, State::Processing, State::WaitingCache, State::Other}) {
        EXPECT_EQ(planTerrainSerialization(false, state), Action::Busy);
        EXPECT_EQ(planTerrainSerialization(true, state), Action::SkipPlaceholder);
    }
}

TEST(ChunkInjectionQueueTest, TerrainSectionStateMatrix) {
    using State  = TerrainSectionState;
    using Action = TerrainSerializeAction;
    struct Case {
        State  state;
        bool   readable;
        Action serialization;
        bool   injectionBusy;
    };
    constexpr Case cases[]{
        {State::Normal, true, Action::Serialize, false},
        {State::NeedsRequest, true, Action::Busy, false},
        {State::Received, false, Action::Busy, true},
        {State::Processing, false, Action::Busy, true},
        {State::WaitingCache, false, Action::Busy, true},
        {State::Processed, false, Action::Serialize, true},
        {State::Finished, true, Action::Serialize, false},
        {State::Other, false, Action::Busy, false},
    };
    for (auto const& c : cases) {
        EXPECT_EQ(terrainSectionReadable(c.state), c.readable);
        EXPECT_EQ(planTerrainSerialization(false, c.state), c.serialization);
        EXPECT_EQ(planTerrainSerialization(true, c.state), Action::SkipPlaceholder);
        EXPECT_EQ(terrainInjectionBusy(c.state), c.injectionBusy);
    }
}

TEST(ChunkInjectionQueueTest, TerrainInjectionAdmission) {
    using Result = TerrainSectionResult;
    using Action = TerrainInjectionAction;
    constexpr auto low  = std::numeric_limits<std::int32_t>::min();
    constexpr auto high = std::numeric_limits<std::int32_t>::max();
    constexpr auto wide = terrainSectionPosition(high, low, low, 1, -1, -1);
    EXPECT_EQ(wide.x, std::int64_t{high} + 1);
    EXPECT_EQ(wide.y, std::int64_t{low} - 1);
    EXPECT_EQ(wide.z, std::int64_t{low} - 1);
    EXPECT_EQ(planTerrainInjection(wide, Result::Other, true), Action::Ignore);
    EXPECT_EQ(planTerrainInjection({wide.x, 0, 0}, Result::Success, false), Action::Invalid);
    EXPECT_EQ(planTerrainInjection({0, 0, wide.z}, Result::AllAir, true), Action::Invalid);
    EXPECT_EQ(planTerrainInjection({0, -129, 0}, Result::Success, false), Action::Invalid);
    EXPECT_EQ(planTerrainInjection({0, 128, 0}, Result::AllAir, false), Action::Invalid);
    EXPECT_EQ(planTerrainInjection({low, -128, high}, Result::Success, false), Action::Apply);
    EXPECT_EQ(planTerrainInjection({high, 127, low}, Result::Success, true), Action::Invalid);
    EXPECT_EQ(planTerrainInjection({high, 127, low}, Result::AllAir, true), Action::ResetAir);
    EXPECT_EQ(planTerrainInjection({}, Result::AllAir, false), Action::ResetAirAndApply);
}

TEST(ChunkInjectionQueueTest, TerrainAllAirWireLayout) {
    EXPECT_TRUE(terrainEncodeAllAir(false, true));
    EXPECT_FALSE(terrainEncodeAllAir(false, false));
    EXPECT_FALSE(terrainEncodeAllAir(true, true));
    EXPECT_FALSE(terrainEncodeAllAir(true, false));
}

TEST(ReplayChunkScheduleTest, LocatesTicksAcrossMultiChunkScheduleAndClampsOutOfRange) {
    // Arrange
    ReplayChunkSchedule const schedule = makeSampleSchedule();

    // Assert metadata
    EXPECT_FALSE(schedule.empty());
    EXPECT_EQ(schedule.chunkCount(), 3u);
    EXPECT_EQ(schedule.totalTicks(), 180);
    EXPECT_EQ(schedule.chunkStartTick(0), 0);
    EXPECT_EQ(schedule.chunkStartTick(1), 100);
    EXPECT_EQ(schedule.chunkStartTick(2), 150);
    EXPECT_EQ(schedule.chunkDuration(1), 50);
    EXPECT_FALSE(schedule.chunkForcesSnapshot(0));
    EXPECT_TRUE(schedule.chunkForcesSnapshot(1));
    EXPECT_EQ(schedule.chunkName(1), "chunk_1.bin");
    ASSERT_EQ(schedule.dimensionTransitionTicks().size(), 1u);
    EXPECT_EQ(schedule.dimensionTransitionTicks()[0], 100);

    // Act & Assert tick locations
    auto const atStart = schedule.locateTick(0);
    EXPECT_TRUE(atStart.valid);
    EXPECT_EQ(atStart.chunkIndex, 0u);
    EXPECT_EQ(atStart.localTick, 0);

    auto const midChunk0 = schedule.locateTick(45);
    EXPECT_TRUE(midChunk0.valid);
    EXPECT_EQ(midChunk0.chunkIndex, 0u);
    EXPECT_EQ(midChunk0.localTick, 45);

    auto const endOfChunk0 = schedule.locateTick(99);
    EXPECT_TRUE(endOfChunk0.valid);
    EXPECT_EQ(endOfChunk0.chunkIndex, 0u);
    EXPECT_EQ(endOfChunk0.localTick, 99);

    auto const startOfChunk1 = schedule.locateTick(100);
    EXPECT_TRUE(startOfChunk1.valid);
    EXPECT_EQ(startOfChunk1.chunkIndex, 1u);
    EXPECT_EQ(startOfChunk1.localTick, 0);

    auto const midChunk1 = schedule.locateTick(120);
    EXPECT_TRUE(midChunk1.valid);
    EXPECT_EQ(midChunk1.chunkIndex, 1u);
    EXPECT_EQ(midChunk1.localTick, 20);

    auto const startOfChunk2 = schedule.locateTick(150);
    EXPECT_TRUE(startOfChunk2.valid);
    EXPECT_EQ(startOfChunk2.chunkIndex, 2u);
    EXPECT_EQ(startOfChunk2.localTick, 0);

    auto const atFinalTick = schedule.locateTick(180);
    EXPECT_TRUE(atFinalTick.valid);
    EXPECT_EQ(atFinalTick.chunkIndex, 2u);
    EXPECT_EQ(atFinalTick.localTick, 30);

    auto const clampedHigh = schedule.locateTick(500);
    EXPECT_TRUE(clampedHigh.valid);
    EXPECT_EQ(clampedHigh.chunkIndex, 2u);
    EXPECT_EQ(clampedHigh.localTick, 30);

    auto const clampedLow = schedule.locateTick(-25);
    EXPECT_TRUE(clampedLow.valid);
    EXPECT_EQ(clampedLow.chunkIndex, 0u);
    EXPECT_EQ(clampedLow.localTick, 0);
}

TEST(ReplayChunkScheduleTest, PlansSeekStrategiesForSameForwardBackwardCrossChunkAndUnloaded) {
    // Arrange
    ReplayChunkSchedule const schedule = makeSampleSchedule();

    // Act & Assert
    auto const noOp = schedule.planSeek(0u, 25, 25, true);
    EXPECT_EQ(noOp.strategy, SeekStrategy::NoOp);
    EXPECT_EQ(noOp.targetChunkIndex, 0u);
    EXPECT_EQ(noOp.targetLocalTick, 25);
    EXPECT_EQ(noOp.clampedGlobalTick, 25);

    auto const inPlaceForward = schedule.planSeek(0u, 25, 80, true);
    EXPECT_EQ(inPlaceForward.strategy, SeekStrategy::InPlaceForward);
    EXPECT_EQ(inPlaceForward.targetChunkIndex, 0u);
    EXPECT_EQ(inPlaceForward.targetLocalTick, 80);
    EXPECT_EQ(inPlaceForward.clampedGlobalTick, 80);

    auto const backwardSameChunk = schedule.planSeek(0u, 80, 25, true);
    EXPECT_EQ(backwardSameChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(backwardSameChunk.targetChunkIndex, 0u);
    EXPECT_EQ(backwardSameChunk.targetLocalTick, 25);
    EXPECT_FALSE(backwardSameChunk.forcePlaySnapshot);

    auto const crossChunk = schedule.planSeek(0u, 25, 120, true);
    EXPECT_EQ(crossChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(crossChunk.targetChunkIndex, 1u);
    EXPECT_EQ(crossChunk.targetLocalTick, 20);
    EXPECT_EQ(crossChunk.clampedGlobalTick, 120);
    EXPECT_TRUE(crossChunk.forcePlaySnapshot);

    auto const unloadedChunk = schedule.planSeek(0u, 25, 25, false);
    EXPECT_EQ(unloadedChunk.strategy, SeekStrategy::ReloadChunkSnapshot);
    EXPECT_EQ(unloadedChunk.targetChunkIndex, 0u);
    EXPECT_EQ(unloadedChunk.targetLocalTick, 25);
    EXPECT_FALSE(unloadedChunk.forcePlaySnapshot);
}

TEST(ReplayConfigPacketFilterTest, DeduplicatesConfigPacketsSuppressesSnapshotTracksNonConfigAndResets) {
    // Arrange
    ReplayConfigPacketFilter filter;
    constexpr uint16_t       kConfigId1   = protocol::PacketIds::BiomeDefinitionList;
    constexpr uint16_t       kConfigId2   = protocol::PacketIds::CreativeContent;
    constexpr uint16_t       kNonConfigId = 0xFFFFu;

    // Act & Assert initial config apply, failed apply retry, and deduplication
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::Apply);
    EXPECT_EQ(filter.appliedCount(), 0u);
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v1");
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v1"), ConfigPacketDecision::SkipDuplicate);
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 1u);

    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId2, "creative-payload");
    EXPECT_EQ(filter.appliedCount(), 2u);

    // Per-packet invalidation clears only the targeted packet ID
    filter.eraseApplied(kConfigId1);
    EXPECT_EQ(filter.appliedCount(), 1u);
    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload"), ConfigPacketDecision::SkipDuplicate);
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 2u);

    // Snapshot suppression
    filter.setSkipCurrentSnapshotConfig(true);
    EXPECT_TRUE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kConfigId2, "creative-payload-2"), ConfigPacketDecision::SkipSnapshotSuppressed);

    // Non-configuration packet tracking
    filter.setSkipCurrentSnapshotConfig(false);
    EXPECT_FALSE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kNonConfigId, "unknown"), ConfigPacketDecision::SkipNonConfig);
    EXPECT_TRUE(filter.unknownPacketIds().empty());
    EXPECT_TRUE(filter.markUnknownSeen(kNonConfigId));
    EXPECT_EQ(filter.evaluate(kNonConfigId, "unknown-again"), ConfigPacketDecision::SkipNonConfig);
    EXPECT_FALSE(filter.markUnknownSeen(kNonConfigId));
    ASSERT_EQ(filter.unknownPacketIds().size(), 1u);
    EXPECT_EQ(filter.unknownPacketIds()[0], kNonConfigId);

    // Reset clears history
    filter.reset();
    EXPECT_EQ(filter.appliedCount(), 0u);
    EXPECT_TRUE(filter.unknownPacketIds().empty());
    EXPECT_FALSE(filter.skipCurrentSnapshotConfig());
    EXPECT_EQ(filter.evaluate(kConfigId1, "biome-payload-v2"), ConfigPacketDecision::Apply);
    filter.recordApplied(kConfigId1, "biome-payload-v2");
    EXPECT_EQ(filter.appliedCount(), 1u);

    // Seed applied hash directly and track unknown packet IDs
    filter.recordApplied(kConfigId2, "preloaded-creative");
    EXPECT_EQ(filter.appliedCount(), 2u);
    EXPECT_EQ(filter.evaluate(kConfigId2, "preloaded-creative"), ConfigPacketDecision::SkipDuplicate);

    EXPECT_TRUE(filter.markUnknownSeen(0xFFFEu));
    EXPECT_FALSE(filter.markUnknownSeen(0xFFFEu));
    ASSERT_EQ(filter.unknownPacketIds().size(), 1u);
    EXPECT_EQ(filter.unknownPacketIds()[0], 0xFFFEu);
}

TEST(ReplayModDataRouterTest, ResolvesChannelsRemapsLocalPlayerAndResetsDictionary) {
    // Arrange
    ReplayModDataRouter router;
    constexpr int64_t   kRecordedLocalActorId = 777;

    router.registerChannel(
        format::ModChannelDictEntry{
            .channelId = 1u,
            .kind      = 1u,
            .version   = 2u,
            .name      = "mod:state",
        }
    );
    router.registerChannel(
        format::ModChannelDictEntry{
            .channelId = 2u,
            .kind      = 0u,
            .version   = 5u,
            .name      = "mod:event",
        }
    );

    EXPECT_EQ(router.channelCount(), 2u);
    auto const found = router.findChannel(1u);
    ASSERT_TRUE(found.has_value());
    EXPECT_EQ(found->name, "mod:state");
    EXPECT_EQ(found->kind, 1u);
    EXPECT_EQ(found->version, 2u);
    EXPECT_FALSE(router.findChannel(999u).has_value());

    // Act & Assert record resolution for normal actor
    auto const normalRecord = router.resolveRecord(
        format::ModDataEntry{
            .channelId      = 1u,
            .isLocalPlayer  = false,
            .actorRuntimeId = 42,
            .payload        = {1u, 2u, 3u},
    },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(normalRecord.has_value());
    EXPECT_EQ(normalRecord->channelName, "mod:state");
    EXPECT_EQ(normalRecord->kind, 1u);
    EXPECT_EQ(normalRecord->version, 2u);
    EXPECT_EQ(normalRecord->actorRuntimeId, 42);
    EXPECT_FALSE(normalRecord->isLocalPlayer);
    EXPECT_EQ(normalRecord->payload, (std::vector<uint8_t>{1u, 2u, 3u}));

    // Local player remapping
    auto const localRecord = router.resolveRecord(
        format::ModDataEntry{
            .channelId      = 1u,
            .isLocalPlayer  = true,
            .actorRuntimeId = 0,
            .payload        = {9u},
        },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(localRecord.has_value());
    EXPECT_EQ(localRecord->actorRuntimeId, kRecordedLocalActorId);
    EXPECT_TRUE(localRecord->isLocalPlayer);

    // Unknown channel ID
    EXPECT_FALSE(router
                     .resolveRecord(
                         format::ModDataEntry{
                             .channelId      = 999u,
                             .isLocalPlayer  = false,
                             .actorRuntimeId = 42,
                             .payload        = {},
                         },
                         kRecordedLocalActorId
                     )
                     .has_value());

    // Baseline resolution
    auto const baseline = router.resolveBaseline(
        format::ModDataEntry{
            .channelId      = 2u,
            .isLocalPlayer  = true,
            .actorRuntimeId = 0,
            .payload        = {7u, 8u},
    },
        kRecordedLocalActorId
    );
    ASSERT_TRUE(baseline.has_value());
    EXPECT_EQ(baseline->channelName, "mod:event");
    EXPECT_EQ(baseline->kind, 0u);
    EXPECT_EQ(baseline->version, 5u);
    EXPECT_EQ(baseline->actorRuntimeId, kRecordedLocalActorId);
    EXPECT_TRUE(baseline->isLocalPlayer);
    EXPECT_EQ(baseline->payload, (std::vector<uint8_t>{7u, 8u}));

    // Reset clears mappings
    router.resetChunkDictionary();
    EXPECT_EQ(router.channelCount(), 0u);
    EXPECT_FALSE(router.findChannel(1u).has_value());
    EXPECT_FALSE(router
                     .resolveRecord(
                         format::ModDataEntry{
                             .channelId      = 1u,
                             .isLocalPlayer  = false,
                             .actorRuntimeId = 42,
                             .payload        = {1u},
                         },
                         kRecordedLocalActorId
                     )
                     .has_value());
}

TEST(DeferredSeekMoveCoalescerTest, CoalescesPerActorToLatestSamplePreservingFirstSeenOrderAndDrains) {
    // Arrange
    DeferredSeekMoveCoalescer coalescer;
    EXPECT_TRUE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 0u);

    // Act
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 10, .x = 1.0f, .onGround = false});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 20, .x = 2.0f, .isPlayer = false});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 10, .x = 3.0f, .onGround = true});
    std::vector<format::EntityMoveSample> const batch{
        format::EntityMoveSample{.actorUniqueId = 30, .x = 4.0f},
        format::EntityMoveSample{.actorUniqueId = 20, .x = 5.0f, .isPlayer = true},
    };
    coalescer.recordMoves(batch);

    // Assert before drain
    EXPECT_FALSE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 3u);

    auto const drained = coalescer.takeLatestMoves();
    ASSERT_EQ(drained.size(), 3u);
    EXPECT_EQ(drained[0].actorUniqueId, 10);
    EXPECT_FLOAT_EQ(drained[0].x, 3.0f);
    EXPECT_TRUE(drained[0].onGround);

    EXPECT_EQ(drained[1].actorUniqueId, 20);
    EXPECT_FLOAT_EQ(drained[1].x, 5.0f);
    EXPECT_TRUE(drained[1].isPlayer);

    EXPECT_EQ(drained[2].actorUniqueId, 30);
    EXPECT_FLOAT_EQ(drained[2].x, 4.0f);

    // Assert drained state
    EXPECT_TRUE(coalescer.empty());
    EXPECT_EQ(coalescer.size(), 0u);
    EXPECT_TRUE(coalescer.takeLatestMoves().empty());

    // Single-actor takeEntityMove and erase preserve remaining order
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 100, .x = 10.0f});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 200, .x = 20.0f});
    coalescer.recordMove(format::EntityMoveSample{.actorUniqueId = 300, .x = 30.0f});

    EXPECT_FALSE(coalescer.erase(999));
    EXPECT_TRUE(coalescer.erase(200));
    EXPECT_EQ(coalescer.size(), 2u);

    EXPECT_FALSE(coalescer.takeEntityMove(200).has_value());
    auto const taken = coalescer.takeEntityMove(100);
    ASSERT_TRUE(taken.has_value());
    EXPECT_EQ(taken->actorUniqueId, 100);
    EXPECT_FLOAT_EQ(taken->x, 10.0f);

    auto const remaining = coalescer.takeLatestMoves();
    ASSERT_EQ(remaining.size(), 1u);
    EXPECT_EQ(remaining[0].actorUniqueId, 300);
}

TEST(ReplayMemorySoundCacheTest, ValidatesPayloadSizeAndSoundParameters) {
    using Spec = MemorySoundRequestSpec;
    constexpr std::size_t limit = 16u * 1024u * 1024u;
    EXPECT_FALSE(isValidMemorySoundRequest({0}));
    EXPECT_TRUE(isValidMemorySoundRequest({limit}));
    EXPECT_FALSE(isValidMemorySoundRequest({limit + 1}));
    EXPECT_TRUE(isValidMemorySoundRequest({.byteSize = 1, .volume = 0.0f}));
    EXPECT_FALSE(isValidMemorySoundRequest({.byteSize = 1, .pitch = 0.0f}));
    for (auto field : {&Spec::volume, &Spec::pitch, &Spec::minDistance, &Spec::maxDistance}) {
        Spec request{1};
        request.*field = -1.0f;
        EXPECT_FALSE(isValidMemorySoundRequest(request));
        request.*field = std::numeric_limits<float>::quiet_NaN();
        EXPECT_FALSE(isValidMemorySoundRequest(request));
    }
}

TEST(ReplayMemorySoundCacheTest, ValidatesFiniteListenerCoordinatesAndOptionalMasterGain) {
    auto const nan = std::numeric_limits<float>::quiet_NaN();
    auto const inf = std::numeric_limits<float>::infinity();
    EXPECT_TRUE(isValidAudioListenerPos(-1.0f, 0.0f, 1.0f));
    EXPECT_FALSE(isValidAudioListenerPos(nan, 0.0f, 0.0f));
    EXPECT_FALSE(isValidAudioListenerPos(0.0f, inf, 0.0f));
    EXPECT_FALSE(isValidAudioListenerPos(0.0f, 0.0f, -inf));

    EXPECT_TRUE(isValidMasterGain(std::nullopt));
    EXPECT_TRUE(isValidMasterGain(0.0f));
    EXPECT_TRUE(isValidMasterGain(1.0f));
    EXPECT_FALSE(isValidMasterGain(-1.0f));
    EXPECT_FALSE(isValidMasterGain(nan));
    EXPECT_FALSE(isValidMasterGain(inf));
}

TEST(ReplayMemorySoundCacheTest, EvictsAtActiveVoiceLimit) {
    EXPECT_FALSE(shouldEvictMemorySoundVoice(63));
    EXPECT_TRUE(shouldEvictMemorySoundVoice(64));
    EXPECT_TRUE(shouldEvictMemorySoundVoice(65));
}

TEST(ReplayMemorySoundCacheTest, FormatsContentAddressedArchivePath) {
    EXPECT_EQ(formatMemorySoundArchivePath(0x1234abcdULL), "sounds/000000001234abcd.bin");
}

TEST(ReplayMemorySoundCacheTest, ComputesDistanceAttenuatedVolumeAndHandlesInvalidInputs) {
    constexpr float kNaN = std::numeric_limits<float>::quiet_NaN();

    // First-person follow and 3D passthrough bypass attenuation
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, true, false, 2.0f, 16.0f, 100.0f), 0.8f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, true, 2.0f, 16.0f, 100.0f), 0.8f);

    // Near, mid, and far quadratic falloff (nearDist = 2, farDist = 32)
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 1.5f), 0.8f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 17.0f), 0.2f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.8f, false, false, 2.0f, 16.0f, 32.0f), 0.0f);

    // Invalid or non-finite inputs
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.0f, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(-1.0f, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(kNaN, false, false, 2.0f, 16.0f, 5.0f), 0.0f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.6f, false, false, 2.0f, 16.0f, -3.0f), 0.6f);
    EXPECT_FLOAT_EQ(computeMemorySoundVolume(0.6f, false, false, 2.0f, 16.0f, kNaN), 0.6f);
}

TEST(ReplayMemorySoundCacheTest, EvictsFifoRejectsOversizedAndCachesArchiveReads) {
    // Arrange
    ReplayMemorySoundCache cache(6u);

    // Act & Assert FIFO eviction
    ASSERT_NE(cache.put(1u, {1u, 2u, 3u}), nullptr);
    ASSERT_NE(cache.put(2u, {4u, 5u, 6u}), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 6u);

    ASSERT_NE(cache.put(3u, {7u, 8u}), nullptr);
    EXPECT_EQ(cache.find(1u), nullptr);
    ASSERT_NE(cache.find(2u), nullptr);
    ASSERT_NE(cache.find(3u), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 5u);

    // Oversized single blob is rejected without evicting existing entries
    EXPECT_EQ(cache.put(4u, {1u, 2u, 3u, 4u, 5u, 6u, 7u}), nullptr);
    EXPECT_EQ(cache.entryCount(), 2u);
    EXPECT_EQ(cache.cachedBytes(), 5u);

    // Archive load hit/miss with fake IZipArchive
    testing::ScopedTempDir dir;
    auto path = dir.child("replay.mcpr");
    constexpr uint64_t hash = 0x1234abcdULL;
    std::string error;
    ASSERT_TRUE(playback::io::writeArchive(path, {{"sounds/000000001234abcd.bin", {'a','b','c','d'}}}, error)) << error;
    auto first = cache.getOrLoadFromArchive(path, hash);
    ASSERT_NE(first, nullptr);
    EXPECT_EQ(*first, (std::vector<uint8_t>{'a','b','c','d'}));
    ASSERT_TRUE(std::filesystem::remove(path));
    EXPECT_EQ(cache.getOrLoadFromArchive(path, hash), first);
    EXPECT_EQ(cache.getOrLoadFromArchive(path, 0xdeadbeefULL), nullptr);
}

TEST(ReplayDimensionStateTest, TracksGenerationsCancelsSupersededRequestsAndCompletesCleanly) {
    // Arrange
    ReplayDimensionTransitionTracker tracker;
    auto const                       t0 = std::chrono::steady_clock::time_point{std::chrono::milliseconds{1000}};
    auto const                       t1 = t0 + std::chrono::milliseconds{250};
    auto const                       t2 = t1 + std::chrono::milliseconds{750};

    PendingSnapshotApply firstApply{
        .readerIndex           = 3,
        .followRecordedPlayer  = true,
        .serverPlayerRelocated = false,
        .dimensionGeneration   = 99,
    };

    // Act: first transition
    uint64_t const firstGeneration = tracker.beginTransition(1, firstApply, t0);

    // Assert first transition
    EXPECT_EQ(firstGeneration, 1u);
    EXPECT_EQ(tracker.generation(), 1u);
    EXPECT_TRUE(tracker.isPending());
    ASSERT_TRUE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(*tracker.pendingDimensionId(), 1);
    EXPECT_EQ(tracker.completedGeneration(), 0u);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.startedAt(), t0);
    EXPECT_EQ(tracker.elapsedMs(t1), 250);
    ASSERT_NE(tracker.request(), nullptr);
    EXPECT_EQ(tracker.request()->generation, firstGeneration);
    EXPECT_EQ(tracker.request()->status.load(), DimensionTransitionStatus::Pending);
    EXPECT_FALSE(tracker.request()->acknowledgmentFallbackQueued.load());
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 3u);
    EXPECT_TRUE(tracker.pendingSnapshotApply()->followRecordedPlayer);
    EXPECT_FALSE(tracker.pendingSnapshotApply()->serverPlayerRelocated);
    EXPECT_EQ(tracker.pendingSnapshotApply()->dimensionGeneration, firstGeneration);

    auto const firstRequest = tracker.request();

    // Act: a second transition supersedes the first
    PendingSnapshotApply secondApply{
        .readerIndex           = 7,
        .followRecordedPlayer  = false,
        .serverPlayerRelocated = true,
    };
    uint64_t const secondGeneration = tracker.beginTransition(-1, secondApply, t1);

    // Assert the superseded request is cancelled and generation is monotonic
    EXPECT_EQ(secondGeneration, 2u);
    EXPECT_EQ(tracker.generation(), 2u);
    EXPECT_GT(secondGeneration, firstGeneration);
    EXPECT_EQ(firstRequest->status.load(), DimensionTransitionStatus::Cancelled);
    EXPECT_NE(tracker.request(), firstRequest);
    ASSERT_NE(tracker.request(), nullptr);
    EXPECT_EQ(tracker.request()->generation, secondGeneration);
    EXPECT_EQ(tracker.request()->status.load(), DimensionTransitionStatus::Pending);
    EXPECT_TRUE(tracker.isPending());
    ASSERT_TRUE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(*tracker.pendingDimensionId(), -1);
    EXPECT_EQ(tracker.elapsedMs(t2), 750);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 7u);
    EXPECT_TRUE(tracker.pendingSnapshotApply()->serverPlayerRelocated);
    EXPECT_EQ(tracker.pendingSnapshotApply()->dimensionGeneration, secondGeneration);

    tracker.setSettledUpdates(2);
    EXPECT_EQ(tracker.settledUpdates(), 2);

    RecordedDimensionHeightRange const rangeA{-64, 320};
    RecordedDimensionHeightRange const rangeB{-64, 320};
    RecordedDimensionHeightRange const rangeC{0, 256};
    EXPECT_EQ(rangeA, rangeB);
    EXPECT_FALSE(rangeA == rangeC);

    RecordedDimensionDataPayload payload{"dim-data", false};
    EXPECT_EQ(payload.payload, "dim-data");
    EXPECT_FALSE(payload.applied);
    payload.applied = true;
    EXPECT_TRUE(payload.applied);

    // Act: complete the active generation
    tracker.markCompleted(secondGeneration);

    // Assert completion clears the in-flight state but keeps the completed generation
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.completedGeneration(), secondGeneration);
    EXPECT_EQ(tracker.generation(), secondGeneration);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(firstRequest->status.load(), DimensionTransitionStatus::Cancelled);

    // Act: reset drops completed generation and the counter
    tracker.reset();

    // Assert a clean slate, then a fresh transition starts at generation 1 again
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.generation(), 0u);
    EXPECT_EQ(tracker.completedGeneration(), 0u);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.request(), nullptr);

    uint64_t const restarted = tracker.beginTransition(2, PendingSnapshotApply{}, t2);
    EXPECT_EQ(restarted, 1u);
    EXPECT_TRUE(tracker.isPending());
    EXPECT_EQ(tracker.elapsedMs(t2 + std::chrono::milliseconds{40}), 40);

    // Cancel without completing leaves the completed generation untouched
    tracker.markCompleted(restarted);
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    uint64_t const third = tracker.beginTransition(3, PendingSnapshotApply{.readerIndex = 1}, t2);
    EXPECT_EQ(third, 2u);
    tracker.cancelActive();
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    EXPECT_EQ(tracker.generation(), 2u);

    // Superseding bumps the generation and drops the request without clearing a queued snapshot
    uint64_t const superseded = tracker.beginTransition(4, PendingSnapshotApply{.readerIndex = 5}, t2);
    EXPECT_EQ(superseded, 3u);
    tracker.mutablePendingSnapshotApply() = PendingSnapshotApply{.readerIndex = 9, .dimensionGeneration = superseded};
    tracker.supersede();
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_EQ(tracker.generation(), 4u);
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.completedGeneration(), restarted);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.pendingSnapshotApply()->readerIndex, 9u);

    // The following transition skips the generation the supersede consumed
    uint64_t const afterSupersede = tracker.beginTransition(5, PendingSnapshotApply{}, t2);
    EXPECT_EQ(afterSupersede, 5u);
    EXPECT_EQ(tracker.generation(), 5u);

    // cancelIfPending only wins while the request is still Pending, and clears the queued snapshot
    EXPECT_TRUE(tracker.cancelIfPending());
    EXPECT_FALSE(tracker.isPending());
    EXPECT_EQ(tracker.request(), nullptr);
    EXPECT_FALSE(tracker.pendingSnapshotApply().has_value());
    EXPECT_EQ(tracker.generation(), 5u);
    EXPECT_FALSE(tracker.cancelIfPending());

    uint64_t const dispatched        = tracker.beginTransition(6, PendingSnapshotApply{.readerIndex = 2}, t2);
    auto const     dispatchedRequest = tracker.request();
    ASSERT_NE(dispatchedRequest, nullptr);
    dispatchedRequest->status.store(DimensionTransitionStatus::Dispatching);
    EXPECT_FALSE(tracker.cancelIfPending());
    EXPECT_EQ(tracker.request(), dispatchedRequest);
    EXPECT_TRUE(tracker.isPending());
    EXPECT_EQ(tracker.generation(), dispatched);
    ASSERT_TRUE(tracker.pendingSnapshotApply().has_value());

    // noteCompleted records the generation and clears the in-flight state but keeps the request readable
    tracker.noteCompleted(dispatched);
    EXPECT_EQ(tracker.completedGeneration(), dispatched);
    EXPECT_FALSE(tracker.isPending());
    EXPECT_FALSE(tracker.pendingDimensionId().has_value());
    EXPECT_EQ(tracker.settledUpdates(), 0);
    EXPECT_EQ(tracker.elapsedMs(t2), 0);
    EXPECT_EQ(tracker.request(), dispatchedRequest);
    EXPECT_EQ(tracker.request()->generation, dispatched);
}

} // namespace
} // namespace playback::core::replay
