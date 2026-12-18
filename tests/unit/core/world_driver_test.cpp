#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/ChunkInjectionQueue.h"
#include "playback/core/replay/WorldDriver.h"

#include <algorithm>
#include <string>
#include <cstdint>
#include <optional>
#include <vector>

#include "fakes/FakeGame.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

namespace fake = game::fake;
namespace ids  = protocol::PacketIds;
using Drain    = ChunkDrainStatus;
using Mode     = format::ReplayCompatibilityMode;

std::string levelChunk() {
    format::ByteBuffer wire;
    wire.writeVarInt(0); // x
    wire.writeVarInt(0); // z
    wire.writeVarInt(0); // dimension
    wire.writeUnsignedVarInt(0);
    wire.writeBool(false); // No optional subchunk limit.
    wire.writeBool(false); // No cache.
    wire.writeUnsignedVarInt(0); // Empty blob hash vector.
    wire.writeString("terrain");
    return wire.mBuffer;
}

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
        // WorldSync owns the archive; a pack-free native launch gets no archive path.
        EXPECT_TRUE(request->replayFilePath.empty());
        EXPECT_FALSE(request->enableServerResourcePacks);
        EXPECT_EQ(driver.sync().serverResourcePackStatus(), ServerResourcePackStatus::None);
        EXPECT_EQ(request->usePersistentChunks, archive.usingPersistentChunks);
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
        fake::setLaunchWorldStatus(ctx, {game::NativeProgress::Ready, session.levelId, {}});
        driver.tickWorldLifecycle(0.25f);
        EXPECT_FALSE(driver.hasJoinedReplayWorld());
        driver.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(driver.hasJoinedReplayWorld());
    }

    void makeColumnReady() {
        auto inputs = fake::recordingInputs(ctx);
        inputs.columns.try_emplace(game::ColumnKey{0, 0});
        fake::setRecordingInputs(ctx, inputs);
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
    caps.persistentChunks.available = true;
    caps.packetReplay.available     = true;
    caps.packetCodec.available      = true;
    caps.persistentBlocks.available = true;
    caps.persistentItems.available  = true;
    fake::setCapabilities(ctx, caps);
    EXPECT_TRUE(driver.capabilities().supportsPersistentChunks);
    for (auto* field : {&caps.persistentChunks, &caps.packetReplay, &caps.packetCodec, &caps.persistentBlocks, &caps.persistentItems}) {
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
    EXPECT_FALSE(state.simulation.paused);
    EXPECT_FALSE(state.simulation.levelPaused);
    EXPECT_FLOAT_EQ(state.simulation.timeScale, 1.0f);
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
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    driver.injectSnapshotPackets(snapshot, packets);
    driver.injectGamePacket(ids::SetTime, "timeline");
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::HoldsReplay);
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_TRUE(driver.isReplaySettled());
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[0].packetId, ids::DimensionDataPacket);
    EXPECT_EQ(sent[0].payload, "dimensions");
    EXPECT_EQ(sent[1].payload, "snapshot");
    EXPECT_EQ(sent[2].payload, "timeline");
    driver.endClientTick(true);
    EXPECT_TRUE(fake::replayState(ctx).simulation.levelPaused);
    ASSERT_TRUE(driver.beginClientTick());
    driver.endClientTick(false);
    EXPECT_FALSE(fake::replayState(ctx).simulation.levelPaused);
}

