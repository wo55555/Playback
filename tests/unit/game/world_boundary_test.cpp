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

TEST(WorldBoundaryTest, RecordingSessionOwnsRegistryAndSnapshotProgress) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto               guard = fake::advanceWorldGuard(ctx, 1);
    WorldSnapshotStepRequest request;
    request.dimensionId                            = guard.dimensionId;
    request.session.sessionId                      = 17;
    request.session.localPlayerTargetUuid.bytes[0] = 19;
    ASSERT_TRUE(isOk(world::beginRecordingSession(ctx, request.session)));
    EXPECT_EQ(fake::recordingState(ctx).session, request.session);
    EXPECT_EQ(std::get<Error>(world::beginRecordingSession(ctx, request.session)).code, ErrorCode::Busy);
    fake::RecordingInputs inputs;
    inputs.itemRegistry                     = SerializedPacketData{12, "registry", 3};
    inputs.initialSnapshot.emplace().status = WorldSnapshotStatus::Ready;
    inputs.initialSnapshot->levelChunkPackets.push_back({20, "level"});
    inputs.rotationSnapshot.emplace().status = WorldSnapshotStatus::Pending;
    fake::setRecordingInputs(ctx, inputs);
    const auto packet = std::get<0>(world::synthesizeItemRegistryPacket(ctx, guard));
    ASSERT_TRUE(packet.has_value());
    EXPECT_EQ(packet->payload, "registry");
    EXPECT_EQ(packet->serializationMode, 3u);
    request.configurationPackets.push_back(*packet);
    const auto initial = std::get<0>(world::stepInitialWorldSnapshot(ctx, guard, request));
    EXPECT_EQ(initial.status, WorldSnapshotStatus::Ready);
    ASSERT_EQ(initial.levelChunkPackets.size(), 1u);
    EXPECT_EQ(initial.levelChunkPackets.front().payload, "level");
    const auto saved = fake::recordingState(ctx).lastRequest;
    ASSERT_TRUE(saved.has_value());
    ASSERT_EQ(saved->configurationPackets.size(), 1u);
    EXPECT_EQ(saved->configurationPackets.front().payload, packet->payload);
    ASSERT_TRUE(isOk(world::beginRotationWorldSnapshot(ctx, guard, request)));
    const auto pending = std::get<0>(world::stepRotationWorldSnapshot(ctx, guard, request, false));
    EXPECT_EQ(pending.status, WorldSnapshotStatus::Pending);
    EXPECT_EQ(fake::recordingState(ctx).rotationGuard, guard);
    EXPECT_EQ(std::get<Error>(world::notifySnapshotCommitted(ctx, pending)).code, ErrorCode::InvalidArgument);
    ASSERT_TRUE(isOk(world::discardRotationWorldSnapshot(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).rotationGuard.has_value());
    EXPECT_EQ(std::get<Error>(world::stepRotationWorldSnapshot(ctx, guard, request, true)).code, ErrorCode::Rejected);
    ASSERT_TRUE(isOk(world::beginRotationWorldSnapshot(ctx, guard, request)));
    inputs.rotationSnapshot->status = WorldSnapshotStatus::Ready;
    inputs.rotationSnapshot->persistentChunks.push_back("rotated");
    fake::setRecordingInputs(ctx, inputs);
    const auto ready = std::get<0>(world::stepRotationWorldSnapshot(ctx, guard, request, true));
    EXPECT_EQ(ready.status, WorldSnapshotStatus::Ready);
    ASSERT_TRUE(isOk(world::notifySnapshotCommitted(ctx, ready)));
    const auto state = fake::recordingState(ctx);
    ASSERT_TRUE(state.committed.has_value());
    EXPECT_EQ(state.committed->persistentChunks, std::vector<std::string>{"rotated"});
    EXPECT_TRUE(state.finalPass);
    EXPECT_FALSE(state.rotationGuard.has_value());
    EXPECT_TRUE(state.workersActive);
    ASSERT_TRUE(isOk(world::releaseSnapshotWorkers(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).workersActive);
    ASSERT_TRUE(isOk(world::endRecordingSession(ctx, RecordingStopKind::Stopped)));
    EXPECT_FALSE(fake::recordingState(ctx).session.has_value());
    EXPECT_EQ(fake::recordingState(ctx).stopKind, RecordingStopKind::Stopped);
}

TEST(WorldBoundaryTest, SnapshotCacheTracksDirtyColumnsAndWorldChanges) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    WorldSnapshotStepResult ready;
    ready.status = WorldSnapshotStatus::Ready;
    ASSERT_TRUE(isOk(world::notifyWorldSessionChanged(ctx, 42)));
    ASSERT_TRUE(isOk(world::markSnapshotColumnsDirty(ctx, 9, "column")));
    const auto dirty = fake::recordingState(ctx).dirtyPackets;
    ASSERT_EQ(dirty.size(), 1u);
    EXPECT_EQ(dirty.front().packetId, 9u);
    EXPECT_EQ(dirty.front().payload, "column");
    ASSERT_TRUE(isOk(world::notifySnapshotCommitted(ctx, ready)));
    EXPECT_TRUE(fake::recordingState(ctx).dirtyPackets.empty());
    ASSERT_TRUE(isOk(world::notifyWorldSessionChanged(ctx, 42)));
    EXPECT_TRUE(fake::recordingState(ctx).committed.has_value());
    ASSERT_TRUE(isOk(world::notifyWorldSessionChanged(ctx, 43)));
    EXPECT_EQ(fake::recordingState(ctx).worldSessionId, 43u);
    EXPECT_FALSE(fake::recordingState(ctx).committed.has_value());
    ASSERT_TRUE(isOk(world::notifySnapshotCommitted(ctx, ready)));
    ASSERT_TRUE(isOk(world::notifyDimensionChanged(ctx, 1, 2)));
    EXPECT_EQ(fake::recordingState(ctx).dimensionChange, std::make_pair(1, 2));
    EXPECT_FALSE(fake::recordingState(ctx).committed.has_value());
    ASSERT_TRUE(isOk(world::notifySnapshotCommitted(ctx, ready)));
    ASSERT_TRUE(isOk(world::markSnapshotColumnsDirty(ctx, 10, "next")));
    ASSERT_TRUE(isOk(world::invalidateSnapshotCache(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).committed.has_value());
    EXPECT_TRUE(fake::recordingState(ctx).dirtyPackets.empty());
}

TEST(WorldBoundaryTest, TerrainReconstructionPublishesOnlyConfirmedDimensionsOnce) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::RecordingInputs inputs;
    inputs.terrain.disposition = TerrainCaptureDisposition::DeferredForReconstruction;
    inputs.terrain.packets.push_back({8, "rebuilt"});
    inputs.terrain.persistentChunks.push_back("chunk");
    fake::setRecordingInputs(ctx, inputs);
    auto drain   = [&] { return std::get<0>(world::drainReconstructedTerrain(ctx)); };
    auto capture = [&](std::optional<std::int32_t> dimension) {
        return world::handleTerrainCapturePacket(ctx, 7, "source", dimension);
    };
    ASSERT_TRUE(isOk(world::stageTerrainDimensionTransition(ctx, 1)));
    EXPECT_EQ(std::get<Error>(capture(2)).code, ErrorCode::StaleSession);
    const auto deferred = std::get<0>(capture(1));
    EXPECT_EQ(deferred.disposition, TerrainCaptureDisposition::DeferredForReconstruction);
    EXPECT_TRUE(deferred.packets.empty());
    EXPECT_TRUE(deferred.persistentChunks.empty());
    EXPECT_TRUE(drain().packets.empty());
    ASSERT_TRUE(isOk(world::abortTerrainDimensionStaging(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).stagedDimension.has_value());
    EXPECT_EQ(std::get<Error>(world::commitTerrainDimensionTransition(ctx, 1)).code, ErrorCode::StaleSession);
    EXPECT_TRUE(drain().packets.empty());
    ASSERT_TRUE(isOk(world::stageTerrainDimensionTransition(ctx, 2)));
    ASSERT_TRUE(isOk(capture(2)));
    ASSERT_TRUE(isOk(world::commitTerrainDimensionTransition(ctx, 2)));
    const auto rebuilt = drain();
    EXPECT_EQ(rebuilt.disposition, TerrainCaptureDisposition::ReconstructedImmediate);
    ASSERT_EQ(rebuilt.packets.size(), 1u);
    EXPECT_EQ(rebuilt.packets.front().payload, "rebuilt");
    EXPECT_EQ(rebuilt.persistentChunks, inputs.terrain.persistentChunks);
    EXPECT_TRUE(drain().packets.empty());
    ASSERT_TRUE(isOk(capture(std::nullopt)));
    ASSERT_TRUE(isOk(world::clearTerrainCapture(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).terrainPacket.has_value());
    EXPECT_TRUE(drain().persistentChunks.empty());
}

TEST(WorldBoundaryTest, EntityUpdatesPromoteByDimensionAndPreserveLivePoseAndRemap) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto            guard = fake::advanceWorldGuard(ctx, 1);
    fake::RecordingInputs inputs;
    inputs.persistentUpdates.persistentBlockUpdates.push_back({1, 2, 3, 0, "block"});
    inputs.liveDelta.entityMoves.emplace_back().actorUniqueId = 88;
    fake::setRecordingInputs(ctx, inputs);
    LocalPlayerRemapData remap;
    remap.sourceRuntimeId = 17;
    remap.targetRuntimeId = 29;
    auto drain            = [&] { return std::get<0>(world::drainPersistentEntityUpdates(ctx)); };
    for (int id : {2, 3}) {
        ASSERT_TRUE(isOk(world::observePacketForEntityUpdates(ctx, 7, "update", 1, remap, id)));
    }
    const auto observed = fake::recordingState(ctx);
    ASSERT_TRUE(observed.entityPacket.has_value());
    EXPECT_EQ(observed.entityPacket->payload, "update");
    EXPECT_EQ(observed.entityDimension, 1);
    EXPECT_EQ(observed.remapSpec.sourceRuntimeId, remap.sourceRuntimeId);
    EXPECT_TRUE(drain().persistentBlockUpdates.empty());
    ASSERT_TRUE(isOk(world::discardStagedEntityUpdates(ctx, 2)));
    ASSERT_TRUE(isOk(world::promoteStagedEntityUpdates(ctx, 2)));
    EXPECT_TRUE(drain().persistentBlockUpdates.empty());
    ASSERT_TRUE(isOk(world::promoteStagedEntityUpdates(ctx, 3)));
    const auto updates = drain();
    ASSERT_EQ(updates.persistentBlockUpdates.size(), 1u);
    EXPECT_EQ(updates.persistentBlockUpdates.front().blockNbt, "block");
    EXPECT_TRUE(drain().persistentBlockUpdates.empty());
    ActorPoseSample pose;
    pose.valid       = true;
    pose.yaw         = 35.0f;
    const auto delta = std::get<0>(world::collectLiveEntityDelta(ctx, guard, &pose, remap));
    ASSERT_EQ(delta.entityMoves.size(), 1u);
    EXPECT_EQ(delta.entityMoves.front().actorUniqueId, 88);
    const auto live = fake::recordingState(ctx);
    ASSERT_TRUE(live.pinnedPose.has_value());
    EXPECT_FLOAT_EQ(live.pinnedPose->yaw, pose.yaw);
    EXPECT_EQ(live.remapSpec.targetRuntimeId, remap.targetRuntimeId);
    ASSERT_TRUE(isOk(world::clearEntitySamplingCaches(ctx)));
    EXPECT_FALSE(fake::recordingState(ctx).pinnedPose.has_value());
}

TEST(WorldBoundaryTest, PackExportOutlivesCaptureAndCancellationDropsConfiguration) {
    system::PackExportOutput output;
    fake::RecordingInputs    inputs;
    inputs.packEntries = {
        {"pack/data", {4, 0, 6}}
    };
    inputs.packCount = 1;
    {
        fake::ScopedFakeContext ctx;
        fake::setAllCapabilitiesAvailable(ctx, true);
        fake::setRecordingInputs(ctx, inputs);
        const std::vector<std::pair<std::uint16_t, std::vector<std::uint8_t>>> config{
            {9, {1, 2}}
        };
        ASSERT_TRUE(isOk(system::beginRecordingPackCapture(ctx, "stage")));
        ASSERT_TRUE(isOk(system::observeRecordingPackConfigPackets(ctx, config)));
        EXPECT_EQ(fake::recordingState(ctx).configPackets, config);
        output = std::get<0>(system::takeRecordingPackExport(ctx));
        EXPECT_EQ(std::get<Error>(system::takeRecordingPackExport(ctx)).code, ErrorCode::Rejected);
        ASSERT_TRUE(isOk(system::beginRecordingPackCapture(ctx, "retry")));
        ASSERT_TRUE(isOk(system::observeRecordingPackConfigPackets(ctx, config)));
        ASSERT_TRUE(isOk(system::cancelRecordingPackCapture(ctx, true)));
        const auto cancelled = fake::recordingState(ctx);
        EXPECT_FALSE(cancelled.stagingDir.has_value());
        EXPECT_EQ(cancelled.packsAborted, true);
        EXPECT_TRUE(cancelled.configPackets.empty());
        EXPECT_EQ(std::get<Error>(system::takeRecordingPackExport(ctx)).code, ErrorCode::Rejected);
    }
    std::size_t                  packs = 0, entries = 0;
    std::uint64_t                bytes = 0;
    decltype(inputs.packEntries) written;
    output.finalizeStagedPacks("stage");
    output.writeResourcePacks(
        "stage",
        [&](std::string_view name, const std::uint8_t* data, std::size_t size) {
            written.emplace_back(std::string(name), std::vector<std::uint8_t>(data, data + size));
            return true;
        },
        packs,
        entries,
        bytes
    );
    EXPECT_EQ(written, inputs.packEntries);
    EXPECT_EQ(packs, 1u);
    EXPECT_EQ(entries, 1u);
    EXPECT_EQ(bytes, 3u);
}

TEST(WorldBoundaryTest, StaleReadsDoNotConsumeInjectedRecordingFailure) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto               stale = fake::advanceWorldGuard(ctx, 1);
    const auto               guard = fake::advanceWorldGuard(ctx, 1);
    WorldSnapshotStepRequest request;
    request.dimensionId       = 1;
    request.session.sessionId = 14;
    ASSERT_TRUE(isOk(world::beginRecordingSession(ctx, request.session)));
    fake::failNextRecordingCall(ctx, "stepInitialWorldSnapshot", ErrorCode::Busy, "worker busy");
    EXPECT_EQ(std::get<Error>(world::stepInitialWorldSnapshot(ctx, stale, request)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::synthesizeItemRegistryPacket(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::beginRotationWorldSnapshot(ctx, stale, request)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::collectLiveEntityDelta(ctx, stale, nullptr, {})).code, ErrorCode::StaleSession);
    const auto failure = std::get<Error>(world::stepInitialWorldSnapshot(ctx, guard, request));
    EXPECT_EQ(failure.code, ErrorCode::Busy);
    EXPECT_EQ(failure.primitive, "stepInitialWorldSnapshot");
    EXPECT_EQ(failure.reason, "worker busy");
    EXPECT_EQ(failure.version, system::gameVersion(ctx));
    EXPECT_FALSE(fake::recordingState(ctx).workersActive);
    ASSERT_TRUE(isOk(world::stepInitialWorldSnapshot(ctx, guard, request)));
    EXPECT_TRUE(fake::recordingState(ctx).workersActive);
    EXPECT_TRUE(isOk(world::releaseSnapshotWorkers(ctx)));
    EXPECT_TRUE(isOk(world::endRecordingSession(ctx, RecordingStopKind::Aborted)));
}

TEST(WorldBoundaryTest, ReplayLaunchPreservesSettingsAndProtectsActiveLevelFromDeletion) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    fake::setPersistentCodecReady(ctx, true);
    const LaunchWorldRequest
        request{"ridge", "level", 1, true, "ridge.zip", -5, 64, 12, 9000, -12345678901LL, false, 777, true};
    ASSERT_TRUE(isOk(world::launchReplayWorld(ctx, request)));
    const auto saved = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(saved.has_value());
    EXPECT_EQ(saved->worldName, request.worldName);
    EXPECT_EQ(saved->levelId, request.levelId);
    EXPECT_EQ(saved->initialDimensionId, request.initialDimensionId);
    EXPECT_TRUE(saved->usePersistentChunks);
    EXPECT_EQ(saved->replayFilePath, request.replayFilePath);
    EXPECT_EQ(saved->spawnX, request.spawnX);
    EXPECT_EQ(saved->spawnY, request.spawnY);
    EXPECT_EQ(saved->spawnZ, request.spawnZ);
    EXPECT_EQ(saved->worldTime, request.worldTime);
    EXPECT_EQ(saved->seed, request.seed);
    EXPECT_FALSE(saved->voidGenerator);
    EXPECT_EQ(saved->networkVersion, request.networkVersion);
    EXPECT_TRUE(saved->enableServerResourcePacks);
    const auto pending = world::launchWorldStatus(ctx);
    EXPECT_EQ(pending.outcome, world::LaunchWorldOutcome::Pending);
    EXPECT_EQ(pending.levelId, request.levelId);
    fake::setLaunchWorldStatus(ctx, {world::LaunchWorldOutcome::Failed, "load failed", request.levelId});
    EXPECT_EQ(world::launchWorldStatus(ctx).outcome, world::LaunchWorldOutcome::Failed);
    EXPECT_EQ(world::launchWorldStatus(ctx).error, "load failed");
    ASSERT_TRUE(isOk(world::cancelWorldLaunch(ctx)));
    EXPECT_EQ(world::launchWorldStatus(ctx).outcome, world::LaunchWorldOutcome::Idle);
    ASSERT_TRUE(isOk(world::launchReplayWorld(ctx, request)));
    fake::setLaunchWorldStatus(ctx, {world::LaunchWorldOutcome::Ready, {}, request.levelId});
    EXPECT_EQ(world::launchWorldStatus(ctx).outcome, world::LaunchWorldOutcome::Ready);
    const auto guard   = fake::advanceWorldGuard(ctx, 1);
    auto       session = client::sessionState(ctx);
    session.levelId    = request.levelId;
    session.inWorld    = true;
    fake::setSessionState(ctx, session);
    EXPECT_EQ(std::get<Error>(world::deleteReplayWorld(ctx, request.levelId)).code, ErrorCode::Busy);
    ASSERT_TRUE(isOk(world::leaveReplayWorld(ctx, guard)));
    EXPECT_TRUE(client::sessionState(ctx).leaveDone);
    ASSERT_TRUE(isOk(world::deleteReplayWorld(ctx, request.levelId)));
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, std::vector<std::string>{request.levelId});
}

