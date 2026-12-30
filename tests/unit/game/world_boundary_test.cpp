#include "playback/game/caps/ActorAccessCap.h"
#include "playback/game/caps/PacketBridgeCap.h"
#include "playback/game/caps/PersistentWorldCap.h"
#include "playback/game/caps/SessionCap.h"
#include "playback/game/caps/TerrainAccessCap.h"
#include "playback/game/caps/WorldTypes.h"

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::game {
namespace {

TEST(WorldBoundaryTest, PersistentLaunchRequiresCodecAndProtectsActiveLevel) {
    fake::ScopedFakeContext  ctx;
    const LaunchWorldRequest request{"ridge", "level", 1, true, "ridge.zip", -5, 64, 12, 9000, -12345678901LL};
    EXPECT_EQ(std::get<Error>(world::launchReplayWorld(ctx, request)).code, ErrorCode::Unavailable);
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setPersistentCodecReady(ctx, false);
    EXPECT_EQ(std::get<Error>(world::launchReplayWorld(ctx, request)).code, ErrorCode::Unavailable);
    fake::setPersistentCodecReady(ctx, true);
    ASSERT_TRUE(isOk(world::launchReplayWorld(ctx, request)));
    const auto saved = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(saved.has_value());
    EXPECT_EQ(saved->seed, request.seed);
    EXPECT_EQ(saved->replayFilePath, request.replayFilePath);
    EXPECT_EQ(saved->initialDimensionId, request.initialDimensionId);
    const auto pending = std::get<LaunchStatus>(world::launchStatus(ctx));
    EXPECT_EQ(pending.progress, NativeProgress::Pending);
    EXPECT_EQ(pending.levelId, request.levelId);
    fake::setLaunchWorldStatus(ctx, {NativeProgress::Ready, request.levelId, {}});
    EXPECT_EQ(std::get<LaunchStatus>(world::launchStatus(ctx)).progress, NativeProgress::Ready);
    const auto guard   = fake::advanceWorldGuard(ctx, 1);
    auto       session = client::sessionState(ctx);
    session.inWorld    = true;
    session.levelId    = request.levelId;
    fake::setSessionState(ctx, session);
    EXPECT_EQ(std::get<Error>(world::deleteReplayWorld(ctx, request.levelId)).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(world::leaveReplayWorld(ctx, guard)));
    EXPECT_TRUE(client::sessionState(ctx).leaveDone);
    EXPECT_EQ(std::get<LaunchStatus>(world::launchStatus(ctx)).progress, NativeProgress::Idle);
    ASSERT_TRUE(isOk(world::deleteReplayWorld(ctx, request.levelId)));
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{request.levelId});
}

TEST(WorldBoundaryTest, DimensionAckRetryRequiresCurrentGuard) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale = fake::advanceWorldGuard(ctx, 0);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    ASSERT_TRUE(isOk(
        world::changeDimension(
            ctx,
            guard,
            {
                2,
                {4, 72, -3}
    }
        )
    ));
    auto pending = std::get<DimensionStatus>(world::dimensionStatus(ctx));
    EXPECT_EQ(pending.progress, NativeProgress::Pending);
    EXPECT_EQ(pending.sessionId, guard.sessionId);
    EXPECT_EQ(pending.targetDimensionId, 2);
    pending.waitingForAck = true;
    fake::setDimensionChangeStatus(ctx, pending);
    EXPECT_EQ(std::get<Error>(world::retryDimensionChangeAck(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_TRUE(std::get<DimensionStatus>(world::dimensionStatus(ctx)).waitingForAck);
    ASSERT_TRUE(isOk(world::retryDimensionChangeAck(ctx, guard)));
    EXPECT_FALSE(std::get<DimensionStatus>(world::dimensionStatus(ctx)).waitingForAck);
    EXPECT_FALSE(client::sessionState(ctx).waitingForDimensionAck);
    EXPECT_EQ(std::get<Error>(world::leaveReplayWorld(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(client::sessionState(ctx).guard, guard);
}

TEST(WorldBoundaryTest, StaleReadsDoNotConsumeInjectedRecordingFailure) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            stale = fake::advanceWorldGuard(ctx, 1);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    inputs.itemRegistry    = "registry";
    inputs.protocolVersion = 1234;
    fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(system::protocolVersion(ctx), inputs.protocolVersion);
    fake::failNextRecordingCall(ctx, "serializeItemRegistry", ErrorCode::Busy, "worker busy");
    EXPECT_EQ(std::get<Error>(world::serializeItemRegistry(ctx, stale)).code, ErrorCode::StaleSession);
    const auto failure = std::get<Error>(world::serializeItemRegistry(ctx, guard));
    EXPECT_EQ(failure.code, ErrorCode::Busy);
    EXPECT_EQ(failure.primitive, "serializeItemRegistry");
    EXPECT_EQ(failure.reason, "worker busy");
    EXPECT_EQ(failure.version, system::gameVersion(ctx));
    EXPECT_EQ(std::get<std::string>(world::serializeItemRegistry(ctx, guard)), inputs.itemRegistry);
}

TEST(WorldBoundaryTest, ColumnSerializationRequiresReadinessAndHonorsPersistentSelection) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    const ColumnKey       key{-2, 3};
    fake::RecordingInputs inputs;
    inputs.columns[key].data.persistentChunk = "chunk";
    inputs.columns[{8, 8}].state.loaded      = true;
    fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(std::get<0>(world::enumerateLoadedColumns(ctx, guard, key, 1)), std::vector<ColumnKey>{key});
    EXPECT_TRUE(std::get<ColumnState>(world::readColumnState(ctx, guard, key)).ready());
    auto read = [&](bool persistent) { return world::serializeColumn(ctx, guard, key, persistent); };
    fake::setPersistentCodecReady(ctx, false);
    EXPECT_TRUE(std::get<SerializedColumn>(read(true)).persistentChunk.empty());
    fake::setPersistentCodecReady(ctx, true);
    EXPECT_TRUE(std::get<SerializedColumn>(read(false)).persistentChunk.empty());
    EXPECT_EQ(std::get<SerializedColumn>(read(true)).persistentChunk, "chunk");
    inputs.columns[key].state.empty = true;
    fake::setRecordingInputs(ctx, inputs);
    EXPECT_EQ(std::get<Error>(read(true)).code, ErrorCode::Unavailable);
}

TEST(WorldBoundaryTest, ChunkWritesAndLeasesAreGuardedAndTracked) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto      stale = fake::advanceWorldGuard(ctx, 1);
    const auto      guard = fake::advanceWorldGuard(ctx, 1);
    const ColumnKey key{-2, 3};
    EXPECT_EQ(std::get<Error>(world::applySubChunk(ctx, stale, "bad")).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::retainColumn(ctx, stale, key)).code, ErrorCode::StaleSession);
    const auto lease = std::get<ColumnLease>(world::retainColumn(ctx, guard, key));
    EXPECT_EQ(lease.guard, guard);
    EXPECT_EQ(lease.key, key);
    ASSERT_TRUE(isOk(world::applyLevelChunk(ctx, guard, "level")));
    ASSERT_TRUE(isOk(world::applySubChunk(ctx, guard, "sub")));
    ASSERT_TRUE(isOk(world::notifySubChunkLoaded(ctx, guard, key, -4)));
    ASSERT_TRUE(isOk(world::markChunkDirty(ctx, guard, key)));
    const auto actions = fake::actions(ctx);
    EXPECT_EQ(actions.levelChunks, std::vector<std::string>{"level"});
    EXPECT_EQ(actions.subChunks, std::vector<std::string>{"sub"});
    ASSERT_EQ(actions.loaded.size(), 1u);
    EXPECT_EQ(actions.loaded.front().first, key);
    EXPECT_EQ(actions.loaded.front().second, -4);
    EXPECT_EQ(actions.dirty, std::vector<ColumnKey>{key});
    EXPECT_EQ(fake::replayState(ctx).leases.size(), 1u);
    ASSERT_TRUE(isOk(world::releaseColumn(ctx, lease)));
    EXPECT_TRUE(isOk(world::releaseColumn(ctx, lease)));
    EXPECT_TRUE(fake::replayState(ctx).leases.empty());
}

TEST(WorldBoundaryTest, BlockPickConsumesOnlyTheNextCurrentWorldHit) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale = fake::advanceWorldGuard(ctx, 0);
    const auto guard = fake::advanceWorldGuard(ctx, 0);
    fake::setNextBlockPickResult(
        ctx,
        {
            true,
            1,
            2,
            3,
            4,
            {1, 2, 3}
    }
    );
    auto pick = [&](WorldGuard g) { return world::pickBlock(ctx, g, {}, {0, 10, 0}); };
    EXPECT_EQ(std::get<Error>(pick(stale)).code, ErrorCode::StaleSession);
    const auto hit = std::get<BlockPickResult>(pick(guard));
    EXPECT_TRUE(hit.hit);
    EXPECT_EQ(hit.face, 4);
    EXPECT_FALSE(std::get<BlockPickResult>(pick(guard)).hit);
    EXPECT_EQ(fake::actions(ctx).picks.size(), 2u);
}

TEST(WorldBoundaryTest, PacketReplayTracesOnlyAcceptedOwnedBytes) {
    fake::ScopedFakeContext ctx;
    const auto              stale = fake::advanceWorldGuard(ctx, 1);
    const auto              guard = fake::advanceWorldGuard(ctx, 1);
    std::string             bytes("A\0B", 3);
    auto                    send = [&](WorldGuard target) { return world::applyPacket(ctx, target, 37, bytes); };
    EXPECT_EQ(std::get<Error>(send(guard)).code, ErrorCode::Unavailable);
    fake::setAllCapabilitiesAvailable(ctx, true);
    EXPECT_EQ(std::get<Error>(send(stale)).code, ErrorCode::StaleSession);
    ASSERT_TRUE(isOk(send(guard)));
    bytes.clear();
    const auto sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().guard, guard);
    EXPECT_EQ(sent.front().packetId, 37u);
    EXPECT_EQ(sent.front().payload, std::string("A\0B", 3));
}

