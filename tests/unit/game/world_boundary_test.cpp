#include "playback/game/World.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

const SubChunkPayload chunk{
    1,
    -2,
    3,
    4,
    {10, 20},
    {30, 40}
};

TEST(WorldBoundaryTest, ReadyWorldAcceptsChunkActorAndDimensionOperations) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    ASSERT_TRUE(isOk(world::launchReplayWorld(ctx, {"test", "level", 1, false})));
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    EXPECT_TRUE(isOk(world::injectSubChunk(ctx, guard, chunk)));
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 1u);
    EXPECT_TRUE(isOk(world::notifySubChunkRequestManager(ctx, guard, -2, 3, 4)));
    EXPECT_TRUE(isOk(world::markChunkDirty(ctx, guard, -2, 3)));
    LiveWorldSnapshot snapshot;
    snapshot.startGameBytes = {1, 2};
    snapshot.subChunks.push_back(chunk);
    fake::setLiveWorldSnapshot(ctx, snapshot);
    LiveActorSnapshot actor;
    actor.runtimeId   = 123;
    actor.displayName = "observer";
    fake::setLiveActors(ctx, {actor});
    const auto live = std::get<LiveWorldSnapshot>(world::captureLiveWorldSnapshot(ctx, guard));
    EXPECT_TRUE(live.guard == guard);
    EXPECT_EQ(live.startGameBytes, snapshot.startGameBytes);
    ASSERT_EQ(live.subChunks.size(), 1u);
    EXPECT_EQ(live.subChunks.front().serializedBytes, chunk.serializedBytes);
    const auto actors = std::get<0>(world::enumerateLiveActors(ctx, guard));
    ASSERT_EQ(actors.size(), 1u);
    EXPECT_EQ(actors.front().displayName, actor.displayName);
    EXPECT_EQ(actors.front().runtimeId, actor.runtimeId);
    EXPECT_TRUE(isOk(world::resetEntityInterpolation(ctx, guard, actor.runtimeId)));
    EXPECT_TRUE(isOk(world::changeDimension(ctx, guard, {2, {}})));
    const auto next = fake::advanceWorldGuard(ctx, 2);
    EXPECT_TRUE(isOk(world::leaveReplayWorld(ctx, next)));
    EXPECT_FALSE(client::sessionState(ctx).guard == next);
}

void expectWorldAccessDenied(Context& ctx, WorldGuard guard, ErrorCode reason) {
    EXPECT_EQ(std::get<Error>(world::changeDimension(ctx, guard, {2, {}})).code, reason);
    EXPECT_EQ(std::get<Error>(world::injectSubChunk(ctx, guard, chunk)).code, reason);
    EXPECT_EQ(std::get<Error>(world::notifySubChunkRequestManager(ctx, guard, -2, 3, 4)).code, reason);
    EXPECT_EQ(std::get<Error>(world::markChunkDirty(ctx, guard, -2, 3)).code, reason);
    EXPECT_EQ(std::get<Error>(world::captureLiveWorldSnapshot(ctx, guard)).code, reason);
    EXPECT_EQ(std::get<Error>(world::enumerateLiveActors(ctx, guard)).code, reason);
    EXPECT_EQ(std::get<Error>(world::resetEntityInterpolation(ctx, guard, 123)).code, reason);
    EXPECT_EQ(std::get<Error>(world::requestBlockPick(ctx, guard, {}, {1, 0, 0})).code, reason);
    EXPECT_EQ(std::get<Error>(world::writePersistentChunk(ctx, guard, chunk)).code, reason);
    EXPECT_EQ(std::get<Error>(world::readPersistentChunk(ctx, guard, -2, 3, 4)).code, reason);
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 0u);
    EXPECT_TRUE(system::isSettled(ctx));
}

