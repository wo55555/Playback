#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <chrono>
#include <string>
#include <string_view>

#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::testing::fakes::FakeGameRuntime;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::ScopedFakePlatformHost;

// ReplaySession::DIMENSION_TRANSITION_SETTLE_UPDATES. Completion needs this many matching polls.
constexpr int kSettleUpdates = 2;

std::string encodeChangeDimension(int32_t dimensionId) {
    format::ByteBuffer buf;
    buf.writeVarInt(dimensionId);
    return std::move(buf.mBuffer);
}

format::PlaybackSnapshotContext snapshotInDimension(int32_t dimensionId) {
    format::PlaybackSnapshotContext ctx;
    ctx.dimensionId = dimensionId;
    ctx.x           = 1.0f;
    ctx.y           = 64.0f;
    ctx.z           = 1.0f;
    return ctx;
}

struct JoinedBackend {
    FakePlatformHost         host;
    ScopedFakePlatformHost   scopedHost;
    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend;

    JoinedBackend() : host(), scopedHost(host), runtime(), backend(runtime) {
        host.gameVersion         = "1.26.60";
        runtime.caps.worldLaunch = true;
        runtime.inWorld          = true;
        runtime.localDimensionId = 0;
        ReplayWorldSpec spec;
        spec.levelName = "dimension";
        std::string err;
        EXPECT_TRUE(backend.enterReplayWorld(spec, &err));
    }

    void poll() { backend.tickWorldLifecycle(0.05f); }
};

TEST(GameRuntimeReplayBackendDimensionTest, NoPendingByDefault) {
    JoinedBackend harness;
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 0u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    EXPECT_TRUE(harness.backend.capabilities().supportsDimensionChange);
}

TEST(GameRuntimeReplayBackendDimensionTest, DimensionChangeMarksPending) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);

    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 1);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 1u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    // beginDimensionChange records the target and injects nothing of its own.
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplayBackendDimensionTest, ChangeDimensionPacketMarksPendingWithoutInject) {
    JoinedBackend harness;
    harness.backend.applyGamePacket(protocol::PacketIds::ChangeDimension, encodeChangeDimension(2));

    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 2);
    // The streamer refuses ChangeDimension, so the runtime is not teleported by an injected copy.
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplayBackendDimensionTest, StaysPendingWhileScreenVisibleOrIdDiffers) {
    JoinedBackend harness;
    harness.runtime.localDimensionId                 = 0;
    harness.runtime.dimensionTransitionScreenVisible = true;
    harness.backend.beginDimensionChange(1);

    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);

    harness.runtime.dimensionTransitionScreenVisible = false;
    harness.runtime.localDimensionId                 = 0;
    harness.poll();
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);

    harness.runtime.localDimensionId                 = 1;
    harness.runtime.dimensionTransitionScreenVisible = true;
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
}

TEST(GameRuntimeReplayBackendDimensionTest, CompletesAfterSettleCountWhenIdMatchesAndScreenHidden) {
    JoinedBackend harness;
    harness.runtime.localDimensionId                 = 1;
    harness.runtime.dimensionTransitionScreenVisible = false;
    harness.backend.beginDimensionChange(1);

    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);

    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    EXPECT_EQ(harness.backend.dimensionTracker().completedGeneration(), 1u);
    EXPECT_FALSE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_GE(kSettleUpdates, 2);
}

TEST(GameRuntimeReplayBackendDimensionTest, UnknownDimensionDoesNotComplete) {
    JoinedBackend harness;
    harness.runtime.localDimensionId = -1;
    harness.backend.beginDimensionChange(1);

    for (int i = 0; i < kSettleUpdates + 2; ++i) {
        harness.poll();
    }
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);

    // A recorded -1 is not a destination, so it neither starts nor completes a transition.
    auto const generation = harness.backend.dimensionTracker().generation();
    harness.backend.beginDimensionChange(-1);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), generation);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 1);
}