TEST(WorldBoundaryTest, DimensionAckRetryRequiresCurrentGuardAndCancellationKeepsGeneration) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto                   stale = fake::advanceWorldGuard(ctx, 0);
    const auto                   guard = fake::advanceWorldGuard(ctx, 0);
    const DimensionChangeRequest request{
        2,
        {4, 72, -3}
    };
    ASSERT_TRUE(isOk(world::changeDimension(ctx, guard, request)));
    const auto saved = fake::replayState(ctx).dimensionRequest;
    ASSERT_TRUE(saved.has_value());
    EXPECT_FLOAT_EQ(saved->spawnPos.z, request.spawnPos.z);
    auto pending = world::dimensionChangeStatus(ctx);
    EXPECT_TRUE(pending.pending);
    EXPECT_FALSE(pending.completed);
    EXPECT_EQ(pending.targetDimensionId, request.targetDimensionId);
    pending.waitingForAck = true;
    fake::setDimensionChangeStatus(ctx, pending);
    EXPECT_EQ(std::get<Error>(world::retryDimensionChangeAck(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_TRUE(world::dimensionChangeStatus(ctx).waitingForAck);
    EXPECT_TRUE(client::sessionState(ctx).waitingForDimensionAck);
    ASSERT_TRUE(isOk(world::retryDimensionChangeAck(ctx, guard)));
    EXPECT_FALSE(world::dimensionChangeStatus(ctx).waitingForAck);
    EXPECT_FALSE(client::sessionState(ctx).waitingForDimensionAck);
    fake::setDimensionChangeStatus(ctx, pending);
    ASSERT_TRUE(isOk(world::cancelDimensionChange(ctx)));
    const auto cancelled = world::dimensionChangeStatus(ctx);
    EXPECT_FALSE(cancelled.pending);
    EXPECT_FALSE(cancelled.waitingForAck);
    EXPECT_FALSE(client::sessionState(ctx).waitingForDimensionAck);
    EXPECT_EQ(cancelled.generation, pending.generation);
    ASSERT_TRUE(isOk(world::changeDimension(ctx, guard, request)));
    EXPECT_GT(world::dimensionChangeStatus(ctx).generation, pending.generation);
}

TEST(WorldBoundaryTest, ReplayUpdatesTraceOnlyCurrentWorldWrites) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto                                   stale = fake::advanceWorldGuard(ctx, 1);
    const auto                                   guard = fake::advanceWorldGuard(ctx, 1);
    const std::vector<PersistentBlockUpdateData> blocks{
        {1,  2, 3, 0, "first" },
        {-4, 5, 6, 1, "second"}
    };
    const PersistentItemUpdateData item{17, 82, PersistentItemSlotKind::Offhand, true, "item"};
    const EntityMoveSampleData     move{17, 1, 72, -4, 15, 30, 40, 35, true, false};
    EXPECT_EQ(std::get<Error>(world::applyPersistentBlockUpdates(ctx, stale, 1, blocks)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::applyPersistentItemUpdate(ctx, stale, 1, item)).code, ErrorCode::StaleSession);
    EXPECT_EQ(std::get<Error>(world::applyEntityMoveSample(ctx, stale, move)).code, ErrorCode::StaleSession);
    EXPECT_EQ(
        std::get<Error>(world::applyPersistentBlockUpdates(ctx, guard, 2, blocks)).code,
        ErrorCode::InvalidArgument
    );
    EXPECT_EQ(std::get<Error>(world::applyPersistentItemUpdate(ctx, guard, 2, item)).code, ErrorCode::InvalidArgument);
    ASSERT_TRUE(isOk(world::applyPersistentBlockUpdates(ctx, guard, 1, blocks)));
    ASSERT_TRUE(isOk(world::applyPersistentItemUpdate(ctx, guard, 1, item)));
    ASSERT_TRUE(isOk(world::applyEntityMoveSample(ctx, guard, move)));
    const auto written = fake::tracePersistentBlocks(ctx);
    ASSERT_EQ(written.size(), 2u);
    EXPECT_EQ(written.front().blockNbt, "first");
    EXPECT_EQ(written.back().blockNbt, "second");
    EXPECT_EQ(written.back().layer, 1u);
    const auto items = fake::tracePersistentItems(ctx);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().actorRuntimeId, item.actorRuntimeId);
    EXPECT_EQ(items.front().slot, item.slot);
    EXPECT_EQ(items.front().itemNbt, item.itemNbt);
    const auto moves = fake::traceEntityMoves(ctx);
    ASSERT_EQ(moves.size(), 1u);
    EXPECT_EQ(moves.front().actorUniqueId, move.actorUniqueId);
    EXPECT_FLOAT_EQ(moves.front().headYaw, move.headYaw);
    EXPECT_TRUE(moves.front().onGround);
}

