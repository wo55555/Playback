#include "playback/core/format/ByteBuffer.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayWorldSpec.h"

#include <chrono>
#include <stdexcept>
#include <string>
#include <utility>

#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::testing::fakes::FakeGameRuntime;
using playback::testing::fakes::FakePlatformHost;
using playback::testing::fakes::ScopedFakePlatformHost;

using ports::SnapshotPrepareResult;
using std::chrono_literals::operator""ms;
using std::chrono_literals::operator""s;

constexpr auto kStart = std::chrono::steady_clock::time_point{100s};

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
    ctx.z           = -7.5f;
    ctx.yaw         = 90.0f;
    ctx.pitch       = -15.0f;
    return ctx;
}

struct JoinedBackend {
    FakePlatformHost         host;
    ScopedFakePlatformHost   scopedHost;
    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend;

    JoinedBackend() : host(), scopedHost(host), runtime(), backend(runtime) {
        host.gameVersion          = "1.26.60";
        runtime.caps.worldLaunch  = true;
        runtime.caps.packetReplay = true;
        runtime.worldsRoot        = "memory/worlds";
        runtime.inWorld           = false;
        ReplayWorldSpec spec;
        spec.levelName = "dimension";
        std::string err;
        EXPECT_TRUE(backend.enterReplayWorld(spec, &err));
        runtime.inWorld = true;
        backend.tickWorldLifecycle(0.25f);
        backend.tickWorldLifecycle(0.25f);
        EXPECT_TRUE(backend.worldState().joined);
        EXPECT_TRUE(runtime.replayIsolationActive && runtime.replayWorldJoined && runtime.suppressServerSubTick);
        backend.setDimensionPollTime(kStart);
    }

    void poll() { backend.tickWorldLifecycle(0.05f); }
};

struct NativePackBackend {
    struct Launch final : ports::INativeWorldLaunch {
        bool ready{true};
        bool throwOnPreparation{};
        bool mounted{};
        bool mountedAtPreparation{};
        int  disables{};
        int  entries{};

        bool                            isWorldLaunchReady() const noexcept override { return ready; }
        bool                            areResourcePacksReady() const noexcept override { return true; }
        ports::ServerResourcePackStatus replayResourcePackStatus() const noexcept override {
            return mounted ? ports::ServerResourcePackStatus::Loaded : ports::ServerResourcePackStatus::None;
        }
        bool mountReplayResourcePacks(std::filesystem::path const&, ConfigurationPackets, std::string*) override {
            mounted = true;
            return true;
        }
        bool disableReplayResourcePacks(std::string*) override {
            ++disables;
            mounted = false;
            return true;
        }
        bool prepareStartGame(ConfigurationPackets, std::string*) override { return true; }
        bool prepareRecordedBlockRegistry(ConfigurationPackets, std::string*) override { return true; }
        bool prepareRecordedItemRegistry(ConfigurationPackets, std::string*) override { return true; }
        void prepareCustomDimensions(ConfigurationPackets, SnapshotContexts) override {
            mountedAtPreparation = mounted;
            if (throwOnPreparation) throw std::runtime_error("dimension preparation failed");
        }
        bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override {
            ++entries;
            return true;
        }
        void leaveReplayWorld() override {}
        void sweepOrphanWorldsIfIdle() override {}
        bool schedulePendingReload(std::filesystem::path const&, int, std::string*) override { return false; }
        bool hasPendingReload() const noexcept override { return false; }
        ports::NativeWorldLaunchState observeWorldLaunchState() const noexcept override { return {}; }
        void                          cancelPendingWorldLaunch() override {}
        void                          tickWorldLaunch() override {}
    } launch;
    FakePlatformHost            host;
    ScopedFakePlatformHost      scopedHost{host};
    FakeGameRuntime             runtime;
    GameRuntimeReplayBackend    backend{runtime, {.worldLaunch = &launch}};
    ports::ReplayArchiveContext archive;

