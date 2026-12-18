#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/WorldDriver.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace fake = game::fake;
namespace ids  = protocol::PacketIds;
using Drain    = game::world::ChunkDrainStatus;
using Mode     = format::ReplayCompatibilityMode;

struct WorldDriverTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    WorldDriver             driver{*ctx};

    void SetUp() override {
        fake::setAllCapabilitiesAvailable(ctx, true);
        game::StoragePaths paths;
        paths.worldsRoot = "worlds";
        fake::setStoragePaths(ctx, paths);
        auto session            = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        fake::setSessionState(ctx, session);
    }

    void join(Mode mode = Mode::SameProtocol) {
        ReplayArchiveContext archive;
        archive.filePath                 = "replay.zip";
        archive.compatibilityReport.mode = mode;
        archive.usingPersistentChunks    = mode == Mode::Upgrade;
        ASSERT_TRUE(driver.onArchiveOpened(archive));
        ASSERT_TRUE(driver.enterReplayWorld({}));
        EXPECT_TRUE(driver.worldState().transitioning);
        EXPECT_FALSE(driver.beginClientTick());
        auto const request = fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(request);
        EXPECT_EQ(request->replayFilePath, "replay.zip");
        auto session = game::client::sessionState(ctx);
        ++session.guard.sessionId;
        session.inWorld         = true;
        session.leaveDone       = false;
        session.worldReady      = true;
        session.networkReady    = true;
        session.playerAvailable = true;
        session.levelId         = request->levelId;
        session.worldName       = request->worldName;
        fake::setSessionState(ctx, session);
        fake::setLaunchWorldStatus(ctx, {game::world::LaunchWorldOutcome::Ready, {}, session.levelId});
        driver.tickWorldLifecycle(0.25f);
        EXPECT_FALSE(driver.hasJoinedReplayWorld());
        driver.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(driver.hasJoinedReplayWorld());
    }

    void queueUpdates() {
        driver.applyPersistentBlockUpdates({
            0,
            {{1, 2, 3, 0, "stone"}, {4, 5, 6, 1, "water"}}
        });
        driver.applyPersistentItemUpdate({42, 73, format::PersistentItemSlotKind::Offhand, true, "tool"});
    }
};

TEST_F(WorldDriverTest, DerivesProviderCapabilitiesFromTheCurrentSnapshot) {
    game::CapabilitySnapshot caps{};
    fake::setCapabilities(ctx, caps);
    auto const none = driver.capabilities();
    EXPECT_FALSE(none.supportsLiveWorld);
    EXPECT_FALSE(none.supportsSeekFreeze);
    EXPECT_FALSE(none.supportsDimensionChange);
    EXPECT_FALSE(none.supportsPersistentChunks);
    EXPECT_FALSE(none.supportsResourcePacks);
    EXPECT_FALSE(none.supportsMemoryAudio);
    EXPECT_FALSE(none.supportsScreenPreview);
    EXPECT_FALSE(none.supportsBlockRaycast);
    EXPECT_FALSE(none.supportsAsyncWorldReload);
    EXPECT_FALSE(none.supportsCameraRoll);
    EXPECT_FALSE(none.supportsHideParticles);
    EXPECT_FALSE(none.supportsSolidSky);
    EXPECT_TRUE(none.supportsModData); // The channel registry belongs to the core.

    caps.worldLaunch.available   = true;
    caps.cameraRoll.available    = true;
    caps.memoryAudio.available   = true;
    caps.screenPreview.available = true;
    fake::setCapabilities(ctx, caps);
    auto const selected = driver.capabilities();
    EXPECT_TRUE(selected.supportsLiveWorld);
    EXPECT_TRUE(selected.supportsAsyncWorldReload);
    EXPECT_TRUE(selected.supportsCameraRoll);
    EXPECT_TRUE(selected.supportsMemoryAudio);
    EXPECT_TRUE(selected.supportsScreenPreview);
    EXPECT_FALSE(selected.supportsSeekFreeze);
    EXPECT_FALSE(selected.supportsDimensionChange);
    EXPECT_FALSE(selected.supportsResourcePacks);
    EXPECT_FALSE(selected.supportsBlockRaycast);
    EXPECT_FALSE(selected.supportsHideParticles);
    EXPECT_FALSE(selected.supportsSolidSky);

    caps                           = {};
    caps.seekFreeze.available      = true;
    caps.dimensionChange.available = true;
    caps.resourcePacks.available   = true;
    caps.blockRaycast.available    = true;
    caps.hideParticles.available   = true;
    caps.solidSky.available        = true;
    fake::setCapabilities(ctx, caps);
    auto const remaining = driver.capabilities();
    EXPECT_TRUE(remaining.supportsSeekFreeze);
    EXPECT_TRUE(remaining.supportsDimensionChange);
    EXPECT_TRUE(remaining.supportsResourcePacks);
    EXPECT_TRUE(remaining.supportsBlockRaycast);
    EXPECT_TRUE(remaining.supportsHideParticles);
    EXPECT_TRUE(remaining.supportsSolidSky);
    EXPECT_FALSE(remaining.supportsLiveWorld);
    EXPECT_FALSE(remaining.supportsAsyncWorldReload);
    EXPECT_FALSE(remaining.supportsCameraRoll);
    EXPECT_FALSE(remaining.supportsMemoryAudio);
    EXPECT_FALSE(remaining.supportsScreenPreview);
}