TEST(WorldBoundaryTest, NativeChunkDrainHoldsStreamsAndCompletesOnce) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto                              guard = fake::advanceWorldGuard(ctx, 1);
    const std::vector<SerializedPacketData> packets{
        {9, "first", 3},
        {10, "second"}
    };
    ASSERT_TRUE(isOk(world::enqueueNativeSubChunkInjection(ctx, guard, 1, packets, true)));
    const auto batches = fake::traceNativeChunks(ctx);
    ASSERT_EQ(batches.size(), 1u);
    EXPECT_EQ(batches.front().guard, guard);
    EXPECT_TRUE(batches.front().isSnapshot);
    ASSERT_EQ(batches.front().packets.size(), 2u);
    EXPECT_EQ(batches.front().packets.front().serializationMode, 3u);
    EXPECT_EQ(batches.front().packets.back().payload, "second");
    EXPECT_FALSE(world::isChunkInjectionSettled(ctx));
    fake::setChunkDrainStatus(ctx, world::ChunkDrainStatus::HoldsReplay);
    EXPECT_EQ(world::drainNativeChunkInjection(ctx, 123, true), world::ChunkDrainStatus::HoldsReplay);
    EXPECT_TRUE(world::chunkInjectionHoldsReplay(ctx));
    EXPECT_EQ(fake::replayState(ctx).deadlineSteadyNs, 123);
    EXPECT_TRUE(fake::replayState(ctx).isExportSeek);
    fake::setChunkDrainStatus(ctx, world::ChunkDrainStatus::StreamingContinue);
    EXPECT_EQ(world::drainNativeChunkInjection(ctx, std::nullopt, false), world::ChunkDrainStatus::StreamingContinue);
    EXPECT_FALSE(world::chunkInjectionHoldsReplay(ctx));
    EXPECT_FALSE(world::isChunkInjectionSettled(ctx));
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 0u);
    fake::setChunkDrainStatus(ctx, world::ChunkDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(
        world::drainNativeChunkInjection(ctx, std::nullopt, false),
        world::ChunkDrainStatus::CompletedYieldOneTick
    );
    EXPECT_TRUE(world::isChunkInjectionSettled(ctx));
    EXPECT_EQ(world::drainNativeChunkInjection(ctx, std::nullopt, false), world::ChunkDrainStatus::Idle);
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 2u);
}

