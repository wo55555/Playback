#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/WorldSync.h"
#include "playback/ports/IReplaySession.h"
#include "playback/ports/PacketCodec.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace fake = game::fake;
namespace ids  = protocol::PacketIds;
using Launch   = game::world::LaunchWorldOutcome;
using Phase    = WorldSync::Phase;
using Ensure   = WorldSync::DimensionEnsureOutcome;
using Poll     = WorldSync::DimensionPollOutcome;
using Packs    = ports::ServerResourcePackStatus;
using Ticket   = PacketStreamer::PacketTicketState;

struct WorldSyncTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    WorldSync               sync{*ctx};
    game::SessionState      session;

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        game::StoragePaths paths;
        paths.worldsRoot = "worlds";
        fake::setStoragePaths(ctx, paths);
        session                 = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        fake::setSessionState(ctx, session);
        at(0);
    }

    void at(int ms) { sync.setNowForTest(WorldSync::TimePoint{} + std::chrono::milliseconds(ms)); }

    void expectIsolation(bool active, bool joined, bool suppress) {
        auto const state = fake::replayState(ctx).isolation;
        EXPECT_EQ(state.active, active);
        EXPECT_EQ(state.joined, joined);
        EXPECT_EQ(state.suppressServerSubTick, suppress);
    }

    void ready() {
        auto const request = fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(request);
        ++session.guard.sessionId;
        session.inWorld         = true;
        session.leaveDone       = false;
        session.worldReady      = true;
        session.networkReady    = true;
        session.playerAvailable = true;
        session.levelId         = request->levelId;
        session.worldName       = request->worldName;
        fake::setSessionState(ctx, session);
        fake::setLaunchWorldStatus(ctx, {Launch::Ready, {}, session.levelId});
    }

    void join() {
        ASSERT_TRUE(sync.enterReplayWorld({}));
        ready();
        EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
        ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    }

    void arrive(bool waitingForAck) {
        session.guard.dimensionId = 1;
        session.dimensionId       = 1;
        fake::setSessionState(ctx, session);
        auto status          = game::world::dimensionChangeStatus(ctx);
        status.pending       = false;
        status.completed     = true;
        status.waitingForAck = waitingForAck;
        fake::setDimensionChangeStatus(ctx, status);
    }
};

TEST_F(WorldSyncTest, JoinsOnlyAfterMatchingReadySessionSettlesAndDefersBlockedCleanup) {
    ASSERT_TRUE(sync.enterReplayWorld({}));
    EXPECT_EQ(game::world::launchWorldStatus(ctx).outcome, Launch::Pending);
    EXPECT_EQ(sync.phase(), Phase::Launching);
    EXPECT_TRUE(sync.worldState().transitioning);
    EXPECT_FALSE(sync.enterReplayWorld({}));
    expectIsolation(true, false, false);
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);

    ready();
    auto unrelated    = session;
    unrelated.levelId = "other";
    fake::setSessionState(ctx, unrelated);
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    fake::setSessionState(ctx, session);
    EXPECT_FALSE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    ASSERT_TRUE(sync.tickWorldLifecycle(0.25f).justEnteredReplayWorld);
    EXPECT_EQ(sync.phase(), Phase::Active);
    EXPECT_EQ(sync.activeGuard(), session.guard);
    EXPECT_TRUE(sync.worldState().joined);
    EXPECT_TRUE(sync.worldState().ready);
    expectIsolation(true, true, true);

    sync.leaveReplayWorld();
    EXPECT_EQ(sync.phase(), Phase::Leaving);
    expectIsolation(false, false, false);
    sync.tickWorldLifecycle(0.25f);
    ASSERT_EQ(sync.phase(), Phase::CleaningUp);
    auto const deleted = fake::replayState(ctx).deletedLevels;
    ASSERT_EQ(deleted.size(), 1u);
    EXPECT_EQ(deleted.front(), session.levelId);

    // Block direct directory removal after the fake accepts deletion. Stop before the idle sweep.
    auto outside      = game::client::sessionState(ctx);
    outside.leaveDone = false;
    fake::setSessionState(ctx, outside);
    for (int i = 0; i < 119; ++i) ASSERT_FALSE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_TRUE(sync.tickWorldLifecycle(0.25f).justFinishedCleanup);
    EXPECT_EQ(sync.phase(), Phase::Idle);
    EXPECT_FALSE(sync.worldState().active);
}