    NativePackBackend() {
        host.config().replay.disableServerResourcePacks = false;
        archive.filePath                                = "dimensions.zip";
        archive.hasServerResourcePacks                  = true;
        archive.snapshotContexts.push_back(snapshotInDimension(42));
    }
};

TEST(GameRuntimeReplayBackendDimensionTest, ThrowingDimensionPreparationRollsBackPacksBeforeWorldEntry) {
    NativePackBackend h;
    h.launch.throwOnPreparation = true;
    std::string error;
    // Native dimensions are prepared when opening the archive, before enterReplayWorld.
    EXPECT_FALSE(h.backend.onArchiveOpened(h.archive, &error));
    EXPECT_EQ(error, "dimension preparation failed");
    EXPECT_TRUE(h.launch.mountedAtPreparation);
    EXPECT_EQ(h.launch.disables, 1);
    EXPECT_FALSE(h.launch.mounted);
    EXPECT_EQ(h.backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::None);
    EXPECT_EQ(h.launch.entries, 0);
}

TEST(GameRuntimeReplayBackendDimensionTest, LauncherLosingReadinessBeforeEntryRollsBackMountedPacks) {
    NativePackBackend h;
    std::string       error;
    ASSERT_TRUE(h.backend.onArchiveOpened(h.archive, &error)) << error;
    ASSERT_TRUE(h.launch.mounted);
    ASSERT_EQ(h.backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Loaded);

    h.launch.ready = false;
    EXPECT_FALSE(h.backend.enterReplayWorld({}, &error));
    EXPECT_EQ(error, "replay world launcher not ready");
    EXPECT_EQ(h.launch.entries, 0);
    EXPECT_EQ(h.launch.disables, 1);
    EXPECT_FALSE(h.launch.mounted);
    EXPECT_EQ(h.backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::None);
}

TEST(GameRuntimeReplayBackendDimensionTest, NoPendingByDefault) {
    JoinedBackend harness;
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 0u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    EXPECT_TRUE(harness.backend.capabilities().supportsDimensionChange);
}

class RetryDaylightRuntime final : public ports::IGameRuntime {
public:
    std::vector<bool> attempts;

    ports::PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(format::PersistentBlockUpdates const& batch) override {
        return {.dropped = static_cast<uint32_t>(batch.entries.size())};
    }
    bool applyPersistentItemUpdateOnGameThread(format::PersistentItemUpdateEntry const&) override { return false; }
    void applyWorldTimeAsync(int32_t, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        if (complete) complete(true);
    }
    void
    pinWeatherAsync(float, float, float, bool, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        if (complete) complete(true);
    }
    bool mountReplayResourcePacks(std::filesystem::path const&) override { return false; }
    bool unmountReplayResourcePacks() override { return true; }
    bool playMemorySound(ports::RuntimeMemorySoundRequest const&) override { return false; }
    void clearMemorySoundCache() override {}

    void
    setDaylightCycleStoppedAsync(bool stopped, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        attempts.push_back(stopped);
        complete(attempts.size() > 1);
    }

