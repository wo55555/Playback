#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/DeferredSeekMoveCoalescer.h"
#include "playback/core/replay/EntityPoseInterpolation.h"
#include "playback/core/replay/EntityRenderPoseStore.h"
#include "playback/core/replay/ReplayActorAnimPolicy.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/io/ZipArchive.h"

#include <cmath>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

EntityRenderKey keyOf(uint32_t id) { return {1, id}; }

EntityRenderPose poseAt(float x, float y, float z, float pitch, float yaw, float headYaw = 0, float bodyYaw = 0) {
    return {
        EntityRenderPosition{x, y, z},
        pitch,
        yaw,
        headYaw,
        bodyYaw
    };
}

ReplaySampleTime at(int64_t tick) { return {tick, 1}; }
ReplaySampleTime mid(int64_t tick) { return {tick * 2 + 1, 2}; }

// interpolateAngle keeps the unwrapped sum, so 360 and 0 are the same heading.
void expectAngleNear(float actual, float expected) {
    float const delta = std::remainder(actual - expected, 360.0f);
    EXPECT_NEAR(delta, 0.0f, 1e-4f);
}

TEST(DeferredSeekMoveCoalescerTest, RemovedActorIsAbsentAtSeekLanding) {
    DeferredSeekMoveCoalescer moves;
    moves.recordMove({1, 2});
    moves.recordMove({2, 4});
    moves.removeActor(1);

    auto const latest = moves.takeLatestMoves();
    ASSERT_EQ(latest.size(), 1u);
    EXPECT_EQ(latest.front().actorUniqueId, 2);
}

TEST(EntityRenderPoseStoreTest, FirstCommitSeedsDistinctFullWidthActorIds) {
    EntityRenderPoseStore store;
    constexpr std::int64_t high = (std::int64_t{1} << 32) + 7;
    constexpr std::int64_t negative = 7 - (std::int64_t{1} << 32);
    store.recordSample({7, 2});
    store.recordSample({high, 4});
    store.recordSample({negative, 6});
    store.commitTick(-1);
    EXPECT_FALSE(store.samplePose(7, at(0)).has_value());
    store.commitTick(5);
    auto const first = store.samplePose(7, mid(4));
    auto const second = store.samplePose(high, mid(4));
    auto const third = store.samplePose(negative, mid(4));
    ASSERT_TRUE(first && second && third);
    EXPECT_FLOAT_EQ(first->position.x, 2.0f);
    EXPECT_FLOAT_EQ(second->position.x, 4.0f);
    EXPECT_FLOAT_EQ(third->position.x, 6.0f);
}

TEST(EntityRenderPoseStoreTest, SamplerInterpolatesOnlyCommittedTicks) {
    auto const              store = std::make_shared<EntityRenderPoseStore>();
    EntityPoseSampler const sampler{store};
    ASSERT_TRUE(static_cast<bool>(sampler));
    store->recordSample({42, 2, 4, 6, 10, 350, 20, 30});
    store->commitTick(8);
    store->recordSample({42, 6, 8, 10, 20, 10, 40, 50});
    auto const prior = sampler.sample(42, at(8));
    ASSERT_TRUE(prior.has_value());
    EXPECT_FLOAT_EQ(prior->position.x, 2.0f);
    store->commitTick(9);
    auto const pose = sampler.sample(42, mid(8));
    ASSERT_TRUE(pose.has_value());
    EXPECT_FLOAT_EQ(pose->position.x, 4.0f);
    EXPECT_FLOAT_EQ(pose->position.y, 6.0f);
    EXPECT_FLOAT_EQ(pose->position.z, 8.0f);
    EXPECT_FLOAT_EQ(pose->pitch, 15.0f);
    expectAngleNear(pose->yaw, 0.0f);
    expectAngleNear(pose->headYaw, 30.0f);
    expectAngleNear(pose->bodyYaw, 40.0f);
}

TEST(EntityRenderPoseStoreTest, CopiedSamplerKeepsCommittedPosesAlive) {
    auto store = std::make_shared<EntityRenderPoseStore>();
    store->recordSample({42, 7});
    store->commitTick(8);
    EntityPoseSampler original{store};
    auto const        copy = original;
    original = {};
    store.reset();

    EXPECT_FALSE(original.hasCommittedPoses());
    EXPECT_FALSE(original.sample(42, at(8)).has_value());
    ASSERT_TRUE(copy.hasCommittedPoses());
    auto const pose = copy.sample(42, at(8));
    ASSERT_TRUE(pose.has_value());
    EXPECT_FLOAT_EQ(pose->position.x, 7.0f);
}

TEST(EntityRenderPoseStoreTest, LandingTickPublishesMovesFlushedAfterInitialCommit) {
    auto const              store = std::make_shared<EntityRenderPoseStore>();
    EntityPoseSampler const sampler{store};
    store->commitTick(12);
    EXPECT_EQ(store->lastCommittedTick(), 12);
    store->recordSample({42, 9});
    EXPECT_FALSE(sampler.hasCommittedPoses());
    store->commitTick(12);
    ASSERT_TRUE(sampler.hasCommittedPoses());
    auto const pose = sampler.sample(42, at(12));
    ASSERT_TRUE(pose.has_value());
    EXPECT_FLOAT_EQ(pose->position.x, 9.0f);
}

TEST(EntityRenderPoseStoreTest, RemovalAndClearDiscardPendingAndPreviousPoses) {
    EntityRenderPoseStore store;
    store.recordSample({1, 1});
    store.recordSample({2, 2});
    store.commitTick(3);
    store.recordSample({1, 4});
    store.removeActor(1);
    EXPECT_FALSE(store.samplePose(1, at(3)).has_value());
    EXPECT_TRUE(store.samplePose(2, at(3)).has_value());
    store.recordSample({1, 8});
    store.commitTick(4);
    auto const replaced = store.samplePose(1, mid(3));
    ASSERT_TRUE(replaced.has_value());
    EXPECT_FLOAT_EQ(replaced->position.x, 8.0f);
    store.recordSample({2, 10});
    store.clear();
    EXPECT_FALSE(store.samplePose(1, at(4)).has_value());
    store.recordSample({1, 12});
    store.commitTick(4);
    EXPECT_FALSE(store.samplePose(2, at(4)).has_value());
    auto const reset = store.samplePose(1, mid(3));
    ASSERT_TRUE(reset.has_value());
    EXPECT_FLOAT_EQ(reset->position.x, 12.0f);
}

TEST(EntityRenderPoseStoreTest, NonFiniteFieldsCannotPoisonTheNextInterval) {
    EntityRenderPoseStore store;
    store.recordSample({1, std::numeric_limits<float>::quiet_NaN()});
    store.recordSample({2, 4});
    store.commitTick(1);
    EXPECT_FALSE(store.samplePose(1, at(1)).has_value());
    store.recordSample({2, 100, 0, 0, 0, 0, 0, std::numeric_limits<float>::infinity()});
    store.recordSample({2, 8});
    store.commitTick(2);
    auto const pose = store.samplePose(2, mid(1));
    ASSERT_TRUE(pose.has_value());
    EXPECT_FLOAT_EQ(pose->position.x, 6.0f);
}

TEST(EntityPoseInterpolationTest, AngleWrapTakesShortestArc) {
    expectAngleNear(interpolateAngle(350.0f, 10.0f, 0.5f), 0.0f);
    expectAngleNear(interpolateAngle(10.0f, 350.0f, 0.5f), 0.0f);
    EXPECT_NEAR(interpolateAngle(350.0f, 10.0f, 1.0f), 370.0f, 1e-4f);
}