TEST_F(WorldSyncTest, PropagatesLaunchFailureUntilReset) {
    ASSERT_TRUE(sync.enterReplayWorld({}));
    auto const id = game::world::launchWorldStatus(ctx).levelId;
    fake::setLaunchWorldStatus(ctx, {Launch::Failed, "launch refused", id});
    auto const result = sync.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(result.launchFailed);
    EXPECT_EQ(result.failureReason, "launch refused");
    EXPECT_EQ(sync.phase(), Phase::Failed);
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_FALSE(sync.worldState().ready);
    expectIsolation(false, false, false);
    sync.reset();
    EXPECT_FALSE(sync.worldState().failed);
}

TEST_F(WorldSyncTest, RetriesFailedAckAtOneSecondIntervalsAndRequiresTwoStableUpdates) {
    join();
    EXPECT_EQ(sync.ensureDimension(0), Ensure::Ready);
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    expectIsolation(true, true, false);
    arrive(true);
    fake::failNextReplayCall(ctx, "retryDimensionChangeAck");
    auto const attempts = [&] { return std::ranges::count(fake::traceSnapshot(ctx), "retryDimensionChangeAck"); };
    at(999);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 0);
    at(1000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 1);
    at(1999);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 1);
    at(2000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(attempts(), 2);
    EXPECT_TRUE(sync.worldState().dimensionTransitionPending);
    at(2050);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Completed);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Idle);
    EXPECT_EQ(sync.currentDimensionId(), 1);
    expectIsolation(true, true, true);
}

TEST_F(WorldSyncTest, StaleGenerationInterruptsConsecutiveDimensionConfirmations) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    arrive(false);
    auto const current = game::world::dimensionChangeStatus(ctx);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    auto stale = current;
    --stale.generation;
    fake::setDimensionChangeStatus(ctx, stale);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    fake::setDimensionChangeStatus(ctx, current);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Completed);
    EXPECT_FALSE(sync.dimensionTransitionFailed());
}

TEST_F(WorldSyncTest, DimensionTimeoutLatchesAtThirtySecondsUntilTrackingReset) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    at(29999);
    EXPECT_EQ(sync.ensureDimension(1), Ensure::Pending);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Pending);
    at(30000);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Failed);
    EXPECT_EQ(sync.pollDimensionTransition(), Poll::Idle);
    EXPECT_TRUE(sync.dimensionTransitionFailed());
    EXPECT_TRUE(sync.worldState().failed);
    EXPECT_FALSE(sync.worldState().ready);
    sync.resetDimensionTracking();
    EXPECT_FALSE(sync.dimensionTransitionFailed());
    EXPECT_TRUE(sync.worldState().ready);
}

TEST_F(WorldSyncTest, ResetCancelsPendingDimensionAndClearsIsolation) {
    join();
    ASSERT_EQ(sync.ensureDimension(1), Ensure::Pending);
    ASSERT_TRUE(game::world::dimensionChangeStatus(ctx).pending);
    expectIsolation(true, true, false);
    sync.reset();
    EXPECT_FALSE(game::world::dimensionChangeStatus(ctx).pending);
    EXPECT_FALSE(sync.isDimensionTransitionPending());
    expectIsolation(false, false, false);
}