    ports::IDimensionRuntime&    dimensionRuntime() noexcept override { return dimension; }
    ports::RuntimeCapabilities   capabilities() const noexcept override { return {}; }
    uint64_t                     worldSessionId() const noexcept override { return 1; }
    ports::ActiveWorldIdentity   activeWorldIdentity() const override { return {worldSessionId(), {}, {}, false}; }
    ports::LocalIdentitySnapshot readLocalIdentity() const override { return {}; }
    bool                         isInWorld() const noexcept override { return true; }
    bool                         isInServer() const noexcept override { return false; }
    bool                         isLeaveWorldDone() const noexcept override { return true; }
    std::filesystem::path        worldsRootPath() const override { return {}; }
    ports::LivePose              readLivePose() const override { return {}; }
    std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }
    bool                                    isOnGameThread() const noexcept override { return true; }
    std::string                             topScreenName() const override { return {}; }
    bool                                    popTopScreenIfExpected(std::string_view) override { return false; }
    bool                                    setContainerKeepOpen(bool) override { return true; }
    uint64_t                                containerKeepOpenOverrides() const noexcept override { return 0; }
    bool                                    hasEntity(int64_t) const override { return false; }
    bool                                    hasBlockEntity(int32_t, int32_t, int32_t) const override { return false; }
    std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const&, ports::RuntimeVec3 const&) const override {
        return {};
    }
    void                     applyCameraOverride(float, float, float, float, float, float) override {}
    void                     clearCameraOverride() override {}
    void                     setThirdPerson(bool) override {}
    void                     setSimulationPaused(bool) override {}
    void                     setLevelSimPaused(bool) override {}
    void                     setSimulationTimeScale(float) override {}
    void                     setHudHidden(bool) override {}
    void                     launchWorldAsync(std::string, ReplayWorldSpec, LaunchWorldCallback) override {}
    void                     cancelPendingWorldLaunch() override {}
    void                     requestLeaveWorldAsync() override {}
    void                     deleteWorldAsync(std::string, std::filesystem::path) override {}
    void                     setInboundPacketObserver(InboundPacketObserver) override {}
    void                     setPacketCaptureEnabled(bool) override {}
    void                     setReplayIsolation(bool, bool, bool) override {}
    void                     enqueueGameThread(GameThreadTask task) override { task(); }
    bool                     injectPacketOnGameThread(uint16_t, std::string_view) override { return true; }
    uint64_t                 subChunkRequestCount() const noexcept override { return 0; }
    std::vector<std::string> takePendingSubChunkRequests() override { return {}; }
    void                     setWorldEnvActive(bool) override {}
    void                     publishWorldTimeState(int, bool, float) override {}
    void                     publishWorldTimeOverride(std::optional<double>) override {}
    void                     publishWeatherOverride(ReplayWeatherMode) override {}
    void                     setSolidSky(bool, uint32_t) override {}
    void                     setEntityVisibility(EntityVisibilityState const&) override {}
    void                     clearEntityVisibility() override {}
    void                     clearReplayParticles() override {}
    void                     ageReplayParticles() override {}
    void                     setExportTimelineActive(bool) override {}

private:
    FakeGameRuntime dimension;
};

format::ByteBuffer lockedStartGame() {
    format::ByteBuffer buf;
    buf.writeVarInt64(-1);
    buf.writeUnsignedVarInt64(1);
    buf.writeVarInt(1);
    for (int i = 0; i < 5; ++i) buf.writeFloat(0.0f); // Position and rotation.
    buf.writeUnsignedInt64(1);
    buf.writeByte(0);
    buf.writeByte(0);
    buf.writeString("minecraft:plains");
    buf.writeVarInt(0);
    buf.writeVarInt(1);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(2);
    buf.writeVarInt(0);
    buf.writeVarInt(64);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeVarInt(0);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeBool(false);
    buf.writeVarInt(1261); // Day cycle stop time.
    buf.writeUnsignedVarInt(0);
    buf.writeBool(false);
    buf.writeString("");
    buf.writeFloat(0.0f);
    buf.writeFloat(0.0f);
    buf.writeUnsignedVarInt(0); // No game rule overrides.
    return buf;
}

TEST(GameRuntimeReplayBackendDimensionTest, FailedStartGameDaylightStopRetriesOnNextEnforce) {
    FakePlatformHost         host;
    ScopedFakePlatformHost   scopedHost(host);
    RetryDaylightRuntime     runtime;
    GameRuntimeReplayBackend backend(runtime);
    backend.applyConfigurationPacket(protocol::PacketIds::StartGame, lockedStartGame().view());
    ASSERT_EQ(runtime.attempts, (std::vector<bool>{true}));
    backend.enforceReplayWorldTime();
    EXPECT_EQ(runtime.attempts, (std::vector<bool>{true, true}));
    backend.enforceReplayWorldTime();
    EXPECT_EQ(runtime.attempts.size(), 2u);
}