TEST(EntityPoseInterpolationTest, ExactTickReturnsCommittedCurrent) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 64, 0, 0, 0), poseAt(4, 64, 8, 10, 20));
    history.commit(10);
    auto const sampled = history.sample(keyOf(1), at(10), true, true, 0, 0);
    ASSERT_TRUE(sampled.has_value());
    EXPECT_FLOAT_EQ(sampled->position.x, 4.0f);
    EXPECT_FLOAT_EQ(sampled->position.z, 8.0f);
    EXPECT_FLOAT_EQ(sampled->yaw, 20.0f);
}

TEST(EntityPoseInterpolationTest, MidpointBlendsPositionAndWrappedYaw) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 350, 350, 10), poseAt(10, 4, -2, 20, 10, 10, 30));
    history.commit(5);
    auto const sampled = history.sample(keyOf(1), mid(4), true, true, 0, 0);
    ASSERT_TRUE(sampled.has_value());
    EXPECT_NEAR(sampled->position.x, 5.0f, 1e-4f);
    EXPECT_NEAR(sampled->position.y, 2.0f, 1e-4f);
    expectAngleNear(sampled->yaw, 0.0f);
    expectAngleNear(sampled->headYaw, 0.0f);
    EXPECT_NEAR(sampled->bodyYaw, 20.0f, 1e-3f);
}

TEST(EntityPoseInterpolationTest, ExtrapolationClampsToIntervalEnds) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(1, 2, 3, 4, 5), poseAt(9, 8, 7, 6, 5));
    history.commit(8);
    auto const before = history.sample(keyOf(1), at(0), true, true, 0, 0);
    auto const after  = history.sample(keyOf(1), at(40), true, true, 0, 0);
    ASSERT_TRUE(before && after);
    EXPECT_FLOAT_EQ(before->position.x, 1.0f);
    EXPECT_FLOAT_EQ(after->position.x, 9.0f);
}

TEST(EntityPoseInterpolationTest, MissingEntityReturnsEmpty) {
    EntityPoseHistory history;
    history.queuePose(keyOf(2), poseAt(0, 0, 0, 0, 0), poseAt(1, 0, 0, 0, 0));
    history.commit(1);
    EXPECT_FALSE(history.sample(keyOf(9), at(1), true, true, 0, 0).has_value());
}

TEST(EntityPoseInterpolationTest, PendingSeedVisibleBeforeFirstCommit) {
    EntityPoseHistory history;
    history.queuePose(keyOf(3), poseAt(0, 0, 0, 0, 0), poseAt(2, 3, 4, 5, 6));
    auto const seeded = history.sample(keyOf(3), at(0), true, true, 0, 0);
    ASSERT_TRUE(seeded.has_value());
    EXPECT_FLOAT_EQ(seeded->position.x, 2.0f);
    EXPECT_FLOAT_EQ(seeded->yaw, 6.0f);
}

TEST(EntityPoseInterpolationTest, RemovalDropsCommittedAndPending) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(1, 0, 0, 0, 0));
    history.commit(1);
    history.queuePose(keyOf(1), poseAt(1, 0, 0, 0, 0), poseAt(2, 0, 0, 0, 0));
    history.remove(keyOf(1));
    EXPECT_FALSE(history.sample(keyOf(1), at(1), true, true, 0, 0).has_value());
    history.commit(2);
    EXPECT_FALSE(history.sample(keyOf(1), at(2), true, true, 0, 0).has_value());
}

TEST(EntityPoseInterpolationTest, ClearDropsEveryTrack) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(1, 0, 0, 0, 0));
    history.queueWalkAnimation(keyOf(1), 0, 1, 0, 0.5f);
    history.queueCameraOffset({0.1f, 1.6f, 0}, 70);
    history.commit(1);
    history.clear();
    EXPECT_FALSE(history.sample(keyOf(1), at(1), true, true, 0, 0).has_value());
    EXPECT_FALSE(history.sampleWalkAnimation(keyOf(1), at(1)).has_value());
    EXPECT_FALSE(history.sampleCameraOffset(at(1)).has_value());
}

TEST(EntityPoseInterpolationTest, CommitIsInvisibleUntilCalled) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(8, 0, 0, 0, 0));
    history.commit(4);
    history.queuePose(keyOf(1), poseAt(8, 0, 0, 0, 0), poseAt(16, 0, 0, 0, 0));
    EXPECT_FLOAT_EQ(history.sample(keyOf(1), at(5), true, true, 0, 0)->position.x, 8.0f);
    history.commit(5);
    EXPECT_NEAR(history.sample(keyOf(1), mid(4), true, true, 0, 0)->position.x, 12.0f, 1e-4f);
}

TEST(EntityPoseInterpolationTest, RepeatedQueueKeepsFirstPrevious) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(1, 0, 0, 0, 0), poseAt(2, 0, 0, 0, 0));
    history.queuePose(keyOf(1), poseAt(9, 0, 0, 0, 90), poseAt(4, 0, 0, 0, 180));
    history.commit(3);
    EXPECT_FLOAT_EQ(history.sample(keyOf(1), at(2), true, true, 0, 0)->position.x, 1.0f);
    EXPECT_FLOAT_EQ(history.sample(keyOf(1), at(3), true, true, 0, 0)->yaw, 180.0f);
}

TEST(EntityPoseInterpolationTest, LaterCommitChainsFromPreviousCurrent) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(10, 0, 0, 0, 0));
    history.commit(1);
    history.queuePose(keyOf(1), poseAt(99, 0, 0, 0, 0), poseAt(20, 0, 0, 0, 0));
    history.commit(2);
    EXPECT_NEAR(history.sample(keyOf(1), mid(1), true, true, 0, 0)->position.x, 15.0f, 1e-4f);
}

TEST(EntityPoseInterpolationTest, WalkAnimationInterpolatesAndClamps) {
    EntityPoseHistory history;
    EXPECT_FALSE(history.sampleWalkAnimation(keyOf(1), at(1)).has_value());
    history.queueWalkAnimation(keyOf(1), 0, 2, 1, 5);
    EXPECT_FLOAT_EQ(history.sampleWalkAnimation(keyOf(1), at(0))->speed, 2.0f);
    history.commit(6);
    auto const sampled = history.sampleWalkAnimation(keyOf(1), mid(5));
    ASSERT_TRUE(sampled.has_value());
    EXPECT_NEAR(sampled->speed, 1.0f, 1e-4f);
    EXPECT_NEAR(sampled->pos, 3.0f, 1e-4f);
    EXPECT_FLOAT_EQ(history.sampleWalkAnimation(keyOf(1), at(9))->speed, 2.0f);
    history.removeWalkAnimation(keyOf(1));
    EXPECT_FALSE(history.sampleWalkAnimation(keyOf(1), at(6)).has_value());
}

TEST(EntityPoseInterpolationTest, LocalViewReplacesStraightPitchAndYaw) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0, 5, 7), poseAt(0, 0, 0, 40, 80, 5, 7));
    history.queueLocalViewSamples(
        keyOf(1),
        {
            {0.25f, 10, 90},
            {0.75f, 30, 10}
    }
    );
    history.commit(2);
    auto const early = history.sample(keyOf(1), ReplaySampleTime{5, 4}, true, true, 0, 0);
    ASSERT_TRUE(early.has_value());
    EXPECT_NEAR(early->pitch, 10.0f, 1e-3f);
    EXPECT_NEAR(early->yaw, 90.0f, 1e-3f);
    EXPECT_FLOAT_EQ(early->headYaw, 5.0f);
    auto const late = history.sample(keyOf(1), ReplaySampleTime{15, 8}, true, true, 0, 0);
    ASSERT_TRUE(late.has_value());
    EXPECT_NEAR(late->pitch, 35.0f, 1e-2f);
    EXPECT_NEAR(late->yaw, 45.0f, 1e-2f);
}