TEST_F(WorldSyncTest, MapsPackStatusAndRollsBackPartialMount) {
    game::ReplayResourcePackStatusData data;
    ASSERT_TRUE(sync.reloadReplayResourcePacks("archive"));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::None);
    data.hasServerPacks = true;
    data.mountedCount   = 1;
    fake::setReplayResourcePackStatus(ctx, data);
    ASSERT_TRUE(sync.reloadReplayResourcePacks("archive"));
    EXPECT_EQ(fake::replayState(ctx).archivePath, "archive");
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Loaded);
    data.failedCount = 1;
    data.error       = "invalid pack";
    fake::setReplayResourcePackStatus(ctx, data);
    std::string error;
    EXPECT_FALSE(sync.reloadReplayResourcePacks("archive", &error));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Failed);
    EXPECT_EQ(error, data.error);
    EXPECT_TRUE(fake::replayState(ctx).archivePath.empty());
    fake::setAllCapabilitiesAvailable(ctx, false);
    ASSERT_TRUE(sync.reloadReplayResourcePacks("archive"));
    EXPECT_EQ(sync.serverResourcePackStatus(), Packs::Unavailable);
}

TEST_F(WorldSyncTest, PendingReloadWaitsForMenuConsumesOnceAndExpires) {
    EXPECT_FALSE(sync.schedulePendingReload({}, 5));
    ASSERT_TRUE(sync.schedulePendingReload("archive", -2));
    PendingReloadInputs menu;
    menu.startMenuOnStack = true;
    PendingReloadAction action{};
    EXPECT_FALSE(sync.takePendingReload(menu, &action));
    EXPECT_EQ(action, PendingReloadAction::PopToStartMenu);
    EXPECT_FALSE(sync.takePendingReload(menu, &action));
    EXPECT_EQ(action, PendingReloadAction::Wait);
    EXPECT_TRUE(sync.hasPendingReload());
    auto const reload = sync.takePendingReload({}, &action);
    ASSERT_TRUE(reload);
    EXPECT_EQ(action, PendingReloadAction::StartReplay);
    EXPECT_EQ(reload->filePath, "archive");
    EXPECT_EQ(reload->restoreTick, 0);
    EXPECT_FALSE(sync.hasPendingReload());
    EXPECT_FALSE(sync.takePendingReload());
    ASSERT_TRUE(sync.schedulePendingReload("archive", 42));
    at(10000);
    EXPECT_FALSE(sync.takePendingReload({}, &action));
    EXPECT_EQ(action, PendingReloadAction::AbortTimeout);
    EXPECT_FALSE(sync.hasPendingReload());
}