TEST_F(WorldDriverTest, PersistentReplayRequiresWireCodecAndBothUpdateProviders) {
    game::CapabilitySnapshot caps{};
    caps.packetReplay.available     = true;
    caps.packetCodec.available      = true;
    caps.persistentBlocks.available = true;
    caps.persistentItems.available  = true;
    fake::setCapabilities(ctx, caps);
    EXPECT_TRUE(driver.capabilities().supportsPersistentChunks);
    for (auto* field : {&caps.packetReplay, &caps.packetCodec, &caps.persistentBlocks, &caps.persistentItems}) {
        field->available = false;
        fake::setCapabilities(ctx, caps);
        EXPECT_FALSE(driver.capabilities().supportsPersistentChunks);
        field->available = true;
    }
}

TEST_F(WorldDriverTest, ArchiveLaunchSettlesBeforeJoiningAndStopReleasesSimulation) {
    EXPECT_FALSE(driver.worldState().active);
    join();
    auto const world = driver.worldState();
    EXPECT_TRUE(world.joined);
    EXPECT_TRUE(world.ready);
    EXPECT_FALSE(world.transitioning);
    driver.setSimulationPaused(true);
    driver.setSimulationTimeScale(0.5f);
    driver.endClientTick(true);
    driver.requestStop();
    auto const state = fake::replayState(ctx);
    EXPECT_FALSE(state.simulationPaused);
    EXPECT_FALSE(state.levelSimPaused);
    EXPECT_FLOAT_EQ(state.simulationTimeScale, 1.0f);
    EXPECT_FALSE(driver.streamer().hasActiveStream());
    EXPECT_FALSE(driver.worldState().ready);
    EXPECT_EQ(driver.sync().phase(), WorldSync::Phase::Leaving);
}

TEST_F(WorldDriverTest, DeliversConfigurationSnapshotAndTimelineInOrderAndControlsFreeze) {
    join();
    ASSERT_TRUE(driver.beginClientTick());
    format::PlaybackSnapshotContext const snapshot{};
    ASSERT_EQ(driver.prepareSnapshot(0, snapshot), SnapshotPrepareResult::Ready);
    format::SerializedPacket const config[] = {
        {ids::DimensionDataPacket, "dimensions"}
    };
    format::SerializedPacket const packets[] = {
        {ids::SetTime, "snapshot"}
    };
    driver.injectConfigurationPackets(config);
    driver.tickWorldLifecycle(0.05f);
    driver.injectSnapshotPackets(snapshot, packets);
    driver.injectGamePacket(ids::SetTime, "timeline");
    driver.tickWorldLifecycle(0.05f);
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::DimensionDataPacket);
    EXPECT_EQ(sent[0].payload, "dimensions");
    EXPECT_EQ(sent[1].payload, "snapshot");
    EXPECT_EQ(sent[2].payload, "timeline");
    driver.endClientTick(true);
    EXPECT_TRUE(fake::replayState(ctx).levelSimPaused);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_FALSE(fake::replayState(ctx).levelSimPaused);
}