struct RecordedPoseArchive {
    testing::ScopedTempDir      dir;
    testing::ReplayTestContext  game;
    WorldDriver                 driver{game.ctx};
    ReplayArchiveDispatch       dispatch;
    format::PlaybackChunkWriter writer;
    std::string                 error;

    RecordedPoseArchive() {
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext({.y = 64.0f, .fov = 70.0f, .dimensionName = "overworld"});
        writer.endSnapshot();
    }

    void writeViewFrame(float yaw) {
        writer.startAction(action::ActionNames::LocalViewSamples);
        writer.stream().writeVarInt(1);
        writer.stream().writeFloat(0.5f);
        writer.stream().writeFloat(0.0f);
        writer.stream().writeFloat(yaw);
        writer.finishAction(action::ActionNames::LocalViewSamples);
    }

    bool open(int ticks) {
        format::PlaybackMeta meta;
        meta.replayUuid      = "recorded-poses";
        meta.totalTicks      = ticks;
        meta.gameVersion     = "1.26.60";
        meta.protocolVersion = 944;
        meta.chunks.insert_or_assign("chunk_0.bin", format::PlaybackChunkMeta{.duration = ticks});
        auto const bytes = [](std::string const& data) { return std::vector<uint8_t>(data.begin(), data.end()); };
        std::vector<playback::io::ZipWriteEntry> const entries{
            {"metadata.json", bytes(meta.toJson())     },
            {"chunk_0.bin",   bytes(writer.popBuffer())},
        };
        ReplayArchiveContext archive;
        archive.filePath                 = dir.child("poses.playback");
        archive.compatibilityReport.mode = format::ReplayCompatibilityMode::SameProtocol;
        if (!playback::io::writeArchive(archive.filePath, entries, error)) return false;
        if (!driver.onArchiveOpened(archive) || !driver.enterReplayWorld({})) return false;
        testing::makeReadyReplayWorld(driver);
        return driver.worldState().ready
            && dispatch.open(archive.filePath, meta.gameVersion, meta.protocolVersion, &error)
            && dispatch.primeInitialSnapshot(driver, &error);
    }
};

TEST(ReplayArchiveDispatchTest, LocalViewFramesBelongToTheirOwnIntervalIncludingTheFinalTick) {
    RecordedPoseArchive replay;
    replay.writer.writeNextTick();
    replay.writeViewFrame(75.0f);
    replay.writer.writeNextTick();
    replay.writer.writeNextTick();
    replay.writeViewFrame(-35.0f);
    replay.writer.writeNextTick();
    ASSERT_TRUE(replay.open(4)) << replay.error;

    ASSERT_TRUE(replay.dispatch.stepTicks(2, replay.driver, false, &replay.error)) << replay.error;
    auto const curved = replay.dispatch.sampleEntityAnchor(mid(1), {});
    ASSERT_TRUE(curved);
    expectAngleNear(curved->yaw, 75.0f);
    ASSERT_TRUE(replay.dispatch.stepTicks(1, replay.driver, false, &replay.error)) << replay.error;
    auto const straight = replay.dispatch.sampleEntityAnchor(mid(2), {});
    ASSERT_TRUE(straight);
    expectAngleNear(straight->yaw, 0.0f);
    ASSERT_TRUE(replay.dispatch.stepTicks(1, replay.driver, false, &replay.error)) << replay.error;
    auto const tail = replay.dispatch.sampleEntityAnchor(mid(3), {});
    ASSERT_TRUE(tail);
    expectAngleNear(tail->yaw, -35.0f);
}

TEST(ReplayArchiveDispatchTest, CameraDeltasSurviveOmittedTicksAndSeekUntilReplaced) {
    RecordedPoseArchive replay;
    replay.writer.writeLocalCameraOffset(0, 1.5f, 0, 91);
    replay.writer.writeNextTick();
    replay.writer.writeNextTick();
    replay.writer.writeNextTick();
    replay.writer.writeLocalCameraOffset(0, 0, 0, 82, true, 20, 80, 0, 90, 0);
    format::EntityMoveSample const move{.actorUniqueId = protocol::kRecordedPlayerUniqueId, .y = 66, .isPlayer = true};
    replay.writer.writeMoveEntities(std::span{&move, 1});
    replay.writer.writeNextTick();
    replay.writer.writeNextTick();
    replay.writer.writeLocalCameraOffset(0, 0.5f, 0, 85);
    replay.writer.writeNextTick();
    replay.writer.writeNextTick();
    ASSERT_TRUE(replay.open(7)) << replay.error;

    auto const check = [&](ReplaySampleTime time, float y, float fov) {
        auto const view = replay.dispatch.sampleEntityAnchor(time, {});
        ASSERT_TRUE(view);
        EXPECT_FLOAT_EQ(view->y, y);
        EXPECT_FLOAT_EQ(view->fov, fov);
    };
    check(at(0), 64, 70);
    ASSERT_TRUE(replay.dispatch.stepTicks(2, replay.driver, false, &replay.error)) << replay.error;
    check(mid(1), 65.5f, 91);
    check(at(2), 65.5f, 91);
    ASSERT_TRUE(replay.dispatch.seekToTick(3, replay.driver, &replay.error)) << replay.error;
    check(at(3), 65.5f, 91);
    ASSERT_TRUE(replay.dispatch.stepTicks(2, replay.driver, false, &replay.error)) << replay.error;
    check(at(5), 80, 82);
    ASSERT_TRUE(replay.dispatch.stepTicks(1, replay.driver, false, &replay.error)) << replay.error;
    check(mid(5), 73.125f, 83.5f);
    check(at(6), 66.5f, 85);
    ASSERT_TRUE(replay.dispatch.stepTicks(1, replay.driver, false, &replay.error)) << replay.error;
    ASSERT_EQ(replay.dispatch.appliedTick(), 7);
    check(at(7), 66.5f, 85);
    ASSERT_TRUE(replay.dispatch.seekToTick(0, replay.driver, &replay.error)) << replay.error;
    check(at(0), 64, 70);
    ASSERT_TRUE(replay.dispatch.seekToTick(2, replay.driver, &replay.error)) << replay.error;
    check(at(2), 65.5f, 91);
}

TEST(ReplayArchiveDispatchTest, RemoteAnchorsApplyMobEyeHeightOnlyOnce) {
    RecordedPoseArchive replay;
    // MoveEntities omits player identity. Without a PlayerList, the roster uses the spawn runtime ID.
    protocol::MinimalAddPlayerSpec spawn{};
    spawn.uuid[0]   = 1;
    spawn.name      = "Remote";
    spawn.runtimeId = 43;
    spawn.uniqueId  = 43;
    replay.writer.writeGamePacket(protocol::PacketIds::AddPlayer, protocol::encodeMinimalAddPlayer(spawn));
    format::EntityMoveSample moves[]{{.actorUniqueId = 42, .y = 64}, {.actorUniqueId = 43, .y = 64}};
    replay.writer.writeMoveEntities(moves);
    replay.writer.writeNextTick();
    moves[0].y = moves[1].y = 66;
    replay.writer.writeMoveEntities(moves);
    replay.writer.writeNextTick();
    ASSERT_TRUE(replay.open(2)) << replay.error;
    ASSERT_TRUE(replay.dispatch.stepTicks(2, replay.driver, false, &replay.error)) << replay.error;
    auto const mob    = replay.dispatch.sampleEntityAnchor(mid(1), "42");
    auto const player = replay.dispatch.sampleEntityAnchor(mid(1), "43");
    ASSERT_TRUE(mob && player);
    EXPECT_FLOAT_EQ(mob->y, 66.5f);
    EXPECT_FLOAT_EQ(player->y, 65.0f);
}