TEST(WorldBoundaryTest, LandingFlushCommitsWhileCancelAndResetDiscardQueuedChunks) {
    fake::ScopedFakeContext ctx;
    fake::setAllCapabilitiesAvailable(ctx, true);
    const auto stale   = fake::advanceWorldGuard(ctx, 1);
    const auto guard   = fake::advanceWorldGuard(ctx, 1);
    auto       enqueue = [&] {
        return world::enqueueNativeSubChunkInjection(
            ctx,
            guard,
            1,
            {
                {9, "chunk"}
        },
            false
        );
    };
    ASSERT_TRUE(isOk(enqueue()));
    EXPECT_EQ(std::get<Error>(world::flushNativeLandingChunks(ctx, stale)).code, ErrorCode::StaleSession);
    EXPECT_FALSE(world::isChunkInjectionSettled(ctx));
    ASSERT_TRUE(isOk(world::flushNativeLandingChunks(ctx, guard)));
    EXPECT_TRUE(world::isChunkInjectionSettled(ctx));
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 1u);
    ASSERT_TRUE(isOk(enqueue()));
    fake::failNextReplayCall(ctx, "drainNativeChunkInjection");
    EXPECT_EQ(world::drainNativeChunkInjection(ctx, std::nullopt, false), world::ChunkDrainStatus::Failed);
    EXPECT_FALSE(world::isChunkInjectionSettled(ctx));
    ASSERT_TRUE(isOk(world::cancelNativeChunkInjection(ctx)));
    EXPECT_TRUE(world::isChunkInjectionSettled(ctx));
    ASSERT_TRUE(isOk(enqueue()));
    EXPECT_EQ(std::get<Error>(world::holdItemUseBetweenTicks(ctx, stale)).code, ErrorCode::StaleSession);
    ASSERT_TRUE(isOk(world::holdItemUseBetweenTicks(ctx, guard)));
    ASSERT_TRUE(isOk(world::setSeekBulkCatchUp(ctx, true)));
    EXPECT_TRUE(fake::replayState(ctx).seekBulkCatchUp);
    ASSERT_TRUE(isOk(world::resetReplayWorldState(ctx)));
    EXPECT_FALSE(fake::replayState(ctx).seekBulkCatchUp);
    EXPECT_TRUE(world::isChunkInjectionSettled(ctx));
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 1u);
}

} // namespace
} // namespace playback::game