TEST_F(WorldDriverTest, NativeInjectionHoldsTheReaderUntilDrainedAndFlushesAtLanding) {
    join();
    makeColumnReady();
    format::SerializedPacket const packets[] = {{ids::FullChunkData, levelChunk()}};
    driver.injectSnapshotPackets({}, packets);
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    EXPECT_TRUE(driver.worldState().readerBoundaryPending);
    EXPECT_EQ(driver.drainPendingInjection(WorldSync::Clock::now(), true), Drain::HoldsReplay);
    EXPECT_TRUE(fake::actions(ctx).levelChunks.empty());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, true), Drain::Completed);
    EXPECT_EQ(fake::actions(ctx).levelChunks, std::vector<std::string>{levelChunk()});
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    fake::clearTrace(ctx);
    driver.setBulkSeekMode(true);
    driver.injectGamePacket(ids::FullChunkData, levelChunk());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_TRUE(fake::actions(ctx).dirty.empty());
    EXPECT_EQ(fake::replayState(ctx).leases.size(), 1u);
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    EXPECT_EQ(fake::actions(ctx).dirty.size(), 1u);
    EXPECT_TRUE(fake::replayState(ctx).leases.empty());
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, SnapshotAppliesColumnBeforeDependentSection) {
    join();
    makeColumnReady();
    auto const section = buildSubChunkWirePacket({});
    format::SerializedPacket const packets[] = {
        {ids::SubChunkPacket, section},
        {ids::FullChunkData, levelChunk()}
    };
    driver.injectSnapshotPackets({}, packets);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::CompletedYieldOneTick);
    auto const actions = fake::actions(ctx);
    EXPECT_EQ(actions.levelChunks, std::vector<std::string>{levelChunk()});
    EXPECT_EQ(actions.subChunks, std::vector<std::string>{section});
    auto const calls = fake::traceSnapshot(ctx);
    EXPECT_TRUE(std::ranges::find(calls, "applyLevelChunk") < std::ranges::find(calls, "applySubChunk"));
    EXPECT_TRUE(fake::traceSentPackets(ctx).empty());
}

TEST_F(WorldDriverTest, MissingNativeInjectionUsesOnlyWireDelivery) {
    auto caps                     = game::client::capabilities(ctx);
    caps.chunkInjection.available = false;
    fake::setCapabilities(ctx, caps);
    join();
    fake::clearTrace(ctx);
    driver.injectGamePacket(ids::FullChunkData, levelChunk());
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    EXPECT_TRUE(driver.flushSeekLandingChunks());
    auto const sent = fake::traceSentPackets(ctx);
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent.front().packetId, ids::FullChunkData);
    EXPECT_EQ(sent.front().payload, levelChunk());
    EXPECT_TRUE(fake::actions(ctx).levelChunks.empty());
    EXPECT_TRUE(fake::actions(ctx).subChunks.empty());
}

TEST_F(WorldDriverTest, PersistentUpdatesWaitForTerrainAndFlushOnce) {
    join(Mode::Upgrade);
    format::SerializedPacket const packets[] = {{ids::FullChunkData, levelChunk()}};
    driver.injectSnapshotPackets({}, packets);
    queueUpdates();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::HoldsReplay);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    makeColumnReady();
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::CompletedYieldOneTick);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    auto const blocks = fake::tracePersistentBlocks(ctx);
    auto const items  = fake::tracePersistentItems(ctx);
    ASSERT_EQ(blocks.size(), 2u);
    EXPECT_EQ(blocks[0].blockNbt, "stone");
    EXPECT_EQ(blocks[1].blockNbt, "water");
    EXPECT_EQ(blocks[1].layer, 1u);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().actorRuntimeId, 73u);
    EXPECT_EQ(items.front().slot, format::PersistentItemSlotKind::Offhand);
    EXPECT_EQ(items.front().itemNbt, "tool");
    EXPECT_TRUE(driver.isReplaySettled());
}

TEST_F(WorldDriverTest, StaleSessionDropsQueuedUpdatesWithoutRetryingInReplacementWorld) {
    join(Mode::Upgrade);
    queueUpdates();
    ASSERT_FALSE(driver.isReplaySettled());
    fake::advanceWorldGuard(ctx, 0);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Completed);
    EXPECT_EQ(driver.drainPendingInjection(std::nullopt, false), Drain::Idle);
    EXPECT_TRUE(fake::tracePersistentBlocks(ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(ctx).empty());
    format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedBlocks, 2u);
    EXPECT_EQ(report.droppedItems, 1u);
}