struct PacketStreamerTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    PacketStreamer          stream{*ctx};
    game::WorldGuard        guard{};

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        guard = fake::advanceWorldGuard(ctx, 0);
        stream.configureArchive({});
    }

    static std::string terrainPacket(int x, int z, std::string const& content) {
        std::vector<ports::SubChunkEntryData> entries(1);
        entries.front().coord              = {0, x, 4, z};
        entries.front().result             = ports::kSubChunkResultSuccess;
        entries.front().serializedSubChunk = content;
        return ports::packetCodec().encodeSubChunkPacket(0, x, 4, z, entries);
    }

    void indexTerrain(int x = 3, int z = 5, std::string const& content = "terrain") {
        auto const bytes = terrainPacket(x, z, content);
        ASSERT_FALSE(bytes.empty());
        stream.beginExternalSnapshot(0, {});
        auto const ticket = stream.injectGamePacket(ids::SubChunkPacket, bytes);
        ASSERT_TRUE(ticket);
        EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Pending);
        stream.endExternalSnapshot();
        ASSERT_EQ(stream.packetTicketState(*ticket), Ticket::Indexed);
        EXPECT_FALSE(stream.isPacketTicketCompleted(*ticket));
        ASSERT_EQ(stream.indexedSubChunkCount(), 1u);
        EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    }

    void requestTerrain(uint32_t centerX = 2, uint32_t centerZ = 5, uint8_t dx = 1) {
        format::ByteBuffer request;
        request.writeUnsignedInt(0);
        request.writeUnsignedInt(1);
        request.writeByte(dx);
        request.writeByte(0);
        request.writeByte(0);
        request.writeUnsignedInt(centerX);
        request.writeUnsignedInt(4);
        request.writeUnsignedInt(centerZ);
        fake::pushSubChunkRequest(ctx, request.mBuffer);
        stream.tickSubChunkWaves(0.05f);
    }

    void expectOriginContent(std::size_t index, std::string const& content) {
        auto const sent = fake::traceSentPackets(ctx);
        ASSERT_LT(index, sent.size());
        EXPECT_EQ(sent[index].packetId, ids::SubChunkPacket);
        std::vector<ports::SubChunkEntryData> entries;
        ASSERT_TRUE(ports::packetCodec().parseSubChunkPacketEntries(sent[index].payload, entries));
        ASSERT_EQ(entries.size(), 1u);
        EXPECT_EQ(entries.front().coord, (ports::SubChunkCoord{0, 0, 4, 0}));
        EXPECT_EQ(entries.front().serializedSubChunk, content);
    }

    void expectRetryDeliveredOnce() {
        EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
        EXPECT_EQ(stream.injectedFailCount(), 1u);
        EXPECT_TRUE(stream.isSettled());
        requestTerrain();
        ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
        stream.pumpOnGameThread();
        EXPECT_EQ(stream.injectedOkCount(), 1u);
        requestTerrain();
        EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
        EXPECT_EQ(fake::traceSentPackets(ctx).size(), 1u);
        EXPECT_TRUE(stream.isSettled());
    }
};

TEST_F(PacketStreamerTest, OrdersConfigurationSnapshotAndGamePacketsAndTracksCompletion) {
    format::SerializedPacket const config[] = {
        {ids::DimensionDataPacket, "dimensions"}
    };
    format::SerializedPacket const snapshot[] = {
        {ids::SetTime,    "snapshot"},
        {ids::MovePlayer, "ignored" }
    };
    stream.injectSnapshotPackets({}, snapshot, config);
    auto const ticket = stream.injectGamePacket(ids::SetTime, "live");
    ASSERT_TRUE(ticket);
    EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Pending);
    stream.pumpOnGameThread(false);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    stream.pumpOnGameThread();
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::DimensionDataPacket);
    EXPECT_EQ(sent[0].payload, "dimensions");
    EXPECT_EQ(sent[1].packetId, ids::SetTime);
    EXPECT_EQ(sent[1].payload, "snapshot");
    EXPECT_EQ(sent[2].packetId, ids::SetTime);
    EXPECT_EQ(sent[2].payload, "live");
    EXPECT_EQ(sent[2].guard, guard);
    EXPECT_EQ(stream.packetTicketState(*ticket), Ticket::Completed);
    EXPECT_FALSE(stream.isInitialSnapshotDrained());
    stream.injectConfigurationPackets(config);
    EXPECT_EQ(stream.pendingNormalCount(), 0u);
    stream.tickSubChunkWaves(0.05f);
    EXPECT_TRUE(stream.isInitialSnapshotDrained());
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, RejectedConfigurationCanRetryAndOnlySuccessfulDeliveryIsDeduplicated) {
    auto const first = stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true);
    ASSERT_TRUE(first);
    fake::failNextReplayCall(ctx, "sendPacketToClient");
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.packetTicketState(*first), Ticket::Rejected);
    EXPECT_FALSE(stream.isPacketTicketCompleted(*first));
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    auto const retry = stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true);
    ASSERT_TRUE(retry);
    stream.pumpOnGameThread();
    EXPECT_TRUE(stream.isPacketTicketCompleted(*retry));
    EXPECT_FALSE(stream.enqueueTrackedPacket(ids::BiomeDefinitionList, "biomes", true));
    EXPECT_EQ(fake::traceSentPackets(ctx).size(), 1u);
}

