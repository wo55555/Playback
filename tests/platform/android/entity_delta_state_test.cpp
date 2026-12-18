#include "playback/platform/android/mc/EntityDeltaState.h"

#include "testing/test_framework.h"

#include <limits>
#include <string>

namespace playback::platform::android::mc {
namespace {

game::LiveActorSnapshot actor(int64_t id, uint64_t runtime, int32_t dimension = 0) {
    game::LiveActorSnapshot a;
    a.uniqueId    = id;
    a.runtimeId   = runtime;
    a.dimensionId = dimension;
    a.position    = {1, 2, 3};
    return a;
}

TEST(EntityDeltaStateTest, FirstTickIncludesExistingActorsAndAccumulatesSmallSteps) {
    EntityDeltaTracker tracker;
    auto               a     = actor(42, 7);
    auto               first = tracker.collectDelta({a}, 0, nullptr, {});
    ASSERT_EQ(first.entityMoves.size(), 1u);
    EXPECT_EQ(first.entityMoves.front().actorUniqueId, 42);
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
    a.position.x += 0.00006f;
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
    a.position.x += 0.00006f;
    EXPECT_EQ(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.size(), 1u);
    a.yaw = 30;
    EXPECT_EQ(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.size(), 1u);
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
}

TEST(EntityDeltaStateTest, FiltersBothIdsDimensionAndNonFiniteTransforms) {
    auto invalid  = actor(5, 6);
    invalid.pitch = std::numeric_limits<float>::infinity();
    auto result   = filterAndNormalizeActors(
        {actor(0, 1),
           actor(-1, 2),
           actor(1, 0),
           actor(2, UINT64_MAX),
           actor(3, 3, 1),
           invalid,
           actor(4, 5),
           actor(4, 6),
           actor(5, 5),
           actor(5, 6)},
        0,
        {}
    );
    ASSERT_EQ(result.size(), 2u);
    EXPECT_EQ(result[0].uniqueId, 4);
    EXPECT_EQ(result[1].runtimeId, 6u);
}

TEST(EntityDeltaStateTest, LocalIdentityRemapsAsAPairAndUsesPinnedPose) {
    game::LocalPlayerRemapData spec;
    spec.sourceUniqueId  = 42;
    spec.sourceRuntimeId = 7;
    spec.targetUniqueId  = 500;
    spec.targetRuntimeId = 600;
    auto actors =
        filterAndNormalizeActors({actor(500, 8), actor(50, 600), actor(42, 7), actor(500, 600), actor(8, 9)}, 0, spec);
    ASSERT_EQ(actors.size(), 2u);
    EXPECT_EQ(actors[0].uniqueId, 500);
    EXPECT_EQ(actors[0].runtimeId, 600u);
    EntityDeltaTracker    tracker;
    game::ActorPoseSample pose;
    pose.valid = pose.hasPosition = pose.hasRotation = true;
    pose.x                                           = 17;
    pose.yaw                                         = 22;
    auto tick                                        = tracker.collectDelta(actors, 0, &pose, spec);
    ASSERT_EQ(tick.entityMoves.size(), 2u);
    EXPECT_TRUE(tick.entityMoves[0].isPlayer);
    EXPECT_EQ(tick.entityMoves[0].actorUniqueId, 500);
    EXPECT_EQ(tick.entityMoves[0].x, 17.0f);
    EXPECT_EQ(tick.entityMoves[0].yaw, 22.0f);
    EXPECT_EQ(tick.entityMoves[1].x, 1.0f);
    tracker.observePacket(14, encodeRemoveActorPacket(42).payload, 0, spec);
    EXPECT_TRUE(tracker.collectDelta({actors[1]}, 0, nullptr, spec).packets.empty());
}

TEST(EntityDeltaStateTest, RemovalIsZigZagAndOnlyEmittedOnceInItsDimension) {
    EntityDeltaTracker tracker;
    auto               a = actor(-65, 9);
    EXPECT_EQ(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.size(), 1u);
    EXPECT_TRUE(tracker.collectDelta({a}, 1, nullptr, {}).packets.empty());
    auto removed = tracker.collectDelta({}, 0, nullptr, {});
    ASSERT_EQ(removed.packets.size(), 1u);
    EXPECT_EQ(removed.packets[0].packetId, 14);
    EXPECT_EQ(removed.packets[0].payload, std::string("\x81\x01", 2));
    EXPECT_TRUE(tracker.collectDelta({}, 0, nullptr, {}).packets.empty());
}

TEST(EntityDeltaStateTest, StagedSpawnAndEquipmentRemainPrivateUntilPromotion) {
    EntityDeltaTracker tracker;
    tracker.observePacket(13, "\x54\x07", 0, {}, 1);
    tracker.observePacket(31, std::string_view("\x07\0\0\0\0", 5), 0, {}, 1);
    EXPECT_TRUE(tracker.collectDelta({}, 0, nullptr, {}).packets.empty());
    EXPECT_TRUE(tracker.drainPersistentUpdates().persistentItemUpdates.empty());
    tracker.discardStaged(2);
    tracker.promoteStaged(1);
    auto drained = tracker.drainPersistentUpdates();
    ASSERT_EQ(drained.persistentItemUpdates.size(), 1u);
    EXPECT_EQ(drained.persistentItemUpdates[0].actorUniqueId, 42);
    EXPECT_TRUE(tracker.drainPersistentUpdates().persistentItemUpdates.empty());
    auto tick = tracker.collectDelta({}, 1, nullptr, {});
    ASSERT_EQ(tick.packets.size(), 1u);
    EXPECT_EQ(tick.packets[0].payload, encodeRemoveActorPacket(42).payload);
}

TEST(EntityDeltaStateTest, AbortedAndClearedObservationsCannotLeakIntoReload) {
    EntityDeltaTracker tracker;
    tracker.observePacket(15, "\x54\x07", 0, {}, 1);
    tracker.discardStaged(1);
    tracker.promoteStaged(1);
    EXPECT_TRUE(tracker.collectDelta({}, 1, nullptr, {}).packets.empty());
    tracker.observePacket(13, "\x54\x07", 1, {});
    tracker.observePacket(13, "\x56\x08", 1, {}, 2);
    tracker.clear();
    tracker.promoteStaged(2);
    EXPECT_TRUE(tracker.collectDelta({}, 2, nullptr, {}).packets.empty());
    EXPECT_TRUE(tracker.collectDelta({}, 1, nullptr, {}).packets.empty());
    EXPECT_EQ(tracker.collectDelta({actor(42, 7)}, 0, nullptr, {}).entityMoves.size(), 1u);
}

TEST(EntityDeltaStateTest, ConfirmationDropsOldBaselineAndMismatchedStage) {
    EntityDeltaTracker tracker;
    tracker.observePacket(13, "\x54\x07", 0, {});
    tracker.observePacket(13, "\x56\x08", 0, {}, 1);
    tracker.promoteStaged(2);
    EXPECT_TRUE(tracker.collectDelta({}, 0, nullptr, {}).packets.empty());
    tracker.promoteStaged(1);
    EXPECT_TRUE(tracker.collectDelta({}, 1, nullptr, {}).packets.empty());
}

TEST(EntityDeltaStateTest, PartialMovePreservesUnselectedAxesAndRejectsTruncation) {
    EntityDeltaTracker tracker;
    auto               a = actor(42, 7);
    EXPECT_EQ(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.size(), 1u);
    tracker.observePacket(111, std::string_view("\x07\x01\0\0\0\0\x40", 7), 0, {});
    a.position.x = 2;
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
    tracker.observePacket(111, std::string_view("\x07\x03\0\0\0\0\0", 7), 0, {});
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
}

TEST(EntityDeltaStateTest, AbsoluteMoveUsesLittleEndianFloatsAndFlooredAngles) {
    EXPECT_EQ(quantizeAngleByte(-0.1f), 255);
    EXPECT_EQ(quantizeAngleByte(1.4f), 0);
    EXPECT_EQ(quantizeAngleByte(360.0f), 0);
    EXPECT_EQ(quantizeAngleByte(-90.0f), 192);
    game::EntityMoveSampleData sample{42, 1, 2, 3, -90, 90, 45, 90, true, false};
    auto                       packet = encodeMoveActorAbsolutePacket(sample, 300);
    EXPECT_EQ(packet.packetId, 18);
    EXPECT_EQ(packet.payload, std::string("\xac\x02\x01\0\0\x80\x3f\0\0\0\x40\0\0\x40\x40\xc0\x40\x20", 18));
    EntityDeltaTracker tracker;
    tracker.observePacket(13, "\x54\xac\x02", 0, {});
    tracker.observePacket(18, packet.payload, 0, {});
    auto a    = actor(42, 300);
    a.pitch   = -90;
    a.yaw     = 90;
    a.headYaw = 45;
    EXPECT_TRUE(tracker.collectDelta({a}, 0, nullptr, {}).entityMoves.empty());
}

TEST(EntityDeltaStateTest, InvalidMovesAndTruncatedPacketsAreIgnored) {
    EXPECT_TRUE(encodeMoveActorAbsolutePacket({}, 3).payload.empty());
    game::EntityMoveSampleData sample{42};
    EXPECT_TRUE(encodeMoveActorAbsolutePacket(sample, 0).payload.empty());
    sample.x = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(isValidMoveSample(sample));
    EXPECT_TRUE(encodeMoveActorAbsolutePacket(sample, 3).payload.empty());
    EntityDeltaTracker tracker;
    tracker.observePacket(13, "\x80", 0, {});
    tracker.observePacket(18, "\x03\x01", 0, {});
    tracker.observePacket(14, std::string(10, '\xff'), 0, {});
    EXPECT_TRUE(tracker.collectDelta({}, 0, nullptr, {}).packets.empty());
}

} // namespace
} // namespace playback::platform::android::mc