TEST_F(WorldDriverTest, ClientCameraCaptureNeverFallsBackToTheLivePose) {
    join();
    auto inputs = fake::recordingInputs(ctx);
    inputs.playerPose = game::PlayerPose{1, 72, 3, 45, -15, 80, true, true, true, true};
    fake::setRecordingInputs(ctx, inputs);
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
    auto const observer = fake::replayState(ctx).view.camera.pose;
    ASSERT_TRUE(observer);
    EXPECT_FLOAT_EQ(observer->position.x, 2.0f);
    EXPECT_FLOAT_EQ(observer->yaw, 30.0f);
    driver.moveExportObserver({8, 9, 10, 60, 40, 20, 75});
    driver.setThirdPerson(true);
    driver.setHudHidden(true);
    driver.syncNativeFollowPresentation(42, true, false, true);
    auto const view = fake::replayState(ctx).view;
    ASSERT_TRUE(view.camera.pose);
    EXPECT_FLOAT_EQ(view.camera.pose->position.x, 8.0f);
    EXPECT_TRUE(view.camera.thirdPerson);
    EXPECT_TRUE(fake::forceHideHud(ctx));
    EXPECT_TRUE(view.observer.followActive);
    EXPECT_EQ(view.observer.subjectActorId, 42);
    EXPECT_FALSE(view.observer.followingRecorder);
    EXPECT_EQ(view.camera.mode, game::CameraMode::FollowThirdPerson);
    fake::setNextBlockPickResult(ctx, {.hit = true, .hitPos = {3, 0, 0}});
    auto const clipped = driver.clipCameraRay({}, {10, 0, 0});
    EXPECT_TRUE(clipped.x > 0.0f && clipped.x < 4.0f);
    EXPECT_FLOAT_EQ(driver.clipCameraRay({}, {10, 0, 0}).x, 10.0f);
    driver.requestStop();
    EXPECT_FALSE(fake::forceHideHud(ctx));
    EXPECT_FALSE(fake::replayState(ctx).view.observer.followActive);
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
    ASSERT_TRUE(env->solidSkyColor);
    EXPECT_FLOAT_EQ(env->solidSkyColor->x, 1.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->y, 0.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->z, 128.0f / 255.0f);
    fake::clearTrace(ctx);
    driver.leaveReplayWorld();
    EXPECT_FALSE(fake::activeWorldEnvironment(ctx));
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 1);
}

TEST_F(WorldDriverTest, VisibilityDiffSkipsDuplicatesAndReappliesAfterInvalidation) {
    join();
    model::SceneVisibility visibility;
    visibility.setHidden("entity:42", true);
    visibility.hideParticles = true;
    fake::clearTrace(ctx);
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 1);
    EXPECT_TRUE(fake::replayState(ctx).view.visibility.scene.hideParticles);
    driver.invalidateEntityVisibility();
    driver.applyEntityVisibility(visibility, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "applyPresentation"), 2);
    driver.clearEntityVisibility();
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.scene.hideParticles);
}

TEST_F(WorldDriverTest, MissingParticleSupportStillAppliesPlayerVisibilityByRuntimeId) {
    join();
    auto caps                    = game::client::capabilities(ctx);
    caps.hideParticles.available = false;
    fake::setCapabilities(ctx, caps);
    game::ActorState actor;
    actor.uniqueId  = 42;
    actor.runtimeId = 73;
    actor.isPlayer  = true;
    fake::setLiveActors(ctx, {actor});
    model::SceneVisibility visibility;
    visibility.setHidden(makeEntityChoice(actor.uniqueId), true);
    visibility.hideParticles = true;
    driver.applyEntityVisibility(visibility, 1);
    driver.applyEntityVisibility(visibility, 1);
    auto const applied = fake::replayState(ctx).view.visibility;
    EXPECT_EQ(applied.hiddenRuntimeIds, std::vector<std::uint64_t>{73});
    EXPECT_FALSE(applied.scene.hideParticles);
    driver.clearEntityVisibility();
    auto const view = fake::replayState(ctx).view;
    EXPECT_TRUE(view.visibility.hiddenRuntimeIds.empty());
    EXPECT_FALSE(view.visibility.scene.hideParticles);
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
    ASSERT_TRUE(fake::replayState(ctx).view.visibility.screenPreview);
    auto session = game::client::sessionState(ctx);
    session.screenOpen = true;
    session.screenName = "small_chest_screen";
    fake::setSessionState(ctx, session);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Wait);
    EXPECT_TRUE(driver.isWaitingForScreenClose());
    session = game::client::sessionState(ctx);
    session.screenOpen = false;
    session.screenName.clear();
    fake::setSessionState(ctx, session);
    EXPECT_EQ(driver.prepareMutationForSnapshot(), MutationGateStatus::Ready);
    EXPECT_FALSE(driver.isWaitingForScreenClose());
    EXPECT_FALSE(fake::replayState(ctx).view.visibility.screenPreview);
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
    EXPECT_FALSE(fake::replayState(ctx).listener.valid);
}

} // namespace
} // namespace playback::core::replay