TEST(WorldBoundaryTest, ExpiredGuardCannotAccessOrLeaveCurrentWorld) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setPersistentCodecReady(ctx, true);
    const auto stale   = fake::advanceWorldGuard(ctx, 1);
    const auto current = fake::advanceWorldGuard(ctx, 1);
    expectWorldAccessDenied(ctx, stale, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::leaveReplayWorld(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_TRUE(client::sessionState(ctx).guard == current);
}

TEST(WorldBoundaryTest, MissingCapabilitiesPreventLaunchAndWorldAccess) {
    fake::ScopedFakeContext ctx;
    fake::setPersistentCodecReady(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    EXPECT_EQ(std::get<Error>(world::launchReplayWorld(ctx, {"test", "level"})).code, ErrorCode::Unavailable);
    expectWorldAccessDenied(ctx, guard, ErrorCode::Unavailable);
}

TEST(WorldBoundaryTest, PendingPickSettlesBeforeItsSingleConsumption) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard  = fake::advanceWorldGuard(ctx, 0);
    const auto ticket = std::get<Ticket>(world::requestBlockPick(ctx, guard, {}, {0, 10, 0}));
    EXPECT_FALSE(system::isSettled(ctx));
    EXPECT_EQ(std::get<Error>(world::pollBlockPickResult(ctx, ticket)).code, ErrorCode::Busy);
    fake::setNextBlockPickResult(
        ctx,
        {
            true,
            0,
            7,
            0,
            1,
            {0, 7, 0}
    }
    );
    EXPECT_TRUE(system::isSettled(ctx));
    const auto hit = std::get<BlockPickResult>(world::pollBlockPickResult(ctx, ticket));
    EXPECT_TRUE(hit.hit);
    EXPECT_EQ(hit.y, 7);
    EXPECT_EQ(hit.face, 1);
    EXPECT_EQ(std::get<Error>(world::pollBlockPickResult(ctx, ticket)).code, ErrorCode::InvalidArgument);
}

TEST(WorldBoundaryTest, PickEvictionAndDrainLeaveDistinctTerminalResults) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setMaxPendingPicks(ctx, 1);
    const auto guard   = fake::advanceWorldGuard(ctx, 0);
    auto       request = [&] { return std::get<Ticket>(world::requestBlockPick(ctx, guard, {}, {1, 0, 0})); };
    const auto first   = request();
    const auto second  = request();
    EXPECT_EQ(std::get<Error>(world::pollBlockPickResult(ctx, first)).code, ErrorCode::Evicted);
    EXPECT_FALSE(system::isSettled(ctx));
    ASSERT_TRUE(isOk(system::drainTasks(ctx)));
    EXPECT_TRUE(system::isSettled(ctx));
    EXPECT_EQ(std::get<Error>(world::pollBlockPickResult(ctx, second)).code, ErrorCode::Cancelled);
}

TEST(WorldBoundaryTest, CodecReadinessGuardsWritesBeforeStorageChanges) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto guard = fake::advanceWorldGuard(ctx, 1);
    auto       read  = [&] { return world::readPersistentChunk(ctx, guard, -2, 3, 4); };
    fake::setPersistentCodecReady(ctx, false);
    EXPECT_EQ(std::get<Error>(world::writePersistentChunk(ctx, guard, chunk)).code, ErrorCode::Unavailable);
    EXPECT_EQ(std::get<Error>(read()).code, ErrorCode::Unavailable);
    fake::setPersistentCodecReady(ctx, true);
    EXPECT_EQ(std::get<Error>(read()).code, ErrorCode::Unavailable);
    ASSERT_TRUE(isOk(world::writePersistentChunk(ctx, guard, chunk)));
    const auto stored = std::get<SubChunkPayload>(read());
    EXPECT_EQ(stored.dimensionId, chunk.dimensionId);
    EXPECT_EQ(stored.chunkX, chunk.chunkX);
    EXPECT_EQ(stored.chunkZ, chunk.chunkZ);
    EXPECT_EQ(stored.subChunkY, chunk.subChunkY);
    EXPECT_EQ(stored.serializedBytes, chunk.serializedBytes);
    EXPECT_EQ(stored.heightMapBytes, chunk.heightMapBytes);
}

} // namespace
} // namespace playback::game