TEST(WorldBoundaryTest, ActorBatchSelectsDetailByIdentityAndCapturesExcludedLocalSeparately) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    inputs.localActor = ActorState{
        .uniqueId = 11, .runtimeId = 81, .dimensionId = 1, .spawnPacket = Packet{1, "local"}
    };
    inputs.actors = {
        {.uniqueId = 12, .runtimeId = 82, .dimensionId = 1, .spawnPacket = Packet{2, "known"}},
        {.uniqueId = 12, .runtimeId = 83, .dimensionId = 1, .spawnPacket = Packet{2, "same unique"}},
        {.uniqueId = 13, .runtimeId = 82, .dimensionId = 1, .spawnPacket = Packet{2, "same runtime"}},
        {.uniqueId = 13, .runtimeId = 83, .dimensionId = 1, .spawnPacket = Packet{2, "new"}},
        {.uniqueId = 14, .runtimeId = 84, .dimensionId = 2},
    };
    fake::setRecordingInputs(ctx, inputs);
    ActorKey const known[] = {{12, 82}};
    auto result = world::captureActorStates(
        ctx, guard, {.knownActors = known, .excludeActor = {11, 81}, .includeLocalActor = true}
    );
    ASSERT_TRUE(isOk(result));
    auto const& batch = std::get<0>(result);
    ASSERT_EQ(batch.actors.size(), 2u);
    EXPECT_EQ(batch.actors[0].runtimeId, 82u);
    EXPECT_FALSE(batch.actors[0].spawnPacket.has_value());
    EXPECT_EQ(batch.actors[1].uniqueId, 13);
    EXPECT_EQ(batch.actors[1].runtimeId, 83u);
    EXPECT_EQ(batch.actors[1].spawnPacket, inputs.actors[3].spawnPacket);
    ASSERT_TRUE(batch.localActor.has_value());
    EXPECT_EQ(batch.localActor->uniqueId, 11);
    EXPECT_FALSE(batch.localActor->spawnPacket.has_value());

    auto both = world::captureActorStates(
        ctx,
        guard,
        {.includeLocalActor = true, .localDetail = ActorDetail::WithSpawn, .unknownDetail = ActorDetail::Pose}
    );
    ASSERT_TRUE(isOk(both));
    auto const& all = std::get<0>(both);
    ASSERT_EQ(all.actors.size(), 3u);
    EXPECT_EQ(all.actors.front().uniqueId, 11);
    EXPECT_FALSE(all.actors.front().spawnPacket.has_value());
    ASSERT_TRUE(all.localActor.has_value());
    EXPECT_EQ(all.localActor->spawnPacket, inputs.localActor->spawnPacket);

    auto filtered = world::captureActorStates(ctx, guard, {.excludeActor = {12, 81}});
    ASSERT_TRUE(isOk(filtered));
    ASSERT_EQ(std::get<0>(filtered).actors.size(), 1u);
    EXPECT_EQ(std::get<0>(filtered).actors.front().uniqueId, 13);
    EXPECT_EQ(std::get<0>(filtered).actors.front().runtimeId, 82u);
    EXPECT_FALSE(std::get<0>(filtered).localActor.has_value());
}