TEST(EntityPoseInterpolationTest, RemotePostureBlendsFromStandingThroughSneakingToSwimming) {
    EntityPoseHistory history;
    auto const        pose = poseAt(0, 64, 0, 0, 0);
    history.queuePose(keyOf(1), pose, pose);
    history.commit(2);
    PlayerPosture const sneak{.sneaking = true};
    PlayerPosture const swim{.sneaking = true, .swimming = true};
    auto const check = [&](PlayerPosture from, PlayerPosture to, ReplaySampleTime time, float expected) {
        float const offset = interpolatePostureOffsetY(from, to, time.partialTick());
        auto const  view   = history.sample(keyOf(1), time, false, true, 1.62f, offset);
        ASSERT_TRUE(view);
        EXPECT_NEAR(view->position.y, expected, 1e-4f);
    };
    check({}, sneak, mid(1), 63.825f);
    check({}, sneak, at(2), 63.65f);
    check(sneak, swim, mid(1), 63.215f);
    check(sneak, swim, at(2), 62.78f);
    check(swim, {}, mid(1), 63.39f);
    check({}, {.crawling = true}, at(2), 62.78f);
    check({}, {.gliding = true}, at(2), 62.78f);
}

TEST(EntityPoseInterpolationTest, HeldPoseExpiresOnTwentiethMissingPlayedTick) {
    FollowHeldPose held;
    keyframe::CameraRenderState const pose{1, 2, 3, 4, 5, 6, 75};
    ASSERT_TRUE(held.update(0, pose));
    for (int tick = 1; tick < 20; ++tick) {
        auto const sample = held.update(tick, std::nullopt);
        ASSERT_TRUE(sample);
        EXPECT_TRUE(*sample == pose);
        EXPECT_TRUE(held.update(tick, std::nullopt));
    }
    EXPECT_TRUE(held.update(20, std::nullopt, true));
    EXPECT_FALSE(held.update(20, std::nullopt));
    EXPECT_FALSE(held.update(21, std::nullopt, true));
    ASSERT_TRUE(held.update(22, pose));
    auto invalid = pose;
    invalid.y = std::numeric_limits<float>::quiet_NaN();
    auto const recovered = held.update(23, invalid);
    ASSERT_TRUE(recovered);
    EXPECT_TRUE(*recovered == pose);
    held.clear();
    EXPECT_FALSE(held.update(24, std::nullopt));
}

TEST(EntityPoseInterpolationTest, RidingAcceptsSixteenLinksAndRejectsOverflowAndNestedCycles) {
    EntityPoseHistory history;
    for (uint32_t id = 1; id <= 18; ++id) {
        auto const pose = poseAt(0, 64, 0, 0, 0);
        history.queuePose(keyOf(id), pose, pose);
        if (id <= 16) history.noteRidingAttachment(keyOf(id), ReplayRidingAttachment{keyOf(id + 1), {0, 1, 0}});
    }
    history.commit(1);
    auto const check = [&](float y) {
        auto const pose = history.sample(keyOf(1), at(1), false, true, 0, 0);
        ASSERT_TRUE(pose);
        EXPECT_FLOAT_EQ(pose->position.y, y);
    };
    check(80);
    history.noteRidingAttachment(keyOf(17), ReplayRidingAttachment{keyOf(18), {0, 1, 0}});
    check(64);
    history.noteRidingAttachment(keyOf(4), ReplayRidingAttachment{keyOf(2), {0, 1, 0}});
    check(64);
}

TEST(EntityPoseInterpolationTest, RidingChainRotatesSeatWithVehicleYaw) {
    // Seat (1, 1, 0) at vehicleTickYaw 0, vehicle yaw 90:
    // deltaYaw = remainder(90 - 0, 360) = 90
    // rad = 90 * (pi/180), cos(rad) ~= 0, sin(rad) = 1
    // rotated = (1*cos - 0*sin, 1, 1*sin + 0*cos) = (0, 1, 1)
    // position = vehicle (10, 64, 0) + rotated = (10, 65, 1)
    // Yaw -90 flips sin to -1, so z becomes -1 and the sign is not a free choice.
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 64, 0, 0, 0), poseAt(10, 64, 0, 0, 90));
    history.queuePose(keyOf(2), poseAt(1, 65, 0, 0, 0), poseAt(1, 65, 0, 0, 0));
    history.noteRidingAttachment(
        keyOf(2),
        ReplayRidingAttachment{
            keyOf(1),
            {1, 1, 0},
            0
    }
    );
    history.commit(4);
    auto const attached = history.sample(keyOf(2), at(4), true, true, 0, 0);
    ASSERT_TRUE(attached.has_value());
    EXPECT_NEAR(attached->position.x, 10.0f, 1e-4f);
    EXPECT_NEAR(attached->position.y, 65.0f, 1e-4f);
    EXPECT_NEAR(attached->position.z, 1.0f, 1e-4f);

    EntityPoseHistory opposite;
    opposite.queuePose(keyOf(1), poseAt(0, 64, 0, 0, 0), poseAt(10, 64, 0, 0, -90));
    opposite.queuePose(keyOf(2), poseAt(1, 65, 0, 0, 0), poseAt(1, 65, 0, 0, 0));
    opposite.noteRidingAttachment(
        keyOf(2),
        ReplayRidingAttachment{
            keyOf(1),
            {1, 1, 0},
            0
    }
    );
    opposite.commit(4);
    auto const flipped = opposite.sample(keyOf(2), at(4), true, true, 0, 0);
    ASSERT_TRUE(flipped.has_value());
    EXPECT_NEAR(flipped->position.x, 10.0f, 1e-4f);
    EXPECT_NEAR(flipped->position.z, -1.0f, 1e-4f);
}

TEST(EntityPoseInterpolationTest, RidingLookupRefreshesAndCyclesAreRejected) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(5, 0, 0, 0, 0));
    history.queuePose(keyOf(2), poseAt(0, 0, 0, 0, 0), poseAt(0, 0, 0, 0, 0));
    history.commit(1);
    history.refreshRidingAttachments({keyOf(2)}, [](EntityRenderKey) {
        return std::optional<ReplayRidingAttachment>{
            ReplayRidingAttachment{keyOf(1), {0, 2, 0}, 0}
        };
    });
    auto const seated = history.sample(keyOf(2), at(1), false, true, 0, -0.35f);
    ASSERT_TRUE(seated.has_value());
    EXPECT_NEAR(seated->position.y, 2.0f, 1e-4f);
    history.noteRidingAttachment(
        keyOf(1),
        ReplayRidingAttachment{
            keyOf(2),
            {1, 0, 0},
            0
    }
    );
    EXPECT_FLOAT_EQ(history.sample(keyOf(2), at(1), true, true, 0, 0)->position.x, 0.0f);
}

TEST(EntityPoseInterpolationTest, CameraOffsetBlendsAndRejectsInvalidFov) {
    EntityPoseHistory history;
    history.queueCameraOffset({0, 1.62f, 0}, 0);
    EXPECT_FLOAT_EQ(history.sampleCameraOffset(at(0))->fov, 0.0f);
    history.commit(1);
    history.queueCameraOffset({0, 1.27f, 0.2f}, 90);
    history.commit(2);
    auto const sampled = history.sampleCameraOffset(mid(1));
    ASSERT_TRUE(sampled.has_value());
    EXPECT_NEAR(sampled->offset.y, 1.445f, 1e-4f);
    EXPECT_FLOAT_EQ(sampled->fov, 90.0f);
    history.queueCameraOffset({0, 0, 0}, 200);
    history.commit(3);
    EXPECT_FLOAT_EQ(history.sampleCameraOffset(at(3))->fov, 0.0f);
}