TEST(GameRuntimeReplayBackendDimensionTest, CameraRollAndParticleCapabilitiesTrackRuntimeIndependently) {
    JoinedBackend harness;
    for (bool cameraRoll : {true, false}) {
        harness.runtime.caps.cameraRoll    = cameraRoll;
        harness.runtime.caps.hideParticles = !cameraRoll;
        auto const caps                    = harness.backend.capabilities();
        EXPECT_EQ(caps.supportsCameraRoll, cameraRoll);
        EXPECT_EQ(caps.supportsHideParticles, !cameraRoll);
    }
}

TEST(GameRuntimeReplayBackendDimensionTest, QueuedSetTimeReappliesLockOnlyAfterItsBatchCompletes) {
    JoinedBackend harness;
    harness.backend.setTimeOfDayOverride(6000.0);
    for (size_t i = 0; i < ReplayPacketStreamer::kDefaultMaxNormalBatch; ++i) {
        harness.backend.applyGamePacket(protocol::PacketIds::UpdateBlock, "ahead");
    }
    format::ByteBuffer time;
    time.writeVarInt(9000);
    harness.backend.applyGamePacket(protocol::PacketIds::SetTime, time.view());
    harness.backend.enforceReplayWorldTime();
    auto const writesBeforeDispatch = harness.runtime.appliedWorldTimes.size();
    ASSERT_GT(writesBeforeDispatch, 0u);
    harness.poll();
    ASSERT_EQ(harness.backend.streamer().pendingNormalCount(), 1u);
    EXPECT_EQ(harness.runtime.appliedWorldTimes.size(), writesBeforeDispatch);
    harness.poll();
    ASSERT_FALSE(harness.runtime.injectedPackets.empty());
    EXPECT_EQ(harness.runtime.injectedPackets.back().first, protocol::PacketIds::SetTime);
    EXPECT_EQ(harness.runtime.appliedWorldTimes.size(), writesBeforeDispatch + 1);
    EXPECT_EQ(harness.runtime.appliedWorldTimes.back(), 6000);
}