TEST_F(WorldDriverTest, NativeInjectionHoldsTheReaderUntilDrainedAndFlushesAtLanding) {
    join();
    driver.injectGamePacket(ids::FullChunkData, "terrain");
    auto const batches = fake::traceNativeChunks(ctx);
    ASSERT_EQ(batches.size(), 1u);
    ASSERT_EQ(batches.front().packets.size(), 1u);
    EXPECT_EQ(batches.front().packets.front().payload, "terrain");
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    EXPECT_TRUE(driver.worldState().readerBoundaryPending);
    auto const deadline = WorldSync::TimePoint{} + std::chrono::milliseconds(7);
    EXPECT_EQ(driver.drainPendingInjection(deadline, true), InjectionDrainStatus::HoldsReplay);
    auto const state = fake::replayState(ctx);
    EXPECT_EQ(state.deadlineSteadyNs, 7000000);
    EXPECT_TRUE(state.isExportSeek);
    fake::setChunkDrainStatus(ctx, Drain::Completed);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Completed);
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    driver.injectGamePacket(ids::FullChunkData, "landing");
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    EXPECT_EQ(fake::injectedSubChunkCount(ctx), 2u);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, OnlyFirstNativeChunkStartsANewSnapshotQueue) {
    join();
    format::SerializedPacket const packets[] = {
        {ids::FullChunkData,  "column" },
        {ids::SubChunkPacket, "section"}
    };
    driver.injectSnapshotPackets({}, packets);
    auto const batches = fake::traceNativeChunks(ctx);
    ASSERT_EQ(batches.size(), 2u);
    EXPECT_TRUE(batches.front().isSnapshot);
    EXPECT_FALSE(batches.back().isSnapshot);
    EXPECT_EQ(batches.front().guard, game::client::sessionState(ctx).guard);
    EXPECT_EQ(batches.back().guard, batches.front().guard);
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, MissingNativeInjectionUsesOnlyWireDelivery) {
    auto caps                     = game::client::capabilitySnapshot(ctx);
    caps.chunkInjection.available = false;
    fake::setCapabilities(ctx, caps);
    join();
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    fake::clearTrace(ctx);
    driver.injectGamePacket(ids::FullChunkData, "terrain");
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Completed);
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().packetId, ids::FullChunkData);
    EXPECT_EQ(sent.front().payload, "terrain");
    EXPECT_TRUE(fake::traceNativeChunks(ctx).empty());
    auto const calls = fake::traceSnapshot(ctx);
    EXPECT_EQ(std::ranges::count(calls, "drainNativeChunkInjection"), 0);
    EXPECT_EQ(std::ranges::count(calls, "flushNativeLandingChunks"), 0);
    EXPECT_EQ(std::ranges::count(calls, "chunkInjectionHoldsReplay"), 0);
}

TEST_F(WorldDriverTest, PersistentUpdatesWaitForTerrainAndFlushOnce) {
    join(Mode::Upgrade);
    fake::setChunkDrainStatus(ctx, Drain::HoldsReplay);
    queueUpdates();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::HoldsReplay);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    fake::setChunkDrainStatus(ctx, Drain::Completed);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Completed);
    driver.tickWorldLifecycle(0.05f);
    auto const blocks = fake::tracePersistentBlocks(ctx);
    auto const items  = fake::tracePersistentItems(ctx);
    ASSERT_EQ(blocks.size(), 2u);
    EXPECT_EQ(blocks[0].blockNbt, "stone");
    EXPECT_EQ(blocks[1].blockNbt, "water");
    EXPECT_EQ(blocks[1].layer, 1u);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().actorRuntimeId, 73u);
    EXPECT_EQ(items.front().slot, game::PersistentItemSlotKind::Offhand);
    EXPECT_EQ(items.front().itemNbt, "tool");
    EXPECT_TRUE(driver.isReplaySettled());
}

TEST_F(WorldDriverTest, StaleSessionDropsQueuedUpdatesWithoutRetryingInReplacementWorld) {
    join(Mode::Upgrade);
    queueUpdates();
    ASSERT_FALSE(driver.isReplaySettled());
    fake::advanceWorldGuard(ctx, 0);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Completed);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), InjectionDrainStatus::Idle);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedBlocks, 2u);
    EXPECT_EQ(report.droppedItems, 1u);
}