TEST(EntityPoseInterpolationTest, CameraSampleAddsOffsetAndFov) {
    EntityPoseHistory history;
    history.queuePose(keyOf(7), poseAt(10, 64, -3, 12, 40), poseAt(10, 64, -3, 12, 40));
    history.queueCameraOffset({0, 1.62f, 0.5f}, 80);
    history.commit(1);
    auto const camera = history.sampleCamera(keyOf(7), at(1));
    ASSERT_TRUE(camera.has_value());
    EXPECT_NEAR(camera->y, 65.62f, 1e-4f);
    EXPECT_FLOAT_EQ(camera->z, -2.5f);
    EXPECT_FLOAT_EQ(camera->fov, 80.0f);
    EXPECT_FLOAT_EQ(camera->yaw, 40.0f);
}

TEST(EntityPoseInterpolationTest, NonPlayerAddsEyeHeightAndUsesHeadYaw) {
    EntityPoseHistory history;
    history.queuePose(keyOf(4), poseAt(0, 70, 0, 5, 10, 80, 10), poseAt(0, 70, 0, 5, 10, 80, 10));
    history.commit(1);
    auto const mob = history.sample(keyOf(4), at(1), false, false, 1.5f, -9);
    ASSERT_TRUE(mob.has_value());
    EXPECT_FLOAT_EQ(mob->position.y, 71.5f);
    EXPECT_FLOAT_EQ(mob->yaw, 80.0f);
    EXPECT_NEAR(history.sample(keyOf(4), at(1), false, true, 1.5f, -0.35f)->position.y, 69.65f, 1e-4f);
}

TEST(EntityPoseInterpolationTest, NonFiniteQueueIsDropped) {
    EntityPoseHistory history;
    float const       nan = std::numeric_limits<float>::quiet_NaN();
    history.queuePose(keyOf(1), poseAt(nan, 0, 0, 0, 0), poseAt(1, 0, 0, 0, 0));
    history.queueWalkAnimation(keyOf(1), 0, nan, 0, 1);
    history.commit(1);
    EXPECT_FALSE(history.sample(keyOf(1), at(1), true, true, 0, 0).has_value());
    EXPECT_FALSE(history.sampleWalkAnimation(keyOf(1), at(1)).has_value());
}

TEST(EntityPoseInterpolationTest, NegativeCommitAndTinyYawRotationAreNoOps) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(1, 0, 0, 0, 0));
    history.commit(-1);
    EXPECT_FLOAT_EQ(history.sample(keyOf(1), at(0), true, true, 0, 0)->position.x, 1.0f);
    EXPECT_FLOAT_EQ(rotateHorizontalOffset({2, 3, 4}, 1e-6f).z, 4.0f);
    EXPECT_NEAR(rotateHorizontalOffset({1, 0, 0}, 90).z, 1.0f, 1e-5f);
}

TEST(EntityPoseInterpolationTest, RemovingVehicleBreaksTheChain) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(8, 0, 0, 0, 0));
    history.queuePose(keyOf(2), poseAt(1, 1, 1, 0, 15), poseAt(1, 1, 1, 0, 15));
    history.noteRidingAttachment(
        keyOf(2),
        ReplayRidingAttachment{
            keyOf(1),
            {0, 1, 0},
            0
    }
    );
    history.commit(1);
    EXPECT_FLOAT_EQ(history.sample(keyOf(2), at(1), true, true, 0, 0)->position.x, 8.0f);
    history.remove(keyOf(1));
    auto const freed = history.sample(keyOf(2), at(1), true, true, 0, 0);
    ASSERT_TRUE(freed.has_value());
    EXPECT_FLOAT_EQ(freed->position.x, 1.0f);
    EXPECT_FLOAT_EQ(freed->yaw, 15.0f);
}

TEST(EntityPoseInterpolationTest, HasCommittedPosesTracksCommittedStateOnly) {
    EntityPoseHistory history;
    EXPECT_FALSE(history.hasCommittedPoses());

    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(2, 0, 0, 0, 0));
    EXPECT_FALSE(history.hasCommittedPoses());

    history.commit(1);
    EXPECT_TRUE(history.hasCommittedPoses());

    history.remove(keyOf(1));
    EXPECT_FALSE(history.hasCommittedPoses());

    history.queuePose(keyOf(2), poseAt(0, 0, 0, 0, 0), poseAt(3, 0, 0, 0, 0));
    history.commit(2);
    EXPECT_TRUE(history.hasCommittedPoses());

    history.clear();
    EXPECT_FALSE(history.hasCommittedPoses());
}

TEST(EntityPoseInterpolationTest, SampleCommittedPoseSkipsPendingAndModifiersButAppliesLocalView) {
    EntityPoseHistory history;
    // Pending-only entity must not be returned by sampleCommittedPose.
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(10, 0, 0, 0, 0));
    EXPECT_FALSE(history.sampleCommittedPose(keyOf(1), at(1)).has_value());

    // Commit vehicle + passenger + camera offset + local view.
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(10, 0, 0, 0, 0));
    history.queuePose(keyOf(2), poseAt(0, 64, 0, 0, 10, 80, 10), poseAt(4, 64, 0, 20, 30, 80, 30));
    history.queueCameraOffset({0, 1.62f, 0.5f}, 80);
    history.queueLocalViewSamples(
        keyOf(2),
        {
            LocalViewSample{0.5f, 45.0f, 120.0f}
    }
    );
    history.commit(1);
    history.noteRidingAttachment(
        keyOf(2),
        ReplayRidingAttachment{
            keyOf(1),
            {0, 2, 0},
            0
    }
    );

    // Pending-only entity after another entity is committed still returns empty.
    history.queuePose(keyOf(3), poseAt(0, 0, 0, 0, 0), poseAt(5, 0, 0, 0, 0));
    EXPECT_FALSE(history.sampleCommittedPose(keyOf(3), at(1)).has_value());

    // sampleCommittedPose ignores riding attachment and camera offset, and applies local view at midpoint.
    auto const sampled = history.sampleCommittedPose(keyOf(2), mid(0));
    ASSERT_TRUE(sampled.has_value());
    EXPECT_NEAR(sampled->position.x, 2.0f, 1e-4f);
    EXPECT_NEAR(sampled->position.y, 64.0f, 1e-4f);
    EXPECT_NEAR(sampled->position.z, 0.0f, 1e-4f);
    expectAngleNear(sampled->pitch, 45.0f);
    expectAngleNear(sampled->yaw, 120.0f);
}