TEST_F(PacketStreamerTest, CoalescesPendingRequestsAndSuppressesAlreadyDeliveredCoordinates) {
    indexTerrain();
    requestTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    EXPECT_EQ(stream.subChunkWaveCount(), 1);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    stream.pumpOnGameThread();
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().packetId, ids::SubChunkPacket);
    EXPECT_EQ(sent.front().guard, guard);
    std::vector<ports::SubChunkEntryData> entries;
    ASSERT_TRUE(ports::packetCodec().parseSubChunkPacketEntries(sent.front().payload, entries));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().coord, (ports::SubChunkCoord{0, 3, 4, 5}));
    EXPECT_EQ(entries.front().serializedSubChunk, "terrain");
    requestTerrain();
    EXPECT_EQ(stream.discardedSubChunkRequestCount(), 2u);
    EXPECT_EQ(stream.subChunkWaveCount(), 1);
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, SameCoordinateUpdateInvalidatesDeliveredSubChunkAndSuppressesDuplicates) {
    indexTerrain(0, 0, "V1");
    requestTerrain(0, 0, 0);
    stream.pumpOnGameThread();
    ASSERT_EQ(fake::traceSentPackets(ctx).size(), 1u);
    expectOriginContent(0, "V1");
    requestTerrain(0, 0, 0);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
    EXPECT_EQ(stream.discardedSubChunkRequestCount(), 1u);

    // Update in the same stream: a new snapshot would reset the entire answer cache.
    ASSERT_TRUE(stream.injectGamePacket(ids::SubChunkPacket, terrainPacket(0, 0, "V2")));
    ASSERT_EQ(stream.indexedSubChunkCount(), 1u);
    stream.pumpOnGameThread();
    auto const beforeRequest = fake::traceSentPackets(ctx).size();
    requestTerrain(0, 0, 0);
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    stream.pumpOnGameThread();
    expectOriginContent(beforeRequest, "V2");
    requestTerrain(0, 0, 0);
    stream.pumpOnGameThread();
    EXPECT_EQ(fake::traceSentPackets(ctx).size(), beforeRequest + 1);
    EXPECT_TRUE(stream.isSettled());
}

TEST_F(PacketStreamerTest, QueuedSubChunkResponseCannotOverwriteNewerContentAtSameCoordinate) {
    indexTerrain(0, 0, "V1");
    requestTerrain(0, 0, 0);
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    ASSERT_TRUE(fake::traceSentPackets(ctx).empty());
    ASSERT_TRUE(stream.injectGamePacket(ids::SubChunkPacket, terrainPacket(0, 0, "V2")));
    requestTerrain(0, 0, 0);
    for (int i = 0; i < 4; ++i) stream.pumpOnGameThread();
    ASSERT_TRUE(stream.isSettled());
    auto const count = fake::traceSentPackets(ctx).size();
    ASSERT_GT(count, 0u);
    for (std::size_t i = 0; i < count; ++i) expectOriginContent(i, "V2");
    requestTerrain(0, 0, 0);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
}

TEST_F(PacketStreamerTest, FailedSubChunkSendReleasesCoordinateForRetry) {
    indexTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    fake::failNextReplayCall(ctx, "sendPacketToClient");
    stream.pumpOnGameThread();
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, StaleWorldGuardReleasesSubChunkForCurrentSession) {
    indexTerrain();
    requestTerrain();
    ASSERT_EQ(stream.pendingSubChunkCount(), 1u);
    auto stale = guard;
    --stale.sessionId;
    stream.pumpOnGameThread(stale);
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, RejectedPostedBatchReleasesPendingSubChunk) {
    indexTerrain();
    requestTerrain();
    auto stale = guard;
    --stale.sessionId;
    stream.dispatchInjectBatch(stale);
    EXPECT_FALSE(stream.hasInFlight());
    expectRetryDeliveredOnce();
}