TEST_F(WorldDriverTest, ClientCameraCaptureNeverFallsBackToTheLivePose) {
    join();
    fake::setLiveCameraPose(
        ctx,
        {
            {1, 72, 3},
            45,
            -15,
            0,
            80,
            true
    }
    );
    auto const live = driver.readLivePose();
    ASSERT_TRUE(live.valid);
    EXPECT_TRUE(live.isComplete());
    EXPECT_FLOAT_EQ(live.x, 1.0f);
    EXPECT_FLOAT_EQ(live.y, 72.0f);
    EXPECT_FLOAT_EQ(live.z, 3.0f);
    EXPECT_FLOAT_EQ(live.yaw, 45.0f);
    EXPECT_FLOAT_EQ(live.pitch, -15.0f);
    EXPECT_FLOAT_EQ(live.fov, 80.0f);
    EXPECT_FALSE(driver.captureClientCamera());

    fake::setClientCameraCapture(
        ctx,
        {
            {11, 12, 13},
            90,
            25,
            -5,
            65,
            true
    }
    );
    auto const camera = driver.captureClientCamera();
    ASSERT_TRUE(camera);
    EXPECT_EQ(camera->toRenderState(), (keyframe::CameraRenderState{11, 12, 13, 90, 25, -5, 65}));
    EXPECT_FLOAT_EQ(driver.readLivePose().x, live.x);
}

TEST_F(WorldDriverTest, ObserverFollowAndRayClippingUseTheActiveWorld) {
    join();
    driver.setObserverPose({2, 3, 4, 30, 20, 10, 60});
    auto const observer = fake::replayState(ctx).view.observer;
    ASSERT_TRUE(observer);
    EXPECT_FLOAT_EQ(observer->position.x, 2.0f);
    EXPECT_FLOAT_EQ(observer->yaw, 30.0f);
    driver.moveExportObserver({8, 9, 10, 60, 40, 20, 75});
    driver.setThirdPerson(true);
    driver.setHudHidden(true);
    driver.syncNativeFollowPresentation(42, true, false, true);
    auto const view = fake::replayState(ctx).view;
    ASSERT_TRUE(view.observer);
    EXPECT_FLOAT_EQ(view.observer->position.x, 8.0f);
    EXPECT_TRUE(view.thirdPerson);
    EXPECT_TRUE(fake::forceHideHud(ctx));
    EXPECT_TRUE(view.follow.followActive);
    EXPECT_EQ(view.follow.subjectActorId, 42);
    EXPECT_FALSE(view.follow.followingRecorder);
    EXPECT_TRUE(view.follow.thirdPerson);
    fake::setCameraRayClip(ctx, model::Vec3{3, 0, 0});
    EXPECT_FLOAT_EQ(driver.clipCameraRay({}, {10, 0, 0}).x, 3.0f);
    fake::setCameraRayClip(ctx, std::nullopt);
    EXPECT_FLOAT_EQ(driver.clipCameraRay({}, {10, 0, 0}).x, 10.0f);
    driver.requestStop();
    EXPECT_FALSE(fake::forceHideHud(ctx));
    EXPECT_FALSE(fake::replayState(ctx).view.follow.followActive);
}

TEST_F(WorldDriverTest, WorldExitRestoresTimeWeatherAndSky) {
    join();
    driver.setTimeOfDayOverride(6000.25);
    driver.setWeatherOverride(ReplayWeatherMode::Thunder);
    driver.setSolidSky(true, 0xff0080u);
    driver.enforceReplayWorldTime();
    auto const env = fake::activeWorldEnvironment(ctx);
    ASSERT_TRUE(env);
    EXPECT_EQ(env->timeOfDay, 6000);
    EXPECT_EQ(env->partialTickOverride, 0.25f);
    EXPECT_TRUE(env->stopDaylightCycle);
    EXPECT_TRUE(env->lockWeather);
    EXPECT_EQ(env->rainLevel, 1.0f);
    EXPECT_EQ(env->lightningLevel, 1.0f);
    EXPECT_TRUE(env->solidSky);
    ASSERT_TRUE(env->solidSkyColor);
    EXPECT_FLOAT_EQ(env->solidSkyColor->x, 1.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->y, 0.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->z, 128.0f / 255.0f);
    driver.leaveReplayWorld();
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx));
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "restoreWorldEnvironment"), 1);
}