TEST(EntityPoseInterpolationTest, PublishRidingAttachmentsUpdatesAndRemovesInBatch) {
    EntityPoseHistory history;
    history.queuePose(keyOf(1), poseAt(0, 0, 0, 0, 0), poseAt(10, 0, 0, 0, 0));
    history.queuePose(keyOf(2), poseAt(1, 2, 3, 0, 0), poseAt(1, 2, 3, 0, 0));
    history.queuePose(keyOf(3), poseAt(4, 5, 6, 0, 0), poseAt(4, 5, 6, 0, 0));
    history.commit(1);

    history.publishRidingAttachments({
        {keyOf(2), ReplayRidingAttachment{keyOf(1), {0, 1, 0}, 0}},
        {keyOf(3), ReplayRidingAttachment{keyOf(1), {0, 3, 0}, 0}},
    });

    auto const seated2 = history.sample(keyOf(2), at(1), true, true, 0, 0);
    auto const seated3 = history.sample(keyOf(3), at(1), true, true, 0, 0);
    ASSERT_TRUE(seated2 && seated3);
    EXPECT_NEAR(seated2->position.x, 10.0f, 1e-4f);
    EXPECT_NEAR(seated2->position.y, 1.0f, 1e-4f);
    EXPECT_NEAR(seated3->position.x, 10.0f, 1e-4f);
    EXPECT_NEAR(seated3->position.y, 3.0f, 1e-4f);

    // Remove keyOf(2) via nullopt and keyOf(3) via non-finite seat offset in one batch.
    float const nan = std::numeric_limits<float>::quiet_NaN();
    history.publishRidingAttachments({
        {keyOf(2), std::nullopt                                    },
        {keyOf(3), ReplayRidingAttachment{keyOf(1), {nan, 0, 0}, 0}},
    });

    auto const freed2 = history.sample(keyOf(2), at(1), true, true, 0, 0);
    auto const freed3 = history.sample(keyOf(3), at(1), true, true, 0, 0);
    ASSERT_TRUE(freed2 && freed3);
    EXPECT_FLOAT_EQ(freed2->position.x, 1.0f);
    EXPECT_FLOAT_EQ(freed2->position.y, 2.0f);
    EXPECT_FLOAT_EQ(freed3->position.x, 4.0f);
    EXPECT_FLOAT_EQ(freed3->position.y, 5.0f);
}

TEST(ReplayActorAnimPolicyTest, GuardStoreAndRewindResetTracksBeforeCheckingTickBoundary) {
    auto const guard = planReplayAnimSync(true, false, 8, 8, std::nullopt, true);
    EXPECT_EQ(guard.action, ReplayAnimSyncAction::ResetAndHold);
    EXPECT_TRUE(guard.resetTracks);
    EXPECT_FALSE(guard.beginTick);
    EXPECT_FALSE(guard.advanceIdle);
    EXPECT_TRUE(guard.runItemUse);

    auto const store = planReplayAnimSync(false, true, 8, 8, false, false);
    EXPECT_EQ(store.action, ReplayAnimSyncAction::AdvanceTick);
    EXPECT_TRUE(store.resetTracks);
    EXPECT_TRUE(store.beginTick);
    EXPECT_TRUE(store.advanceIdle);
    EXPECT_TRUE(store.runItemUse);

    auto const rewind = planReplayAnimSync(false, false, 7, 8, std::nullopt, false);
    EXPECT_EQ(rewind.action, ReplayAnimSyncAction::ResetAndHold);
    EXPECT_TRUE(rewind.resetTracks);
    EXPECT_FALSE(rewind.runItemUse);
}

TEST(ReplayActorAnimPolicyTest, BulkCatchUpSkipsIdleAndCommittedTicksOnlyHoldOnRequest) {
    auto const bulk = planReplayAnimSync(false, false, 9, 8, true, false);
    EXPECT_EQ(bulk.action, ReplayAnimSyncAction::AdvanceTick);
    EXPECT_FALSE(bulk.resetTracks);
    EXPECT_TRUE(bulk.beginTick);
    EXPECT_FALSE(bulk.advanceIdle);
    EXPECT_TRUE(bulk.runItemUse);

    auto const hold = planReplayAnimSync(false, false, 9, 9, false, true);
    EXPECT_EQ(hold.action, ReplayAnimSyncAction::HoldBetweenTicks);
    EXPECT_FALSE(hold.resetTracks);
    EXPECT_FALSE(hold.beginTick);
    EXPECT_FALSE(hold.advanceIdle);
    EXPECT_TRUE(hold.runItemUse);

    auto const noop = planReplayAnimSync(false, false, 9, 9, false, false);
    EXPECT_EQ(noop.action, ReplayAnimSyncAction::Noop);
    EXPECT_FALSE(noop.resetTracks);
    EXPECT_FALSE(noop.beginTick);
    EXPECT_FALSE(noop.advanceIdle);
    EXPECT_FALSE(noop.runItemUse);
}

TEST(ReplayActorAnimPolicyTest, GlideStepsOnlyRecordedPlayersAndAvoidsRepeatingMovementOutsideCatchUp) {
    EXPECT_TRUE(shouldStepReplayGlide(true, false, false));
    EXPECT_FALSE(shouldStepReplayGlide(true, true, false));
    EXPECT_TRUE(shouldStepReplayGlide(true, true, true));
    EXPECT_FALSE(shouldStepReplayGlide(false, false, false));
    EXPECT_FALSE(shouldStepReplayGlide(false, true, true));
}

TEST(ReplayActorAnimPolicyTest, TrackReplacementDropsOldBaseline) {
    EXPECT_EQ(planReplayTrack(false, true, true), ReplayTrackAction::Drop);
    EXPECT_EQ(planReplayTrack(false, false, false), ReplayTrackAction::Drop);
    EXPECT_EQ(planReplayTrack(true, true, false), ReplayTrackAction::Keep);
    EXPECT_EQ(planReplayTrack(true, true, true), ReplayTrackAction::Keep);
    EXPECT_EQ(planReplayTrack(true, false, false), ReplayTrackAction::Drop);

    ItemUseTickTracker use;
    int                item{};
    use.beginTick(false);
    EXPECT_EQ(use.step(7, true, &item, 9, true), 8);
    EXPECT_EQ(use.holdBaseline(7, true, &item, 3), 8);
    ASSERT_EQ(planReplayTrack(true, false, true), ReplayTrackAction::Replace);
    use.endUse(7);
    EXPECT_EQ(use.holdBaseline(7, true, &item, 3), 3);
}

TEST(ReplayActorAnimPolicyTest, DuplicateMoveRefreshesFlagsOnly) {
    ReplayTrackState state;
    auto const first = beginReplayMove(state, true, true, false);
    ASSERT_TRUE(first.firstMove);
    EXPECT_TRUE(first.stepGlide);
    EXPECT_TRUE(state.recordedPlayer);
    EXPECT_FALSE(state.grounded);
    ASSERT_TRUE(stepReplayMoveWalk(state, 1, 0, true, false, 4).publish);

    auto const duplicateLive = beginReplayMove(state, true, true, true);
    EXPECT_FALSE(duplicateLive.firstMove);
    EXPECT_FALSE(duplicateLive.stepGlide);
    EXPECT_TRUE(state.recordedPlayer);
    EXPECT_TRUE(state.grounded);

    auto const duplicate = beginReplayMove(state, true, false, false);
    EXPECT_FALSE(duplicate.firstMove);
    EXPECT_FALSE(duplicate.stepGlide);
    EXPECT_FALSE(state.recordedPlayer);
    EXPECT_FALSE(state.grounded);
    EXPECT_TRUE(state.moved);
    EXPECT_TRUE(state.walking);
    EXPECT_FLOAT_EQ(state.walk.pos, 0.4f);
    EXPECT_EQ(state.walk.lastTick, 4);

    ReplayTrackState nonPlayer;
    auto const mob = beginReplayMove(nonPlayer, true, false, false);
    EXPECT_TRUE(mob.firstMove);
    EXPECT_FALSE(mob.stepGlide);
    EXPECT_FALSE(nonPlayer.recordedPlayer);

    ReplayTrackState nonSamplePlayer;
    auto const entity = beginReplayMove(nonSamplePlayer, false, true, true);
    EXPECT_TRUE(entity.firstMove);
    EXPECT_FALSE(entity.stepGlide);
    EXPECT_FALSE(nonSamplePlayer.recordedPlayer);
}