TEST(GameRuntimeReplayBackendDimensionTest, DimensionChangeMarksPending) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);

    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 1);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 1u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_EQ(harness.runtime.teleportRequests.front().targetDimensionId, 1);
    EXPECT_FALSE(harness.runtime.suppressServerSubTick);
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplayBackendDimensionTest, SeekDrainWithoutFreezeWaitsForDimensionSettlement) {
    JoinedBackend harness;
    harness.runtime.caps.seekFreeze = false;
    auto& backend                   = harness.backend;
    ASSERT_FALSE(backend.capabilities().supportsSeekFreeze);
    backend.onSeekRequested(80, false, false);
    backend.beginDimensionChange(1);
    backend.onSeekFinished(80, false);
    ASSERT_TRUE(backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(backend.isSeekDrainPending());
    EXPECT_FALSE(backend.isReplaySettled());

    harness.runtime.dimensionSnapshot.localDimensionId = 1;
    harness.poll();
    EXPECT_TRUE(backend.isSeekDrainPending());
    EXPECT_FALSE(backend.isReplaySettled());
    harness.poll();
    EXPECT_FALSE(backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(backend.isSeekDrainPending());
    EXPECT_TRUE(backend.isReplaySettled());
}

TEST(GameRuntimeReplayBackendDimensionTest, ChangeDimensionPacketMarksPendingWithoutInject) {
    JoinedBackend harness;
    harness.backend.applyGamePacket(protocol::PacketIds::ChangeDimension, encodeChangeDimension(2));

    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 2);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_EQ(harness.runtime.teleportRequests.front().targetDimensionId, 2);
    harness.poll();
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplayBackendDimensionTest, ChangeDimensionUsesPacketPositionAndGatesOrdinaryPackets) {
    JoinedBackend      harness;
    format::ByteBuffer packet;
    packet.writeVarInt(2);
    packet.writeFloat(-12.5f);
    packet.writeFloat(72.0f);
    packet.writeFloat(8.25f);
    harness.backend.applyGamePacket(protocol::PacketIds::ChangeDimension, packet.view());
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    auto const& request = harness.runtime.teleportRequests.front();
    EXPECT_EQ(request.targetDimensionId, 2);
    ASSERT_TRUE(request.targetPose.has_value());
    EXPECT_EQ(request.targetPose->x, -12.5f);
    EXPECT_EQ(request.targetPose->y, 72.0f);
    EXPECT_EQ(request.targetPose->z, 8.25f);

    harness.backend.applyGamePacket(protocol::PacketIds::UpdateBlock, "pending");
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
    harness.runtime.dimensionSnapshot.localDimensionId = 2;
    harness.poll();
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(harness.runtime.injectedPackets.empty());
    harness.backend.applyGamePacket(protocol::PacketIds::UpdateBlock, "resumed");
    harness.poll();
    ASSERT_EQ(harness.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(harness.runtime.injectedPackets.front().second, "resumed");
}

TEST(GameRuntimeReplayBackendDimensionTest, ShouldInterruptCurrentTickTracksDimensionPendingAndFailures) {
    {
        JoinedBackend h;
        EXPECT_FALSE(h.backend.shouldInterruptCurrentTick());
        h.backend.beginDimensionChange(1);
        EXPECT_TRUE(h.backend.shouldInterruptCurrentTick());
        h.runtime.dimensionSnapshot.localDimensionId = 1;
        h.poll();
        h.poll();
        EXPECT_FALSE(h.backend.shouldInterruptCurrentTick());
        h.runtime.teleportResult = ports::DimensionTeleportStatus::Failed;
        h.backend.beginDimensionChange(2);
        ASSERT_TRUE(h.backend.dimensionTransitionFailed());
        EXPECT_TRUE(h.backend.shouldInterruptCurrentTick());
    }
    JoinedBackend h;
    h.backend.onSessionFailure("boom");
    EXPECT_TRUE(h.backend.shouldInterruptCurrentTick());
}

TEST(GameRuntimeReplayBackendDimensionTest, SessionFailureAndDimensionFailureSetWorldFailedAndLeave) {
    {
        JoinedBackend h;
        EXPECT_FALSE(h.backend.worldState().failed);
        h.runtime.teleportResult = ports::DimensionTeleportStatus::Failed;
        h.backend.beginDimensionChange(1);
        EXPECT_TRUE(h.backend.worldState().failed);
    }
    JoinedBackend h;
    ASSERT_TRUE(h.backend.worldState().joined);
    h.backend.onSessionFailure("boom");
    EXPECT_TRUE(h.backend.worldState().failed);
    EXPECT_FALSE(h.backend.worldState().joined);
}

TEST(GameRuntimeReplayBackendDimensionTest, LifecycleResetClearsSessionFailureBeforeLivePlayback) {
    JoinedBackend h;
    h.backend.onSessionFailure("failed replay");
    ASSERT_TRUE(h.backend.worldState().failed);
    ASSERT_TRUE(h.backend.shouldInterruptCurrentTick());

    // Live sessions reset the lifecycle without entering a new replay world.
    h.backend.resetWorldLifecycle();
    EXPECT_FALSE(h.backend.worldState().failed);
    EXPECT_FALSE(h.backend.shouldInterruptCurrentTick());
}

TEST(GameRuntimeReplayBackendDimensionTest, SinglePointReplayIsolationTracksLifecycleAndDimensionTransitions) {
    FakePlatformHost         host;
    ScopedFakePlatformHost   scopedHost(host);
    FakeGameRuntime          runtime;
    GameRuntimeReplayBackend backend(runtime);
    runtime.caps.worldLaunch = true;
    runtime.worldsRoot       = "memory/worlds";
    runtime.inWorld          = false;
    auto expectIsolation     = [&](bool active, bool joined, bool suppressSubTick) {
        EXPECT_EQ(runtime.replayIsolationActive, active);
        EXPECT_EQ(runtime.replayWorldJoined, joined);
        EXPECT_EQ(runtime.suppressServerSubTick, suppressSubTick);
    };
    ASSERT_TRUE(backend.enterReplayWorld({}, nullptr));
    expectIsolation(true, false, false);
    runtime.inWorld = true;
    backend.tickWorldLifecycle(0.25f);
    backend.tickWorldLifecycle(0.25f);
    expectIsolation(true, true, true);
    backend.beginDimensionChange(1);
    expectIsolation(true, true, false);
    runtime.dimensionSnapshot.localDimensionId = 1;
    backend.tickWorldLifecycle(0.05f);
    backend.tickWorldLifecycle(0.05f);
    expectIsolation(true, true, true);
    backend.leaveReplayWorld();
    expectIsolation(false, false, false);
}

TEST(GameRuntimeReplayBackendDimensionTest, MismatchOrUnavailableClientInterruptsSettling) {
    JoinedBackend harness;
    auto&         snapshot = harness.runtime.dimensionSnapshot;
    harness.backend.beginDimensionChange(1);
    harness.poll();
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);

    snapshot.localDimensionId = 1;
    harness.poll();
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);
    snapshot.clientAvailable = false;
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
}