TEST_F(WorldDriverTest, VisibilityDiffSkipsDuplicatesAndReappliesAfterInvalidation) {
    join();
    model::SceneVisibility visibility;
    visibility.setHidden("entity:42", true);
    visibility.hideParticles = true;
    fake::clearTrace(ctx);
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "setParticlesHidden"), 1);
    EXPECT_TRUE(fake::replayState(ctx).view.particlesHidden);
    driver.invalidateEntityVisibility();
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "setParticlesHidden"), 2);
    driver.clearEntityVisibility();
    EXPECT_FALSE(fake::replayState(ctx).view.particlesHidden);
}

TEST_F(WorldDriverTest, MissingParticleSupportStillAppliesPlayerVisibilityByRuntimeId) {
    join();
    auto caps                    = game::client::capabilitySnapshot(ctx);
    caps.hideParticles.available = false;
    fake::setCapabilities(ctx, caps);
    game::LiveActorSnapshot actor;
    actor.uniqueId  = 42;
    actor.runtimeId = 73;
    actor.isPlayer  = true;
    fake::setLiveActors(ctx, {actor});
    model::SceneVisibility visibility;
    visibility.hidePlayers   = true;
    visibility.hideParticles = true;
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    auto const changes = fake::traceEntityVisibility(ctx);
    ASSERT_EQ(changes.size(), 1u);
    EXPECT_EQ(changes.front().first, 73u);
    EXPECT_FALSE(changes.front().second);
    driver.clearEntityVisibility();
    auto const view = fake::replayState(ctx).view;
    EXPECT_TRUE(view.entityVisibility.empty());
    EXPECT_FALSE(view.particlesHidden);
}

TEST_F(WorldDriverTest, SnapshotWaitsForAnOpenRecorderPreviewToClose) {
    join();
    driver.setFollowingRecorder(true);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    format::ByteBuffer open;
    open.writeByte(2);
    open.writeByte(0);
    open.writeVarInt(1);
    open.writeVarInt(64);
    open.writeVarInt(3);
    open.writeVarInt64(-1);
    driver.injectGamePacket(ids::ContainerOpen, open.view());
    ASSERT_TRUE(fake::replayState(ctx).screenPreviewActive);
    fake::setScreenState(ctx, {true, true, "small_chest_screen"});
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    EXPECT_TRUE(driver.isWaitingForScreenClose());
    fake::setScreenState(ctx, {});
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Ready);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    EXPECT_FALSE(fake::replayState(ctx).screenPreviewActive);
}

TEST_F(WorldDriverTest, ListenerAndMemorySoundRespectPauseAndSessionCleanup) {
    join();
    driver.setAudioListenerSample({2, 3, 4, true, true});
    auto const listener = fake::replayState(ctx).listener;
    EXPECT_TRUE(listener.valid);
    EXPECT_TRUE(listener.followingRecorder);
    EXPECT_FLOAT_EQ(listener.x, 2.0f);
    EXPECT_FLOAT_EQ(listener.y, 3.0f);
    EXPECT_FLOAT_EQ(listener.z, 4.0f);
    std::vector<std::uint8_t> const bytes{1, 2, 3};
    ReplayMemorySoundEvent          event;
    event.soundName   = "bell";
    event.contentHash = 17;
    event.is3D        = true;
    event.volume      = 0.5f;
    event.blob        = &bytes;
    ASSERT_TRUE(driver.shouldDispatchMemorySounds());
    driver.dispatchMemorySound(event);
    driver.onPausedChanged(true);
    EXPECT_FALSE(driver.shouldDispatchMemorySounds());
    driver.dispatchMemorySound(event);
    auto const sounds = fake::traceMemorySounds(ctx);
    ASSERT_EQ(sounds.size(), 1u);
    EXPECT_EQ(sounds.front().soundName, "bell");
    EXPECT_EQ(sounds.front().bytes, bytes);
    EXPECT_FLOAT_EQ(sounds.front().volume, 0.5f);
    EXPECT_TRUE(fake::replayState(ctx).memorySoundCache.contains(17));
    driver.requestStop();
    EXPECT_TRUE(fake::replayState(ctx).memorySoundCache.empty());
    EXPECT_FALSE(fake::replayState(ctx).listener.valid);
}

} // namespace
} // namespace playback::core::replay