TEST_F(PacketStreamerTest, InvalidationCancelsPostedAndQueuedWorkAndSettlesAfterReceipt) {
    auto const posted = stream.injectGamePacket(ids::SetTime, "posted");
    ASSERT_TRUE(posted);
    stream.dispatchInjectBatch();
    ASSERT_TRUE(stream.hasInFlight());
    auto const queued = stream.injectGamePacket(ids::SetTime, "queued");
    ASSERT_TRUE(queued);
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.pendingNormalCount(), 1u);
    stream.invalidateGeneration();
    EXPECT_TRUE(stream.isPacketTicketStale(*posted));
    EXPECT_TRUE(stream.isPacketTicketStale(*queued));
    EXPECT_FALSE(stream.isSettled());
    ASSERT_TRUE(fake::runNextTask(ctx));
    EXPECT_FALSE(stream.hasInFlight());
    EXPECT_TRUE(stream.isSettled());
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
    EXPECT_EQ(stream.injectedFailCount(), 0u);
}

TEST_F(PacketStreamerTest, DiscardDropsBufferedSnapshotAndAllowsFreshGeneration) {
    stream.beginExternalSnapshot(0, {});
    auto const buffered = stream.injectGamePacket(ids::SetTime, "old");
    ASSERT_TRUE(buffered);
    EXPECT_FALSE(stream.isSettled());
    stream.discardQueuedDispatches();
    EXPECT_EQ(stream.packetTicketState(*buffered), Ticket::Stale);
    EXPECT_TRUE(stream.isSettled());
    auto const fresh = stream.injectGamePacket(ids::SetTime, "fresh");
    ASSERT_TRUE(fresh);
    stream.pumpOnGameThread();
    EXPECT_TRUE(stream.isPacketTicketCompleted(*fresh));
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().payload, "fresh");
}

TEST_F(PacketStreamerTest, RejectedRemovalRestoresAcceptedEntityAndAdvancesRevision) {
    format::ByteBuffer spawn;
    spawn.writeVarInt64(42);
    spawn.writeUnsignedVarInt64(91);
    auto const initial = stream.entityBindingRevision();
    ASSERT_TRUE(stream.injectGamePacket(ids::AddItemActor, spawn.view()));
    stream.pumpOnGameThread();
    EXPECT_GT(stream.entityBindingRevision(), initial);
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
    auto const removal = stream.injectGamePacket(ids::RemoveActor, ports::packetCodec().encodeRemoveActor(42));
    ASSERT_TRUE(removal);
    EXPECT_FALSE(stream.roster().resolveRuntimeId(42));
    auto const speculative = stream.entityBindingRevision();
    fake::failNextReplayCall(ctx, "sendPacketToClient");
    stream.pumpOnGameThread();
    EXPECT_EQ(stream.packetTicketState(*removal), Ticket::Rejected);
    EXPECT_GT(stream.entityBindingRevision(), speculative);
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
    stream.discardQueuedDispatches();
    EXPECT_EQ(stream.roster().resolveRuntimeId(42), 91u);
}

TEST_F(PacketStreamerTest, CompatibilityStatsAddOnlyFailuresAndSaturate) {
    ASSERT_TRUE(stream.injectGamePacket(ids::SetTime, "failed"));
    ASSERT_TRUE(stream.injectGamePacket(ids::SetTime, "accepted"));
    fake::failNextReplayCall(ctx, "sendPacketToClient");
    stream.pumpOnGameThread();
    format::ReplayCompatibilityReport report;
    report.droppedPackets = 5;
    report.droppedFrames  = 3;
    stream.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, 6u);
    EXPECT_EQ(report.droppedFrames, 3u);
    report.droppedPackets = std::numeric_limits<std::uint32_t>::max();
    stream.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, std::numeric_limits<std::uint32_t>::max());
}

} // namespace
} // namespace playback::core::replay