TEST(GameRuntimeReplayBackendDimensionTest, CompletesAfterTwoMatchingPollsEvenWithLoadingScreen) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);
    harness.runtime.dimensionSnapshot.localDimensionId     = 1;
    harness.runtime.dimensionSnapshot.loadingScreenVisible = true;

    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);

    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    EXPECT_EQ(harness.backend.dimensionTracker().completedGeneration(), 1u);
    EXPECT_FALSE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, UnknownDimensionDoesNotComplete) {
    JoinedBackend harness;
    harness.runtime.dimensionSnapshot.localDimensionId = -1;
    harness.backend.beginDimensionChange(1);

    for (int i = 0; i < 4; ++i) {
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
    harness.runtime.dimensionSnapshot.localDimensionId = -1;
    harness.backend.beginDimensionChange(1);
    harness.backend.setDimensionPollTime(kStart + 30s - 1ms);
    harness.poll();
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTransitionFailed());
    EXPECT_FALSE(harness.runtime.suppressServerSubTick);

    harness.backend.setDimensionPollTime(kStart + 30s);
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTracker().isPending());
    EXPECT_EQ(harness.backend.dimensionTracker().completedGeneration(), 0u);
    EXPECT_TRUE(harness.backend.dimensionTransitionFailed());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, NewChangeWhilePendingRestartsGeneration) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 1u);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    auto const previous = harness.runtime.teleportRequests.front().cancellation;
    EXPECT_FALSE(previous.isCancelled());

    harness.runtime.dimensionSnapshot.localDimensionId = 1;
    harness.poll();
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);

    // supersede() burns one generation, then beginTransition allocates the next (1 -> 3).
    harness.backend.beginDimensionChange(2);
    EXPECT_TRUE(previous.isCancelled());
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 2u);
    EXPECT_FALSE(harness.runtime.teleportRequests.back().cancellation.isCancelled());
    EXPECT_EQ(harness.runtime.teleportRequests.back().targetDimensionId, 2);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), 3u);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);
    ASSERT_TRUE(harness.backend.dimensionTracker().pendingDimensionId().has_value());
    EXPECT_EQ(*harness.backend.dimensionTracker().pendingDimensionId(), 2);
    auto const request = harness.backend.dimensionTracker().request();
    ASSERT_TRUE(request);
    EXPECT_EQ(request->generation, 3u);
}