TEST(ReplayActorAnimPolicyTest, RidingAndMissingPreviousSuppressDistance) {
    ReplayTrackState state;
    auto const walk = stepReplayMoveWalk(state, -3, 4, true, false, 1);
    ASSERT_TRUE(walk.publish);
    ASSERT_TRUE(walk.distance.has_value());
    EXPECT_FLOAT_EQ(*walk.distance, 5.0f);

    auto const riding = stepReplayMoveWalk(state, -3, 4, true, true, 2);
    EXPECT_TRUE(riding.publish);
    EXPECT_FALSE(riding.distance.has_value());
    EXPECT_FLOAT_EQ(riding.previousSpeed, 0.4f);
    EXPECT_FLOAT_EQ(riding.previousPos, 0.4f);
    EXPECT_FLOAT_EQ(state.walk.speedNew, 0.24f);

    auto const missing = stepReplayMoveWalk(state, -3, 4, false, false, 3);
    EXPECT_TRUE(missing.publish);
    EXPECT_FALSE(missing.distance.has_value());
    EXPECT_FLOAT_EQ(state.walk.speedNew, 0.144f);
    EXPECT_EQ(state.walk.lastTick, 3);
}

TEST(ReplayActorAnimPolicyTest, FinishConsumesMoveOnceAndPublishesSettledWalk) {
    ReplayTrackState state;
    ASSERT_TRUE(beginReplayMove(state, true, true, true).firstMove);
    ASSERT_TRUE(stepReplayMoveWalk(state, 0.0001f, 0, true, false, 4).publish);
    auto finish = [&](int tick) {
        auto const sync = planReplayAnimSync(false, false, tick, tick - 1, false, false);
        return finishReplayTrack(state, sync, tick, false, true, true, false, true);
    };
    auto const moved = finish(5);
    EXPECT_FALSE(state.moved);
    EXPECT_EQ(state.walk.lastTick, 5);
    EXPECT_FALSE(moved.walk.publish);
    EXPECT_FALSE(moved.stepGlide);
    EXPECT_TRUE(moved.runItemUse);
    EXPECT_TRUE(moved.capturePosture);

    auto const idle = finish(6);
    EXPECT_TRUE(idle.stepGlide);
    EXPECT_TRUE(idle.walk.publish);
    EXPECT_FALSE(idle.walk.distance.has_value());
    EXPECT_TRUE(state.walking);
    auto const previous = state.walk;
    auto const settled  = finish(7);
    EXPECT_TRUE(settled.walk.publish);
    EXPECT_FLOAT_EQ(settled.walk.previousSpeed, previous.speedNew);
    EXPECT_FLOAT_EQ(settled.walk.previousPos, previous.pos);
    EXPECT_FLOAT_EQ(state.walk.speedNew, 0.0f);
    EXPECT_FALSE(state.walking);
    EXPECT_FALSE(finish(8).walk.publish);
}

TEST(ReplayActorAnimPolicyTest, HoldPreservesPendingMovement) {
    ReplayTrackState state;
    ASSERT_TRUE(beginReplayMove(state, true, true, false).firstMove);
    ASSERT_TRUE(stepReplayMoveWalk(state, 1, 0, true, false, 4).publish);
    auto const hold = planReplayAnimSync(false, false, 5, 4, std::nullopt, true);
    auto const held = finishReplayTrack(state, hold, 5, false, true, true, false, true);
    EXPECT_TRUE(held.runItemUse);
    EXPECT_FALSE(held.stepGlide);
    EXPECT_FALSE(held.capturePosture);
    EXPECT_FALSE(held.walk.publish);
    EXPECT_TRUE(state.moved);
    EXPECT_EQ(state.walk.lastTick, 4);
    EXPECT_FLOAT_EQ(state.walk.pos, 0.4f);

    auto const bulk = planReplayAnimSync(false, false, 5, 4, true, false);
    auto const snap = finishReplayTrack(state, bulk, 5, true, true, true, false, false);
    EXPECT_TRUE(snap.stepGlide);
    EXPECT_FALSE(snap.capturePosture);
    EXPECT_FALSE(state.moved);
    EXPECT_EQ(state.walk.lastTick, 5);
    EXPECT_FALSE(finishReplayTrack(state, bulk, 6, true, true, true, false, false).walk.publish);
    EXPECT_EQ(state.walk.lastTick, 5);
}

TEST(ReplayActorAnimPolicyTest, SubjectUseFallbackRunsOnceForValidIds) {
    ReplayTrackState state;
    auto const hold = planReplayAnimSync(false, false, 5, 5, std::nullopt, true);
    EXPECT_FALSE(finishReplayTrack(state, hold, 5, false, true, true, false, false).runItemUse);
    EXPECT_FALSE(finishReplayTrack(state, hold, 5, false, false, true, true, false).runItemUse);
    EXPECT_FALSE(finishReplayTrack(state, hold, 5, false, true, false, true, false).runItemUse);
    auto const subject = finishReplayTrack(state, hold, 5, false, true, true, true, false);
    ASSERT_TRUE(subject.runItemUse);
    EXPECT_TRUE(needsReplaySubjectUse(true, true, false, 7));
    EXPECT_FALSE(needsReplaySubjectUse(true, true, subject.runItemUse, 7));
    EXPECT_FALSE(needsReplaySubjectUse(false, true, false, 7));
    EXPECT_FALSE(needsReplaySubjectUse(true, false, false, 7));
    EXPECT_FALSE(needsReplaySubjectUse(true, true, false, std::nullopt));
    EXPECT_FALSE(needsReplaySubjectUse(true, true, false, 0));
    EXPECT_FALSE(needsReplaySubjectUse(true, true, false, -1));
    EXPECT_TRUE(needsReplaySubjectUse(true, true, false, -2));
}

TEST(ReplayActorAnimPolicyTest, FollowerExcludesRecorderAndSnapsAcrossTickGaps) {
    auto const next = planReplayAnimCommit(true, true, true, false, false, 8, 7);
    EXPECT_TRUE(next.captureFollower);
    EXPECT_FALSE(next.snapFollower);
    EXPECT_FALSE(planReplayAnimCommit(true, true, true, true, false, 8, 7).captureFollower);
    EXPECT_FALSE(planReplayAnimCommit(true, false, true, false, false, 8, 7).captureFollower);
    EXPECT_FALSE(planReplayAnimCommit(true, true, false, false, false, 8, 7).captureFollower);
    EXPECT_TRUE(planReplayAnimCommit(true, true, true, false, false, 0, -1).snapFollower);
    EXPECT_TRUE(planReplayAnimCommit(true, true, true, false, false, 9, 7).snapFollower);
    EXPECT_TRUE(planReplayAnimCommit(true, true, true, false, false, 6, 7).snapFollower);
    constexpr int first = std::numeric_limits<int>::min();
    constexpr int last  = std::numeric_limits<int>::max();
    EXPECT_TRUE(planReplayAnimCommit(true, true, true, false, false, first, last).snapFollower);
}

TEST(ReplayActorAnimPolicyTest, CommitOnlyAfterBeginTickIncludingBulk) {
    auto const hold = planReplayAnimCommit(false, true, true, false, true, 7, 7);
    EXPECT_FALSE(hold.commit);
    EXPECT_FALSE(hold.captureFollower);
    EXPECT_TRUE(hold.snapFollower);
    EXPECT_TRUE(planReplayAnimCommit(true, false, false, false, false, 8, 7).commit);
    auto const bulk = planReplayAnimCommit(true, true, true, false, true, 8, 7);
    EXPECT_TRUE(bulk.commit);
    EXPECT_TRUE(bulk.captureFollower);
    EXPECT_TRUE(bulk.snapFollower);
}