TEST(GameRuntimeReplayBackendDimensionTest, UnknownDimensionTimesOutInsteadOfHanging) {
    JoinedBackend harness;
    harness.runtime.localDimensionId = -1;
    auto const started               = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};
    harness.backend.setDimensionPollTime(started);
    harness.backend.beginDimensionChange(1);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);

    // ReplaySession::DIMENSION_TRANSITION_TIMEOUT is 30s. One millisecond past it must drop pending.
    harness.backend.setDimensionPollTime(started + std::chrono::seconds{30} + std::chrono::milliseconds{1});
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_EQ(harness.backend.dimensionTracker().completedGeneration(), 0u);
}

TEST(GameRuntimeReplayBackendDimensionTest, NewChangeWhilePendingRestartsGeneration) {
    JoinedBackend harness;
    harness.runtime.localDimensionId = 0;
    harness.backend.beginDimensionChange(1);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 1u);

    harness.runtime.localDimensionId = 1;
    harness.poll();
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);

    // supersede() burns one generation, then beginTransition allocates the next (1 -> 3).
    harness.backend.beginDimensionChange(2);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 3u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 2);
    auto const request = harness.backend.dimensionTracker().request();
    ASSERT_TRUE(request);
    EXPECT_EQ(request->generation, 3u);
}

TEST(GameRuntimeReplayBackendDimensionTest, SnapshotDimensionChoosesRecordedTarget) {
    JoinedBackend harness;
    harness.runtime.localDimensionId = 0;
    harness.backend.beginSnapshot(0, snapshotInDimension(0));
    // ReplaySessionWorld.cpp:540 compares the snapshot with the live player dimension. The backend starts at
    // -1, so the first snapshot is a change; the matching second snapshot is not.
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    harness.poll();
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);

    harness.backend.beginSnapshot(1, snapshotInDimension(1));
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 1);
}

TEST(GameRuntimeReplayBackendDimensionTest, UnreadableDimensionAcceptsRecordedIdPastTimeout) {
    JoinedBackend harness;
    harness.runtime.dimensionReadsSupported = false;
    harness.runtime.localDimensionId        = -1;

    auto const started = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};
    harness.backend.setDimensionPollTime(started);
    harness.backend.beginDimensionChange(1);

    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_FALSE(harness.backend.dimensionTransitionFailed());

    harness.backend.setDimensionPollTime(started + std::chrono::seconds{31});
    harness.poll();

    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTransitionFailed());
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 0u);

    // The recorded id was accepted, so the same dimension still does not engage the tracker.
    harness.backend.beginDimensionChange(1);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_FALSE(harness.backend.dimensionTransitionFailed());
}

TEST(GameRuntimeReplayBackendDimensionTest, UnsupportedRuntimeNeverPendsAndKeepsCapability) {
    JoinedBackend harness;
    harness.runtime.dimensionReadsSupported = false;
    harness.runtime.localDimensionId        = -1;

    EXPECT_TRUE(harness.backend.capabilities().supportsDimensionChange);

    harness.backend.beginDimensionChange(1);
    harness.backend.applyGamePacket(protocol::PacketIds::ChangeDimension, encodeChangeDimension(2));
    harness.backend.beginSnapshot(0, snapshotInDimension(3));
    harness.poll();

    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 0u);
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplayBackendDimensionTest, TimeoutThenSameDimensionDoesNotRePend) {
    JoinedBackend harness;
    harness.runtime.localDimensionId = -1;
    auto const started               = std::chrono::steady_clock::time_point{std::chrono::seconds{100}};
    harness.backend.setDimensionPollTime(started);
    harness.backend.beginSnapshot(0, snapshotInDimension(1));
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    auto const generation = harness.backend.dimensionTracker().generation();

    harness.backend.setDimensionPollTime(started + std::chrono::seconds{30} + std::chrono::milliseconds{1});
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().completedGeneration(), 0u);

    // The timeout accepted the target, so the next same-dimension snapshot is not a new transition.
    harness.backend.beginSnapshot(1, snapshotInDimension(1));
    harness.backend.beginDimensionChange(1);
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), generation);

    // A different dimension still starts a transition.
    harness.backend.beginSnapshot(2, snapshotInDimension(2));
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 2);
}

TEST(GameRuntimeReplayBackendDimensionTest, SameTargetWhilePendingDoesNotRestart) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);
    auto const generation = harness.backend.dimensionTracker().generation();

    harness.backend.beginDimensionChange(1);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), generation);
}

} // namespace
} // namespace playback::core::replay