TEST(WorldBoundaryTest, ActorBatchPreservesInjectedReadFailuresInOrder) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    inputs.actors.push_back({17, 82, 1});
    fake::setRecordingInputs(ctx, inputs);
    char const* const reads[] = {"enumerateActors", "readActorState", "readLocalActor"};
    for (auto name : reads) fake::failNextRecordingCall(ctx, name);
    for (auto name : reads) {
        auto result = world::captureActorStates(ctx, guard, {.includeLocalActor = true});
        ASSERT_FALSE(isOk(result));
        auto const& error = std::get<Error>(result);
        EXPECT_EQ(error.primitive, name);
        EXPECT_EQ(error.reason, "injected failure");
    }
    EXPECT_TRUE(isOk(world::captureActorStates(ctx, guard, {.includeLocalActor = true})));
}

TEST(WorldBoundaryTest, PersistentWritesAndActorMovementRequireCurrentGuard) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            stale = fake::advanceWorldGuard(ctx, 1);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    inputs.actors.push_back({17, 82, 1});
    inputs.actors.push_back({18, 83, 2});
    auto& updates = inputs.updatesByPacket[{7, "update"}];
    updates.blocks.push_back({1, 2, 3, 0, "block"});
    updates.items.push_back({17, 82, core::format::PersistentItemSlotKind::Offhand, true, "item"});
    fake::setRecordingInputs(ctx, inputs);
    const auto decoded = std::get<PersistentUpdates>(world::readPersistentUpdates(ctx, guard, 7, "update"));
    ASSERT_EQ(decoded.items.size(), 1u);
    EXPECT_EQ(decoded.blocks, updates.blocks);
    core::format::EntityMoveSample move{};
    move.actorUniqueId = 17;
    move.headYaw       = 35.f;
    const Result<PersistentBlockApplyOutcome> staleBlockResult =
        world::applyPersistentBlockUpdates(ctx, stale, decoded.blocks);
    EXPECT_EQ(std::get<Error>(staleBlockResult).code, ErrorCode::StaleSession);
    EXPECT_EQ(
        std::get<Error>(world::applyPersistentItemUpdate(ctx, stale, decoded.items.front())).code,
        ErrorCode::StaleSession
    );
    EXPECT_EQ(std::get<Error>(world::applyEntityMoveSample(ctx, stale, move)).code, ErrorCode::StaleSession);
    const Result<PersistentBlockApplyOutcome> blockResult =
        world::applyPersistentBlockUpdates(ctx, guard, decoded.blocks);
    ASSERT_TRUE(isOk(blockResult));
    const auto& blockOutcome = std::get<PersistentBlockApplyOutcome>(blockResult);
    EXPECT_EQ(blockOutcome.applied, decoded.blocks.size());
    EXPECT_EQ(blockOutcome.failed, 0u);
    EXPECT_TRUE(blockOutcome.deferred.empty());
    ASSERT_TRUE(isOk(world::applyPersistentItemUpdate(ctx, guard, decoded.items.front())));
    ASSERT_TRUE(isOk(world::applyEntityMoveSample(ctx, guard, move)));
    EXPECT_EQ(fake::tracePersistentBlocks(ctx), updates.blocks);
    EXPECT_EQ(fake::tracePersistentItems(ctx), updates.items);
    EXPECT_EQ(fake::traceEntityMoves(ctx).size(), 1u);
    const auto keys = std::get<0>(world::enumerateActors(ctx, guard));
    ASSERT_EQ(keys.size(), 1u);
    const auto actor = std::get<0>(world::readActorState(ctx, guard, keys.front(), ActorDetail::Pose));
    ASSERT_TRUE(actor.has_value());
    EXPECT_FLOAT_EQ(actor->headYaw, move.headYaw);
    ASSERT_TRUE(isOk(world::resetEntityInterpolation(ctx, guard, actor->runtimeId)));
    EXPECT_EQ(fake::actions(ctx).interpolationResets, std::vector<std::uint64_t>{82});
}

} // namespace
} // namespace playback::game