TEST(ReplayActorAnimPolicyTest, ActorCaptureReadsUnknownMetadataEvenWithoutSpawn) {
    auto const unknown = planActorCapture(false, false, false, true, true, false);
    EXPECT_TRUE(unknown.includeActor);
    EXPECT_FALSE(unknown.captureLocal);
    EXPECT_TRUE(unknown.readMetadata);
    EXPECT_FALSE(unknown.emitActorSpawn);
    EXPECT_FALSE(unknown.emitLocalSpawn);

    auto const known = planActorCapture(true, false, true, false, true, true);
    EXPECT_TRUE(known.includeActor);
    EXPECT_FALSE(known.captureLocal);
    EXPECT_FALSE(known.readMetadata);
    EXPECT_FALSE(known.emitActorSpawn);
    EXPECT_FALSE(known.emitLocalSpawn);

    auto const excluded = planActorCapture(false, true, false, true, true, true);
    EXPECT_FALSE(excluded.includeActor);
    EXPECT_FALSE(excluded.readMetadata);
    EXPECT_FALSE(excluded.emitActorSpawn);
}

TEST(ReplayActorAnimPolicyTest, LocalCaptureKeepsSpawnFlagsIndependentWhenSharingActorState) {
    auto const local = planActorCapture(true, false, true, true, true, true);
    EXPECT_TRUE(local.includeActor);
    EXPECT_TRUE(local.captureLocal);
    EXPECT_TRUE(local.readMetadata);
    EXPECT_TRUE(local.emitLocalSpawn);
    EXPECT_FALSE(local.emitActorSpawn);
    EXPECT_FALSE(local.stripLocalSpawn);
    EXPECT_TRUE(local.stripActorSpawn);

    auto const actor = planActorCapture(true, false, false, true, false, true);
    EXPECT_FALSE(actor.emitLocalSpawn);
    EXPECT_TRUE(actor.emitActorSpawn);
    EXPECT_TRUE(actor.stripLocalSpawn);
    EXPECT_FALSE(actor.stripActorSpawn);

    auto const excluded = planActorCapture(true, true, false, true, true, true);
    EXPECT_FALSE(excluded.includeActor);
    EXPECT_TRUE(excluded.captureLocal);
    EXPECT_TRUE(excluded.emitLocalSpawn);
    EXPECT_FALSE(excluded.emitActorSpawn);
    EXPECT_FALSE(excluded.stripLocalSpawn);
    EXPECT_FALSE(excluded.stripActorSpawn);
}

TEST(ReplayActorAnimPolicyTest, ObservedEquipmentOnlyFillsMissingOffhandInventory) {
    EXPECT_TRUE(shouldUseObservedEquipmentSlot(true, false));
    EXPECT_FALSE(shouldUseObservedEquipmentSlot(true, true));
    EXPECT_FALSE(shouldUseObservedEquipmentSlot(false, false));
    EXPECT_FALSE(shouldUseObservedEquipmentSlot(false, true));
}

TEST(ReplayActorAnimPolicyTest, HotbarSlotsRangeFromZeroThroughEight) {
    EXPECT_FALSE(isValidHotbarSlot(-1));
    EXPECT_TRUE(isValidHotbarSlot(0));
    EXPECT_TRUE(isValidHotbarSlot(8));
    EXPECT_FALSE(isValidHotbarSlot(9));
}

TEST(ReplayActorAnimPolicyTest, WalkUsesHorizontalDistanceAndDecaysOnceWhenIdle) {
    WalkAnimTracker walk;
    stepWalkAnimation(walk, -0.06f, 0.08f, false, 1);
    EXPECT_NEAR(walk.speedNew, 0.16f, 1e-6f);
    stepWalkAnimation(walk, 2, 0, false, 2);
    EXPECT_NEAR(walk.speedOld, 0.16f, 1e-6f);
    EXPECT_NEAR(walk.speedNew, 0.496f, 1e-6f);
    EXPECT_NEAR(walk.pos, 0.656f, 1e-6f);
    EXPECT_EQ(decayIdleWalkAnimation(walk, 2), WalkIdleResult::Skipped);
    stepWalkAnimation(walk, 2, 0, true, 3);
    EXPECT_NEAR(walk.speedNew, 0.2976f, 1e-6f);
    walk.speedNew = 1e-4f;
    EXPECT_EQ(decayIdleWalkAnimation(walk, 4), WalkIdleResult::Advanced);
    EXPECT_EQ(decayIdleWalkAnimation(walk, 5), WalkIdleResult::Settled);
    EXPECT_FLOAT_EQ(walk.speedOld, 0.0f);
    EXPECT_FLOAT_EQ(walk.speedNew, 0.0f);
    stepWalkAnimation(walk, 1, 0, false, 6);
    walk.reset();
    EXPECT_FLOAT_EQ(walk.speedNew, 0.0f);
    EXPECT_FLOAT_EQ(walk.pos, 0.0f);
    EXPECT_EQ(walk.lastTick, -1);
}

TEST(ReplayActorAnimPolicyTest, GlideSeekPreservesLongerFlightsAndStopAlwaysClears) {
    EXPECT_EQ(stepFallFlyTicks(0, true, false), 1);
    EXPECT_EQ(stepFallFlyTicks(2, true, true), 10);
    EXPECT_EQ(stepFallFlyTicks(14, true, true), 14);
    EXPECT_EQ(stepFallFlyTicks(14, false, true), 0);
}

TEST(ReplayActorAnimPolicyTest, ItemUseTicksOnlyRecordedPlayersAndRefreshesAfterEachTick) {
    ItemUseTickTracker tracker;
    int                item{};
    tracker.beginTick(false);
    EXPECT_EQ(tracker.step(1, false, &item, 8, true), 8);
    EXPECT_EQ(tracker.holdBaseline(1, true, &item, 3), 3);
    EXPECT_EQ(tracker.step(2, true, &item, 2, true), 1);
    EXPECT_EQ(tracker.step(3, true, &item, 1, true), 1);
    EXPECT_EQ(tracker.step(4, true, &item, 0, true), 0);
    EXPECT_EQ(tracker.step(5, true, &item, 8, false), 8);
    EXPECT_EQ(tracker.holdBaseline(5, true, &item, 6), 8);
    tracker.beginTick(false);
    EXPECT_EQ(tracker.holdBaseline(5, true, &item, 5), 5);
    tracker.beginTick(true);
    EXPECT_EQ(tracker.step(5, true, &item, 5, true), 4);
    EXPECT_EQ(tracker.holdBaseline(5, true, &item, 2), 2);
}

TEST(ReplayActorAnimPolicyTest, ItemHoldMatchesPlayerAndItemAndReseedsOnRestart) {
    ItemUseTickTracker tracker;
    int                first{}, second{};
    tracker.beginTick(false);
    EXPECT_EQ(tracker.step(7, true, &first, 9, true), 8);
    EXPECT_EQ(tracker.holdBaseline(7, false, &first, 3), 3);
    EXPECT_EQ(tracker.holdBaseline(8, true, &first, 3), 3);
    EXPECT_EQ(tracker.holdBaseline(7, true, &first, 3), 8);
    EXPECT_EQ(tracker.holdBaseline(7, true, &second, 4), 4);
    EXPECT_EQ(tracker.holdBaseline(7, true, &second, 10), 10);
    EXPECT_EQ(tracker.holdBaseline(7, true, &second, 9), 10);
    tracker.endUse(7);
    EXPECT_EQ(tracker.holdBaseline(7, true, &second, 2), 2);
}

} // namespace
} // namespace playback::core::replay