TEST(GameRuntimeReplayBackendDimensionTest, SameDimensionSnapshotIsReadyWithoutTeleport) {
    JoinedBackend harness;
    EXPECT_EQ(harness.backend.prepareSnapshot(0, snapshotInDimension(0)), SnapshotPrepareResult::Ready);
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(harness.runtime.teleportRequests.empty());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, CrossDimensionSnapshotDefersWithRecordedPose) {
    JoinedBackend harness;
    auto const    ctx = snapshotInDimension(1);
    EXPECT_EQ(harness.backend.prepareSnapshot(1, ctx), SnapshotPrepareResult::Deferred);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.runtime.suppressServerSubTick);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    auto const& request = harness.runtime.teleportRequests.front();
    EXPECT_EQ(request.targetDimensionId, ctx.dimensionId);
    ASSERT_TRUE(request.targetPose.has_value());
    EXPECT_TRUE(request.targetPose->valid);
    EXPECT_EQ(request.targetPose->x, ctx.x);
    EXPECT_EQ(request.targetPose->y, ctx.y);
    EXPECT_EQ(request.targetPose->z, ctx.z);
    EXPECT_EQ(request.targetPose->yaw, ctx.yaw);
    EXPECT_EQ(request.targetPose->pitch, ctx.pitch);
    harness.runtime.dimensionSnapshot.localDimensionId = 1;
    harness.poll();
    harness.poll();
    EXPECT_EQ(harness.backend.prepareSnapshot(1, ctx), SnapshotPrepareResult::Ready);
    EXPECT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, ImmediateTeleportFailureFailsSnapshotAndRestoresIsolation) {
    JoinedBackend harness;
    harness.runtime.teleportResult = ports::DimensionTeleportStatus::Failed;
    EXPECT_EQ(harness.backend.prepareSnapshot(0, snapshotInDimension(1)), SnapshotPrepareResult::Failed);
    EXPECT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(harness.backend.dimensionTransitionFailed());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, DelayedTeleportFailureRestoresIsolationOnPoll) {
    JoinedBackend harness;
    harness.runtime.autoCompleteTeleport = false;
    harness.backend.beginDimensionChange(1);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_FALSE(harness.runtime.suppressServerSubTick);
    harness.runtime.completeTeleport(0, ports::DimensionTeleportStatus::Failed);
    harness.poll();
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(harness.backend.dimensionTransitionFailed());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, AckFallbackAtOneSecondAllowsTwoStablePolls) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);
    harness.runtime.dimensionSnapshot.localDimensionId = 1;
    harness.runtime.dimensionSnapshot.waitingForAck    = true;
    harness.backend.setDimensionPollTime(kStart + 999ms);
    harness.poll();
    EXPECT_EQ(harness.runtime.ackCalls, 0);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 0);

    harness.backend.setDimensionPollTime(kStart + 1s);
    harness.poll();
    EXPECT_EQ(harness.runtime.ackCalls, 1);
    EXPECT_EQ(harness.backend.dimensionTracker().settledUpdates(), 1);
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.runtime.suppressServerSubTick);

    harness.poll();
    EXPECT_EQ(harness.runtime.ackCalls, 1);
    EXPECT_FALSE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_FALSE(harness.backend.dimensionTransitionFailed());
    EXPECT_TRUE(harness.runtime.suppressServerSubTick);
}

TEST(GameRuntimeReplayBackendDimensionTest, SameTargetWhilePendingDoesNotRestart) {
    JoinedBackend harness;
    harness.backend.beginDimensionChange(1);
    auto const generation = harness.backend.dimensionTracker().generation();

    harness.backend.beginDimensionChange(1);
    EXPECT_EQ(harness.backend.prepareSnapshot(0, snapshotInDimension(1)), SnapshotPrepareResult::Deferred);
    ASSERT_EQ(harness.runtime.teleportRequests.size(), 1u);
    EXPECT_FALSE(harness.runtime.teleportRequests.front().cancellation.isCancelled());
    EXPECT_TRUE(harness.backend.worldState().dimensionTransitionPending);
    EXPECT_EQ(harness.backend.dimensionTracker().generation(), generation);
}

} // namespace
} // namespace playback::core::replay
