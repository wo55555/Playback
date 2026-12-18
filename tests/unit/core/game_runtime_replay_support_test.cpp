#include "fakes/FakeGame.h"
#include "playback/audio/PreviewAudio.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayScreenPreviewState.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PacketCodec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_zip_archive.h"
#include "testing/playback_archive_writer.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::testing {
namespace {

class MinimalGameRuntime final : public ports::IGameRuntime {
public:
    [[nodiscard]] ports::RuntimeCapabilities              capabilities() const noexcept override { return {}; }
    [[nodiscard]] uint64_t                                worldSessionId() const noexcept override { return 0; }
    [[nodiscard]] ports::ActiveWorldIdentity              activeWorldIdentity() const override { return {}; }
    [[nodiscard]] ports::LocalIdentitySnapshot            readLocalIdentity() const override { return {}; }
    [[nodiscard]] bool                                    isInWorld() const noexcept override { return false; }
    [[nodiscard]] bool                                    isInServer() const noexcept override { return false; }
    [[nodiscard]] bool                                    isLeaveWorldDone() const noexcept override { return true; }
    [[nodiscard]] std::filesystem::path                   worldsRootPath() const override { return {}; }
    [[nodiscard]] ports::LivePose                         readLivePose() const override { return {}; }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override { return {}; }
    [[nodiscard]] bool                                    isOnGameThread() const noexcept override { return false; }
    std::string                                           topScreenName() const override { return {}; }
    bool     popTopScreenIfExpected(std::string_view) override { return false; }
    bool     setContainerKeepOpen(bool) override { return true; }
    uint64_t containerKeepOpenOverrides() const noexcept override { return 0; }
    bool     hasEntity(int64_t) const override { return false; }
    bool     hasBlockEntity(int32_t, int32_t, int32_t) const override { return false; }
    [[nodiscard]] std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const&, ports::RuntimeVec3 const&) const override {
        return std::nullopt;
    }

    void applyCameraOverride(float, float, float, float, float, float) override {}
    void clearCameraOverride() override {}
    void setThirdPerson(bool) override {}
    void setSimulationPaused(bool) override {}
    void setLevelSimPaused(bool) override {}
    void setSimulationTimeScale(float) override {}
    void setHudHidden(bool) override {}

    void launchWorldAsync(std::string, core::replay::ReplayWorldSpec, LaunchWorldCallback) override {}
    void cancelPendingWorldLaunch() override {}
    void requestLeaveWorldAsync() override {}
    void deleteWorldAsync(std::string, std::filesystem::path) override {}

    void                   setInboundPacketObserver(InboundPacketObserver) override {}
    void                   setPacketCaptureEnabled(bool) override {}
    void                   setReplayIsolation(bool, bool, bool) override {}
    void                   enqueueGameThread(GameThreadTask) override {}
    [[nodiscard]] bool     injectPacketOnGameThread(uint16_t, std::string_view) override { return false; }
    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return 0; }
    ports::PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) override {
        return {.dropped = static_cast<uint32_t>(batch.entries.size())};
    }
    bool applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const&) override {
        return false;
    }
    void applyWorldTimeAsync(int32_t, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        if (complete) complete(false);
    }
    void
    pinWeatherAsync(float, float, float, bool, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        if (complete) complete(false);
    }
    void setDaylightCycleStoppedAsync(bool, EnvApplyCallback complete, ports::WorldWriteGuard const& = {}) override {
        if (complete) complete(false);
    }
    bool mountReplayResourcePacks(std::filesystem::path const&) override { return false; }
    bool unmountReplayResourcePacks() override { return true; }
    bool playMemorySound(ports::RuntimeMemorySoundRequest const&) override { return false; }
    void clearMemorySoundCache() override {}
    [[nodiscard]] std::vector<std::string>  takePendingSubChunkRequests() override { return {}; }
    void                                    setWorldEnvActive(bool) override {}
    void                                    publishWorldTimeState(int, bool, float) override {}
    void                                    publishWorldTimeOverride(std::optional<double>) override {}
    void                                    publishWeatherOverride(core::replay::ReplayWeatherMode) override {}
    void                                    setSolidSky(bool, uint32_t) override {}
    void                                    setEntityVisibility(core::replay::EntityVisibilityState const&) override {}
    void                                    clearEntityVisibility() override {}
    void                                    clearReplayParticles() override {}
    void                                    ageReplayParticles() override {}
    void                                    setExportTimelineActive(bool) override {}
    [[nodiscard]] ports::IDimensionRuntime& dimensionRuntime() noexcept override { return mDimensionRuntime; }

private:
    struct MinimalDimensionRuntime final : ports::IDimensionRuntime {
        void requestDimensionTeleport(ports::DimensionTeleportRequest request, Completion completion) override {
            completion({request.generation, ports::DimensionTeleportStatus::Failed});
        }
        [[nodiscard]] ports::DimensionTransitionSnapshot readDimensionTransitionSnapshot() const noexcept override {
            return {};
        }
        [[nodiscard]] bool sendDimensionChangeAck() override { return false; }
    } mDimensionRuntime;
};

struct PublishedTimeState {
    int   recordedTicks{0};
    bool  daylightRunning{false};
    float partialTick{0.0f};
};

class RecordingWorldEnvRuntime final : public ports::IGameRuntime {
public:
    std::vector<std::filesystem::path> mountedReplayFiles;
    int                                unmountCalls{0};
    bool                               mountReplayResourcePacksResult{true};

    bool mountReplayResourcePacks(std::filesystem::path const& replayFile) override {
        mountedReplayFiles.push_back(replayFile);
        return mountReplayResourcePacksResult;
    }
    bool unmountReplayResourcePacks() override {
        ++unmountCalls;
        return base.unmountReplayResourcePacks();
    }

    [[nodiscard]] ports::RuntimeCapabilities capabilities() const noexcept override { return base.capabilities(); }
    [[nodiscard]] uint64_t                   worldSessionId() const noexcept override { return base.worldSessionId(); }
    [[nodiscard]] ports::ActiveWorldIdentity activeWorldIdentity() const override { return base.activeWorldIdentity(); }
    [[nodiscard]] ports::LocalIdentitySnapshot readLocalIdentity() const override { return base.readLocalIdentity(); }
    [[nodiscard]] bool                         isInWorld() const noexcept override { return base.isInWorld(); }
    [[nodiscard]] bool                         isInServer() const noexcept override { return base.isInServer(); }
    [[nodiscard]] bool                  isLeaveWorldDone() const noexcept override { return base.isLeaveWorldDone(); }
    [[nodiscard]] std::filesystem::path worldsRootPath() const override { return base.worldsRootPath(); }
    [[nodiscard]] ports::LivePose       readLivePose() const override { return base.readLivePose(); }
    [[nodiscard]] std::vector<ports::WorldEntitySnapshot> queryWorldEntities() const override {
        return base.queryWorldEntities();
    }
    [[nodiscard]] bool isOnGameThread() const noexcept override { return base.isOnGameThread(); }
    std::string        topScreenName() const override { return base.topScreenName(); }
    bool popTopScreenIfExpected(std::string_view expected) override { return base.popTopScreenIfExpected(expected); }
    bool setContainerKeepOpen(bool enabled) override { return base.setContainerKeepOpen(enabled); }
    uint64_t containerKeepOpenOverrides() const noexcept override { return base.containerKeepOpenOverrides(); }
    bool     hasEntity(int64_t id) const override { return base.hasEntity(id); }
    bool     hasBlockEntity(int32_t x, int32_t y, int32_t z) const override { return base.hasBlockEntity(x, y, z); }
    [[nodiscard]] std::optional<ports::RuntimeVec3>
    clipCameraRay(ports::RuntimeVec3 const& anchor, ports::RuntimeVec3 const& target) const override {
        return base.clipCameraRay(anchor, target);
    }

    void applyCameraOverride(float x, float y, float z, float yaw, float pitch, float fov) override {
        base.applyCameraOverride(x, y, z, yaw, pitch, fov);
    }
    void clearCameraOverride() override { base.clearCameraOverride(); }
    void setThirdPerson(bool enabled) override { base.setThirdPerson(enabled); }
    void setSimulationPaused(bool paused) override { base.setSimulationPaused(paused); }
    void setLevelSimPaused(bool paused) override { base.setLevelSimPaused(paused); }
    void setSimulationTimeScale(float speed) override { base.setSimulationTimeScale(speed); }
    void setHudHidden(bool hidden) override { base.setHudHidden(hidden); }

    void
    launchWorldAsync(std::string levelId, core::replay::ReplayWorldSpec spec, LaunchWorldCallback onResult) override {
        if (deferLaunch) {
            pendingLaunchCallbacks.push_back(std::move(onResult));
            base.launchWorldAsync(std::move(levelId), std::move(spec), {});
            return;
        }
        base.launchWorldAsync(std::move(levelId), std::move(spec), std::move(onResult));
    }
    void requestLeaveWorldAsync() override { base.requestLeaveWorldAsync(); }
    void deleteWorldAsync(std::string levelId, std::filesystem::path root) override {
        base.deleteWorldAsync(std::move(levelId), std::move(root));
    }
    void cancelPendingWorldLaunch() override { base.cancelPendingWorldLaunch(); }

    void setInboundPacketObserver(InboundPacketObserver observer) override {
        base.setInboundPacketObserver(std::move(observer));
    }
    void setPacketCaptureEnabled(bool active) override { base.setPacketCaptureEnabled(active); }
    void setReplayIsolation(bool active, bool worldJoined, bool suppressSubTick) override {
        base.setReplayIsolation(active, worldJoined, suppressSubTick);
    }
    void               enqueueGameThread(GameThreadTask task) override { base.enqueueGameThread(std::move(task)); }
    [[nodiscard]] bool injectPacketOnGameThread(uint16_t packetId, std::string_view payload) override {
        return base.injectPacketOnGameThread(packetId, payload);
    }
    [[nodiscard]] uint64_t subChunkRequestCount() const noexcept override { return base.subChunkRequestCount(); }
    [[nodiscard]] std::vector<std::string> takePendingSubChunkRequests() override {
        return base.takePendingSubChunkRequests();
    }

    ports::PersistentBlockApplyResult
    applyPersistentBlockUpdatesOnGameThread(core::format::PersistentBlockUpdates const& batch) override {
        return base.applyPersistentBlockUpdatesOnGameThread(batch);
    }
    bool applyPersistentItemUpdateOnGameThread(core::format::PersistentItemUpdateEntry const& entry) override {
        return base.applyPersistentItemUpdateOnGameThread(entry);
    }
    void
    applyWorldTimeAsync(int32_t ticks, EnvApplyCallback complete, ports::WorldWriteGuard const& guard = {}) override {
        base.applyWorldTimeAsync(ticks, std::move(complete), guard);
    }
    void pinWeatherAsync(
        float                         rain,
        float                         lightning,
        float                         fog,
        bool                          writeFog,
        EnvApplyCallback              complete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        base.pinWeatherAsync(rain, lightning, fog, writeFog, std::move(complete), guard);
    }
    void setDaylightCycleStoppedAsync(
        bool                          stopped,
        EnvApplyCallback              complete,
        ports::WorldWriteGuard const& guard = {}
    ) override {
        base.setDaylightCycleStoppedAsync(stopped, std::move(complete), guard);
    }

    void setWorldEnvActive(bool active) override { worldEnvActiveCalls.push_back(active); }
    void publishWorldTimeState(int recordedTicks, bool daylightRunning, float partialTick) override {
        publishedTimeStates.push_back(PublishedTimeState{recordedTicks, daylightRunning, partialTick});
    }
    void publishWorldTimeOverride(std::optional<double> ticks) override { publishedTimeOverrides.push_back(ticks); }
    void publishWeatherOverride(core::replay::ReplayWeatherMode mode) override {
        publishedWeatherOverrides.push_back(mode);
    }
    void setSolidSky(bool enabled, uint32_t color) override { base.setSolidSky(enabled, color); }
    void setEntityVisibility(core::replay::EntityVisibilityState const& state) override {
        base.setEntityVisibility(state);
    }
    void clearEntityVisibility() override { base.clearEntityVisibility(); }
    void clearReplayParticles() override { base.clearReplayParticles(); }
    void ageReplayParticles() override { ++ageReplayParticlesCalls; }
    void setExportTimelineActive(bool active) override { base.setExportTimelineActive(active); }

    [[nodiscard]] ports::IDimensionRuntime& dimensionRuntime() noexcept override { return base.dimensionRuntime(); }

    bool playMemorySound(ports::RuntimeMemorySoundRequest const& request) override {
        memorySounds.push_back(request);
        return true;
    }
    void clearMemorySoundCache() override { ++memoryCacheClears; }

    std::vector<ports::RuntimeMemorySoundRequest> memorySounds;
    int                                           memoryCacheClears{0};
    int                                           ageReplayParticlesCalls{0};
    bool                                          deferLaunch{false};
    std::vector<LaunchWorldCallback>              pendingLaunchCallbacks;
    fakes::FakeGameRuntime                        base;
    std::vector<bool>                             worldEnvActiveCalls;
    std::vector<PublishedTimeState>               publishedTimeStates;
    std::vector<std::optional<double>>            publishedTimeOverrides;
    std::vector<core::replay::ReplayWeatherMode>  publishedWeatherOverrides;
};

std::string encodeSetTimePayload(int32_t ticks) {
    core::format::ByteBuffer buf;
    buf.writeVarInt(ticks);
    return std::string(buf.view());
}

TEST(GameRuntimeReplaySupportTest, MinimalDimensionRuntimeSnapshotDefaultsToUnknown) {
    MinimalGameRuntime runtime;
    auto const         snapshot = runtime.dimensionRuntime().readDimensionTransitionSnapshot();
    EXPECT_EQ(snapshot.localDimensionId, -1);
    EXPECT_FALSE(snapshot.playerAvailable);
    EXPECT_FALSE(snapshot.clientAvailable);
    EXPECT_FALSE(snapshot.waitingForAck);
    EXPECT_FALSE(snapshot.loadingScreenVisible);
    EXPECT_FALSE(snapshot.readyToRender);
}

TEST(GameRuntimeReplaySupportTest, FakeRecordsWorldTimeWeatherAndVisualEnvironmentCalls) {
    fakes::FakeGameRuntime runtime;
    runtime.applyWorldTimeAsync(0, {});
    runtime.applyWorldTimeAsync(18000, {});
    runtime.pinWeatherAsync(0.75f, 1.0f, 0.25f, true, {});
    runtime.setDaylightCycleStoppedAsync(true, {});
    runtime.setWorldEnvActive(true);
    runtime.publishWorldTimeState(12000, true, 0.25f);
    runtime.publishWorldTimeOverride(6000.0);
    runtime.publishWeatherOverride(core::replay::ReplayWeatherMode::Rain);
    runtime.setSolidSky(true, 0xFF112233u);
    core::replay::EntityVisibilityState visibility;
    visibility.hidePlayers = true;
    visibility.hiddenUniqueIds.insert(42);
    runtime.setEntityVisibility(visibility);
    runtime.clearEntityVisibility();
    runtime.clearReplayParticles();
    runtime.setExportTimelineActive(true);

    ASSERT_EQ(runtime.appliedWorldTimes.size(), 2u);
    EXPECT_EQ(runtime.appliedWorldTimes[0], 0);
    EXPECT_EQ(runtime.appliedWorldTimes[1], 18000);
    ASSERT_TRUE(runtime.pinnedWeather.has_value());
    EXPECT_FLOAT_EQ(std::get<0>(*runtime.pinnedWeather), 0.75f);
    EXPECT_FLOAT_EQ(std::get<1>(*runtime.pinnedWeather), 1.0f);
    EXPECT_FLOAT_EQ(std::get<2>(*runtime.pinnedWeather), 0.25f);
    EXPECT_EQ(runtime.daylightStoppedCalls, (std::vector<bool>{true}));
    EXPECT_EQ(runtime.worldEnvActiveCalls, (std::vector<bool>{true}));
    ASSERT_EQ(runtime.publishedWorldTimeStates.size(), 1u);
    EXPECT_EQ(runtime.publishedWorldTimeStates[0].recordedTicks, 12000);
    EXPECT_TRUE(runtime.publishedWorldTimeStates[0].daylightRunning);
    EXPECT_FLOAT_EQ(runtime.publishedWorldTimeStates[0].partialTick, 0.25f);
    ASSERT_EQ(runtime.publishedWorldTimeOverrides.size(), 1u);
    ASSERT_TRUE(runtime.publishedWorldTimeOverrides[0].has_value());
    EXPECT_DOUBLE_EQ(*runtime.publishedWorldTimeOverrides[0], 6000.0);
    EXPECT_EQ(
        runtime.publishedWeatherOverrides,
        (std::vector<core::replay::ReplayWeatherMode>{core::replay::ReplayWeatherMode::Rain})
    );
    ASSERT_EQ(runtime.solidSkyCalls.size(), 1u);
    EXPECT_TRUE(runtime.solidSkyCalls[0].enabled);
    EXPECT_EQ(runtime.solidSkyCalls[0].color, 0xFF112233u);
    ASSERT_EQ(runtime.entityVisibilityCalls.size(), 1u);
    EXPECT_TRUE(runtime.entityVisibilityCalls[0].hidePlayers);
    EXPECT_TRUE(runtime.entityVisibilityCalls[0].hiddenUniqueIds.contains(42));
    EXPECT_EQ(runtime.clearEntityVisibilityCalls, 1);
    EXPECT_EQ(runtime.clearReplayParticlesCalls, 1);
    EXPECT_EQ(runtime.exportTimelineActiveCalls, (std::vector<bool>{true}));
}

TEST(GameRuntimeReplaySupportTest, FakeForwardsConfiguredDimensionTransitionSnapshot) {
    fakes::FakeGameRuntime runtime;
    auto const             initial = runtime.dimensionRuntime().readDimensionTransitionSnapshot();
    EXPECT_EQ(initial.localDimensionId, 0);
    EXPECT_TRUE(initial.playerAvailable);
    EXPECT_TRUE(initial.clientAvailable);
    EXPECT_FALSE(initial.waitingForAck);
    EXPECT_FALSE(initial.loadingScreenVisible);
    EXPECT_TRUE(initial.readyToRender);

    runtime.dimensionSnapshot.localDimensionId     = 2;
    runtime.dimensionSnapshot.waitingForAck        = true;
    runtime.dimensionSnapshot.loadingScreenVisible = true;
    runtime.dimensionSnapshot.readyToRender        = false;
    auto const updated                             = runtime.dimensionRuntime().readDimensionTransitionSnapshot();
    EXPECT_EQ(updated.localDimensionId, 2);
    EXPECT_TRUE(updated.waitingForAck);
    EXPECT_TRUE(updated.loadingScreenVisible);
    EXPECT_FALSE(updated.readyToRender);
}

namespace Packets = core::protocol::PacketIds;
using Gate        = ports::MutationGateStatus;
using Preview     = core::replay::ReplayScreenPreviewState;

std::string containerOpen(int64_t entity = -1, int8_t type = 0, uint8_t id = 5) {
    core::format::ByteBuffer buf;
    buf.writeByte(id);
    buf.writeByte(static_cast<uint8_t>(type));
    buf.writeVarInt(-2);
    buf.writeVarInt(64);
    buf.writeVarInt(7);
    buf.writeVarInt64(entity);
    return std::string(buf.view());
}

struct RuntimeReplay {
    fakes::FakePlatformHost                host;
    fakes::ScopedFakePlatformHost          scopedHost{host};
    fakes::FakeGameRuntime                 runtime;
    core::replay::GameRuntimeReplayBackend backend{runtime};

    RuntimeReplay() {
        host.gameVersion                           = "1.26.60";
        runtime.worldsRoot                         = "memory/worlds";
        runtime.inWorld                            = false;
        runtime.dimensionSnapshot.localDimensionId = 0;
        runtime.onGameThread                       = true;
        runtime.caps.worldLaunch                   = true;
        runtime.caps.screenPreview                 = true;
        runtime.caps.seekFreeze                    = true;
        runtime.caps.blockRaycast                  = true;
    }

    void join() {
        ASSERT_TRUE(backend.enterReplayWorld({}, nullptr));
        runtime.inWorld = true;
        backend.tickWorldLifecycle(0.25f);
        backend.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(backend.worldState().joined);
        backend.setFollowingRecorder(true);
        runtime.containerKeepOpenHistory.clear();
    }

    void joinPersistent(
        core::format::ReplayCompatibilityMode mode                  = core::format::ReplayCompatibilityMode::Upgrade,
        bool                                  usingPersistentChunks = true
    ) {
        runtime.caps.packetReplay     = true;
        runtime.caps.persistentBlocks = true;
        runtime.caps.persistentItems  = true;
        ports::ReplayArchiveContext context;
        context.meta.storageVersion      = 1;
        context.compatibilityReport.mode = mode;
        context.usingPersistentChunks    = usingPersistentChunks;
        EXPECT_TRUE(backend.onArchiveOpened(context));
        join();
    }

    void openChest() {
        runtime.knownBlockEntities.emplace(-2, 64, 7);
        backend.applyGamePacket(Packets::ContainerOpen, containerOpen());
        runtime.topScreen = "small_chest_screen";
        EXPECT_EQ(runtime.containerKeepOpenHistory, std::vector<bool>{true});
    }

    void expectClosed() const {
        ASSERT_EQ(runtime.injectedPackets.size(), 2u);
        EXPECT_EQ(runtime.injectedPackets.back().first, Packets::ContainerClose);
        EXPECT_EQ(runtime.injectedPackets.back().second, ports::packetCodec().encodeContainerClose(5, 0, true));
        EXPECT_EQ(runtime.poppedScreens, std::vector<std::string>{"small_chest_screen"});
        ASSERT_FALSE(runtime.containerKeepOpenHistory.empty());
        EXPECT_FALSE(runtime.containerKeepOpenHistory.back());
    }
};

TEST(GameRuntimeReplaySupportTest, RuntimeCapabilitiesIndependentlyControlReplayFeatures) {
    RuntimeReplay h;
    for (int mask = 0; mask < 8; ++mask) {
        auto& caps         = h.runtime.caps;
        caps.seekFreeze    = (mask & 1) != 0;
        caps.screenPreview = (mask & 2) != 0;
        caps.blockRaycast  = (mask & 4) != 0;
        auto const replay  = h.backend.capabilities();
        EXPECT_EQ(replay.supportsSeekFreeze, caps.seekFreeze);
        EXPECT_EQ(replay.supportsScreenPreview, caps.screenPreview);
        EXPECT_EQ(replay.supportsBlockRaycast, caps.blockRaycast);
    }
}

TEST(GameRuntimeReplaySupportTest, PersistentChunksRequirePacketsBlocksAndItems) {
    RuntimeReplay h;
    for (int mask = 0; mask < 8; ++mask) {
        auto& caps            = h.runtime.caps;
        caps.packetReplay     = (mask & 1) != 0;
        caps.persistentBlocks = (mask & 2) != 0;
        caps.persistentItems  = (mask & 4) != 0;
        EXPECT_EQ(h.backend.capabilities().supportsPersistentChunks, mask == 7);
    }
}

TEST(GameRuntimeReplaySupportTest, CrossVersionSuppressesRawBlockEdits) {
    for (bool useColumns : {true, false}) {
        RuntimeReplay h;
        h.joinPersistent(core::format::ReplayCompatibilityMode::Downgrade, useColumns);
        for (auto id : {Packets::UpdateBlock, Packets::UpdateBlockSynced, Packets::UpdateSubChunkBlocks}) {
            h.backend.applyGamePacket(id, "raw");
        }
        h.backend.tickWorldLifecycle(0.05f);
        EXPECT_TRUE(h.runtime.injectedPackets.empty());
        EXPECT_TRUE(h.backend.isReplaySettled());
    }
}

TEST(GameRuntimeReplaySupportTest, DisabledPersistentColumnsStillAllowCrossVersionBlockUpdates) {
    RuntimeReplay h;
    h.joinPersistent(core::format::ReplayCompatibilityMode::Upgrade, false);
    h.backend.applyPersistentChunk(core::format::encodePersistentChunkColumn({.biomesAndBorders = "bio"}));
    h.backend.applyPersistentChunk("invalid");
    h.backend.applyPersistentBlockUpdate({.x = 7});
    h.backend.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    ASSERT_EQ(h.runtime.appliedPersistentBlockBatches.size(), 1u);
    core::format::ReplayCompatibilityReport report;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 0u);
}

TEST(GameRuntimeReplaySupportTest, UnknownPersistentDimensionUsesLiveWorldOrCountsDrops) {
    RuntimeReplay h;
    h.joinPersistent();
    h.runtime.dimensionSnapshot.localDimensionId = -1;
    core::format::PersistentChunkColumn column{.dimensionId = -1, .biomesAndBorders = "bio"};
    auto const                          payload = core::format::encodePersistentChunkColumn(column);
    h.backend.applyPersistentChunk(payload);
    h.backend.applyPersistentBlockUpdates({
        -1,
        {{.x = 1}, {.x = 2}}
    });
    h.backend.applyPersistentItemUpdate({.actorUniqueId = 3});
    h.backend.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    EXPECT_TRUE(h.runtime.appliedPersistentBlockBatches.empty());
    EXPECT_TRUE(h.runtime.appliedPersistentItemUpdates.empty());
    core::format::ReplayCompatibilityReport report;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 1u);
    EXPECT_EQ(report.droppedBlocks, 2u);
    EXPECT_EQ(report.droppedItems, 1u);

    h.runtime.dimensionSnapshot.localDimensionId = 2;
    h.backend.applyPersistentChunk(payload);
    h.backend.applyPersistentBlockUpdate({.x = 4});
    h.backend.tickWorldLifecycle(0.05f);
    column.dimensionId  = 2;
    auto const expected = ports::packetCodec().encodePersistentChunkPackets(column);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, expected.levelChunkPayload);
    ASSERT_EQ(h.runtime.appliedPersistentBlockBatches.size(), 1u);
    EXPECT_EQ(h.runtime.appliedPersistentBlockBatches.front().dimensionId, 2);
}

TEST(GameRuntimeReplaySupportTest, TransitionRejectsPersistentWritesDespitePreviousLiveDimension) {
    RuntimeReplay h;
    h.joinPersistent();
    h.backend.beginDimensionChange(1);
    ASSERT_TRUE(h.backend.worldState().dimensionTransitionPending);
    h.backend.applyPersistentBlockUpdate({.x = 1});
    h.backend.applyPersistentItemUpdate({.actorUniqueId = 2});
    h.backend.applyPersistentChunk(
        core::format::encodePersistentChunkColumn({.dimensionId = -1, .biomesAndBorders = "bio"})
    );
    h.runtime.dimensionSnapshot.localDimensionId = 1;
    h.backend.tickWorldLifecycle(0.05f);
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_FALSE(h.backend.worldState().dimensionTransitionPending);
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    EXPECT_TRUE(h.runtime.appliedPersistentBlockBatches.empty());
    EXPECT_TRUE(h.runtime.appliedPersistentItemUpdates.empty());
    core::format::ReplayCompatibilityReport report;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 1u);
    EXPECT_EQ(report.droppedBlocks, 1u);
    EXPECT_EQ(report.droppedItems, 1u);
}

TEST(GameRuntimeReplaySupportTest, PersistentChunkUsesTargetVersionAndCountsInvalidFrames) {
    core::format::PersistentChunkColumn const column{
        .chunkX           = -3,
        .chunkZ           = 7,
        .minimumSubChunkY = -4,
        .biomesAndBorders = "bio",
        .subChunks        = {{.offsetY = 2, .serializedSubChunk = "data"}},
    };
    RuntimeReplay h;
    h.joinPersistent();
    h.backend.applyPersistentChunk(core::format::encodePersistentChunkColumn(column));
    h.backend.applyPersistentChunk("invalid");
    h.backend.tickWorldLifecycle(0.05f);

    auto const  expected = ports::packetCodec().encodePersistentChunkPackets(column);
    auto const& packets  = h.runtime.injectedPackets;
    ASSERT_EQ(packets.size(), 2u);
    EXPECT_EQ(packets[0].first, Packets::FullChunkData);
    EXPECT_EQ(packets[0].second, expected.levelChunkPayload);
    EXPECT_EQ(packets[1].first, Packets::SubChunkPacket);
    EXPECT_EQ(packets[1].second, expected.subChunkPayload);
    core::format::ReplayCompatibilityReport report;
    report.droppedFrames = 3;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 4u);
}

TEST(GameRuntimeReplaySupportTest, PersistentUpdatesFollowChunkAndEntityDispatchInRecordedOrder) {
    RuntimeReplay h;
    h.joinPersistent();
    auto& runtime                    = h.runtime;
    runtime.autoRunGameThreadTasks   = false;
    runtime.persistentBlockDropCount = 1;
    runtime.persistentItemResult     = false;
    core::format::PersistentBlockUpdates const batch{
        2,
        {{1, 2, 3, 0, "a"}, {4, 5, 6, 1, "b"}}
    };
    core::format::PersistentBlockUpdateEntry const single{7, 8, 9, 0, "c"};
    core::format::PersistentItemUpdateEntry const  item{.actorUniqueId = 42, .actorRuntimeId = 17, .itemNbt = "d"};
    h.backend.applyGamePacket(Packets::FullChunkData, "chunk");
    h.backend.applyGamePacket(Packets::AddActor, "actor");
    h.backend.applyPersistentBlockUpdates(batch);
    h.backend.applyPersistentItemUpdate(item);
    h.backend.applyPersistentBlockUpdate(single);
    h.backend.onTickAdvanced(1, false);
    EXPECT_TRUE(runtime.pendingGameThreadTasks.empty());
    EXPECT_FALSE(h.backend.isReplaySettled());

    h.backend.tickWorldLifecycle(0.05f);
    // The packet batch is still in flight even though the streamer's input queue is empty.
    ASSERT_EQ(runtime.pendingGameThreadTasks.size(), 1u);
    EXPECT_FALSE(h.backend.isReplaySettled());
    runtime.drainGameThreadTasks();
    ASSERT_EQ(runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(runtime.injectedPackets[0].first, Packets::FullChunkData);
    EXPECT_EQ(runtime.injectedPackets[1].first, Packets::AddActor);
    EXPECT_TRUE(runtime.persistentCallOrder.empty());
    EXPECT_FALSE(h.backend.isReplaySettled());

    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_FALSE(runtime.pendingGameThreadTasks.empty());
    EXPECT_FALSE(h.backend.isReplaySettled());
    runtime.drainGameThreadTasks();
    EXPECT_TRUE(h.backend.isReplaySettled());
    EXPECT_EQ(runtime.persistentCallOrder, (std::vector<std::string>{"blocks", "item", "blocks"}));
    ASSERT_EQ(runtime.appliedPersistentBlockBatches.size(), 2u);
    EXPECT_TRUE(runtime.appliedPersistentBlockBatches[0] == batch);
    EXPECT_TRUE((runtime.appliedPersistentBlockBatches[1] == core::format::PersistentBlockUpdates{0, {single}}));
    ASSERT_EQ(runtime.appliedPersistentItemUpdates.size(), 1u);
    EXPECT_TRUE(runtime.appliedPersistentItemUpdates[0] == item);
    core::format::ReplayCompatibilityReport report;
    report.droppedBlocks = 4;
    report.droppedItems  = 7;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedBlocks, 6u);
    EXPECT_EQ(report.droppedItems, 8u);
}

TEST(GameRuntimeReplaySupportTest, DiscardedPacketBatchReleasesStreamerInFlightCount) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = true;
    h.join();
    h.runtime.autoRunGameThreadTasks = false;
    h.backend.applyGamePacket(Packets::FullChunkData, "chunk");
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_FALSE(h.runtime.pendingGameThreadTasks.empty());
    ASSERT_FALSE(h.backend.streamer().isSettled());
    h.runtime.discardGameThreadTasks();
    EXPECT_TRUE(h.backend.streamer().isSettled());
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
}

TEST(GameRuntimeReplaySupportTest, DiscardedPersistentBatchReleasesBackendInFlightCount) {
    RuntimeReplay h;
    h.joinPersistent();
    h.runtime.autoRunGameThreadTasks = false;
    h.backend.applyPersistentBlockUpdate({.x = 1});
    h.backend.applyPersistentItemUpdate({.actorUniqueId = 2});
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_FALSE(h.runtime.pendingGameThreadTasks.empty());
    ASSERT_FALSE(h.backend.isReplaySettled());
    h.runtime.discardGameThreadTasks();
    EXPECT_TRUE(h.backend.isReplaySettled());
    EXPECT_TRUE(h.runtime.persistentCallOrder.empty());
}

TEST(GameRuntimeReplaySupportTest, ReplayResetsInvalidatePostedAndPendingPersistentUpdates) {
    enum class Reset { Snapshot, Clear, Leave };
    for (auto reset : {Reset::Snapshot, Reset::Clear, Reset::Leave}) {
        RuntimeReplay h;
        h.joinPersistent();
        h.runtime.autoRunGameThreadTasks = false;
        h.backend.applyPersistentBlockUpdate({.x = 1});
        h.backend.applyPersistentItemUpdate({.actorUniqueId = 2});
        EXPECT_FALSE(h.backend.isReplaySettled());
        h.backend.tickWorldLifecycle(0.05f);
        ASSERT_FALSE(h.runtime.pendingGameThreadTasks.empty());
        h.backend.applyPersistentBlockUpdate({.x = 3});
        h.backend.applyPersistentItemUpdate({.actorUniqueId = 4});
        switch (reset) {
        case Reset::Snapshot:
            h.backend.beginSnapshot(0, {});
            h.backend.endSnapshot(0);
            break;
        case Reset::Clear:
            h.backend.clearPendingDispatches();
            break;
        case Reset::Leave:
            h.backend.leaveReplayWorld();
            break;
        }
        h.runtime.drainGameThreadTasks();
        if (reset != Reset::Leave) h.backend.tickWorldLifecycle(0.05f);
        h.runtime.drainGameThreadTasks();
        EXPECT_TRUE(h.runtime.appliedPersistentBlockBatches.empty());
        EXPECT_TRUE(h.runtime.appliedPersistentItemUpdates.empty());
        EXPECT_TRUE(h.backend.isReplaySettled());
    }
}

TEST(GameRuntimeReplaySupportTest, SameProtocolIgnoresPersistentDataAndForwardsRawBlockEdits) {
    RuntimeReplay h;
    h.joinPersistent(core::format::ReplayCompatibilityMode::SameProtocol);
    h.backend.applyPersistentChunk(core::format::encodePersistentChunkColumn({.biomesAndBorders = "bio"}));
    h.backend.applyPersistentBlockUpdates({0, {{.x = 1}}});
    h.backend.applyPersistentBlockUpdate({.x = 2});
    h.backend.applyPersistentItemUpdate({.actorUniqueId = 3});
    EXPECT_TRUE(h.backend.isReplaySettled());
    h.backend.applyGamePacket(Packets::UpdateBlock, "raw");
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::UpdateBlock);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, "raw");
    EXPECT_TRUE(h.runtime.persistentCallOrder.empty());
}

TEST(GameRuntimeReplaySupportTest, RespawnRefreshesFallbackUuidWithoutOverridingPlayerListOrRecorder) {
    RuntimeReplay                      h;
    core::replay::ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    ports::MinimalAddPlayerSpec player{};
    player.uuid       = {1, 2, 3, 4};
    player.name       = "Alice";
    auto const choice = core::protocol::formatUuidString(player.uuid);
    auto       inject = [&](uint16_t id, std::string_view payload, bool local = false) {
        streamer.pushExternalPacket(id, payload, false, local, false);
        streamer.dispatchInjectBatch(h.runtime, true);
        h.runtime.drainGameThreadTasks();
    };
    auto spawn = [&](uint64_t runtimeId, bool local = false) {
        player.runtimeId = runtimeId;
        player.uniqueId  = static_cast<int64_t>(runtimeId);
        inject(Packets::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(player), local);
    };
    spawn(5001);
    ASSERT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{5001});
    inject(Packets::RemoveActor, ports::packetCodec().encodeRemoveActor(5001));
    EXPECT_FALSE(streamer.resolveSubjectRawId(choice).has_value());
    EXPECT_FALSE(streamer.entityRoster().resolveRuntimeId(5001).has_value());
    spawn(5002);
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{5002});
    EXPECT_EQ(streamer.entityRoster().resolveRuntimeId(5002), std::optional<uint64_t>{5002});

    core::format::ByteBuffer list;
    list.writeUnsignedVarInt(1);
    list.writeByte(1);
    list.writeByte(0);
    list.write(player.uuid.data(), player.uuid.size());
    list.writeVarInt64(2001);
    list.writeString(player.name);
    inject(Packets::PlayerList, list.view());
    ASSERT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{2001});
    inject(Packets::RemoveActor, ports::packetCodec().encodeRemoveActor(2001));
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{2001});
    spawn(5003);
    EXPECT_EQ(streamer.entityRoster().resolveRuntimeId(2001), std::optional<uint64_t>{5003});
    spawn(core::protocol::kRecordedPlayerRuntimeId, true);
    inject(Packets::PlayerList, list.view());
    spawn(5004);
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{core::protocol::kRecordedPlayerUniqueId});
    EXPECT_EQ(
        streamer.entityRoster().resolveRuntimeId(core::protocol::kRecordedPlayerUniqueId),
        std::optional<uint64_t>{core::protocol::kRecordedPlayerRuntimeId}
    );
}

TEST(GameRuntimeReplaySupportTest, CreateLocalPlayerRejectsInvalidPayloadsAndDeduplicatesPerSnapshot) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = true;
    h.join();
    auto const player = ports::packetCodec().encodeMinimalAddPlayer({.name = "Recorder"});
    auto const other  = ports::packetCodec().encodeMinimalAddPlayer({.name = "Duplicate"});
    h.backend.beginSnapshot(0, {});
    h.backend.applyLocalPlayerPayload({});
    h.backend.applyLocalPlayerPayload(player.substr(0, 16));
    h.backend.applyLocalPlayerPayload(player);
    h.backend.applyLocalPlayerPayload(other);
    h.backend.endSnapshot(0);
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::AddPlayer);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, player);

    h.backend.beginSnapshot(1, {});
    h.backend.applyLocalPlayerPayload(player);
    h.backend.endSnapshot(1);
    h.backend.tickWorldLifecycle(0.05f);
    int players = 0;
    for (auto const& [id, payload] : h.runtime.injectedPackets) {
        if (id != Packets::AddPlayer) continue;
        EXPECT_EQ(payload, player);
        ++players;
    }
    EXPECT_EQ(players, 2);
    core::format::ReplayCompatibilityReport report;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, 3u);
}

TEST(GameRuntimeReplaySupportTest, SeekDrainSurvivesBulkAndSnapshotUntilDispatchOrClear) {
    RuntimeReplay h;
    h.join();
    auto& backend = h.backend;
    EXPECT_FALSE(backend.isSeekDrainPending());
    backend.setBulkSeekMode(true);
    EXPECT_TRUE(backend.isSeekDrainPending());
    backend.applyGamePacket(Packets::FullChunkData, "bulk");
    backend.setBulkSeekMode(false);
    ASSERT_FALSE(backend.isReplaySettled());
    EXPECT_TRUE(backend.isSeekDrainPending());
    backend.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(backend.isReplaySettled());
    EXPECT_FALSE(backend.isSeekDrainPending());

    backend.beginSnapshot(0, {});
    EXPECT_TRUE(backend.isSeekDrainPending());
    backend.applyGamePacket(Packets::FullChunkData, "snapshot");
    backend.endSnapshot(0);
    ASSERT_FALSE(backend.isReplaySettled());
    EXPECT_TRUE(backend.isSeekDrainPending());
    backend.clearPendingDispatches();
    EXPECT_FALSE(backend.isSeekDrainPending());
    backend.tickWorldLifecycle(0.05f); // Finish phase one after discarding the snapshot queue.
    EXPECT_TRUE(backend.isReplaySettled());
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, "bulk");
    h.runtime.caps.seekFreeze = false;
    backend.setBulkSeekMode(true);
    EXPECT_TRUE(backend.isSeekDrainPending());
    backend.clearPendingDispatches();
    EXPECT_FALSE(backend.isSeekDrainPending());
}

TEST(GameRuntimeReplaySupportTest, RaycastRequiresJoinedStableWorldAndNondegenerateRay) {
    using core::model::Vec3;
    RuntimeReplay h;
    Vec3 const    anchor{1, 2, 3}, target{7, 8, 9};
    int           calls     = 0;
    h.runtime.raycastClipFn = [&](auto const& from, auto const& to) {
        ++calls;
        EXPECT_EQ(from.x, anchor.x);
        EXPECT_EQ(to.z, target.z);
        return ports::RuntimeVec3{4, 5, 6};
    };
    auto expectTarget = [&](Vec3 const& from) {
        auto const point = h.backend.clipCameraRay(from, target);
        EXPECT_EQ(point.x, target.x);
        EXPECT_EQ(point.y, target.y);
        EXPECT_EQ(point.z, target.z);
    };
    expectTarget(anchor);
    h.join();
    h.runtime.caps.blockRaycast = false;
    expectTarget(anchor);
    h.runtime.caps.blockRaycast = true;
    expectTarget(target);
    EXPECT_EQ(calls, 0);
    auto const clipped = h.backend.clipCameraRay(anchor, target);
    EXPECT_EQ(clipped.x, 4);
    EXPECT_EQ(clipped.y, 5);
    EXPECT_EQ(clipped.z, 6);
    h.backend.beginDimensionChange(1);
    ASSERT_TRUE(h.backend.worldState().dimensionTransitionPending);
    expectTarget(anchor);
    EXPECT_EQ(calls, 1);
}

TEST(GameRuntimeReplaySupportTest, KeepOpenFailureRollsBackInjectedContainerWithoutActivatingPreview) {
    RuntimeReplay h;
    h.join();
    h.runtime.containerKeepOpenResult = false;
    h.runtime.knownBlockEntities.emplace(-2, 64, 7);
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen());
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ContainerOpen);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::ContainerClose);
    EXPECT_EQ(h.runtime.injectedPackets.back().second, ports::packetCodec().encodeContainerClose(5, 0, true));
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{true, false}));

    h.backend.setFollowingRecorder(false);
    EXPECT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory.size(), 2u);
    EXPECT_FALSE(h.backend.isWaitingForScreenClose());
}

TEST(GameRuntimeReplaySupportTest, ContainerChecksInventoryEntityAndBlockBeforeOpening) {
    for (bool entity : {false, true}) {
        RuntimeReplay h;
        h.join();
        h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen(-1, -1));
        auto const payload = containerOpen(entity ? 42 : -1);
        h.backend.applyGamePacket(Packets::ContainerOpen, payload);
        EXPECT_TRUE(h.runtime.injectedPackets.empty());
        EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
        if (entity) h.runtime.knownEntities.insert(42);
        else h.runtime.knownBlockEntities.emplace(-2, 64, 7);
        h.backend.applyGamePacket(Packets::ContainerOpen, payload);
        ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
        EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ContainerOpen);
        EXPECT_EQ(h.runtime.injectedPackets.front().second, payload);
        EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
        h.runtime.topScreen = "small_chest_screen";
        h.backend.applyGamePacket(Packets::ContainerClose, ports::packetCodec().encodeContainerClose(5, 0, false));
        h.expectClosed();
    }
}

TEST(GameRuntimeReplaySupportTest, DeferredEntityProbePublishesBeforeInjectionAndFollowEndCloses) {
    RuntimeReplay h;
    h.join();
    h.runtime.onGameThread           = false;
    h.runtime.autoRunGameThreadTasks = false;
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen(42));
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    h.runtime.knownEntities.insert(42);
    h.runtime.drainGameThreadTasks();
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    h.runtime.drainGameThreadTasks();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, containerOpen(42));
    h.runtime.topScreen = "small_chest_screen";
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
    h.backend.setFollowingRecorder(false);
    h.runtime.drainGameThreadTasks();
    h.expectClosed();
}

TEST(GameRuntimeReplaySupportTest, PendingPreviewCommitsOnlyAfterNativeInjectionSucceeds) {
    RuntimeReplay h;
    h.join();
    h.runtime.autoRunGameThreadTasks = false;
    auto const payload               = containerOpen(-1, 1);
    h.backend.applyGamePacket(Packets::ContainerOpen, payload);
    h.backend.onTickAdvanced(1, false);
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());

    h.runtime.drainGameThreadTasks();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, payload);
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
    h.backend.setFollowingRecorder(false);
    h.runtime.drainGameThreadTasks();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::ContainerClose);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{true, false}));
}

TEST(GameRuntimeReplaySupportTest, RejectedPreviewAllowsRetryWithoutClosingFailedOpen) {
    RuntimeReplay h;
    h.join();
    h.runtime.autoRunGameThreadTasks = false;
    h.runtime.injectPacketResult     = false;
    auto const payload               = containerOpen(-1, 1);
    h.backend.applyGamePacket(Packets::ContainerOpen, payload);
    h.runtime.drainGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u); // The fake records rejected attempts too.
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());

    h.runtime.injectPacketResult = true;
    h.backend.onTickAdvanced(1, false);
    h.backend.afterReplayTickAdvanced(false);
    h.runtime.drainGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::ContainerOpen);
    EXPECT_EQ(h.runtime.injectedPackets.back().second, payload);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
}

TEST(GameRuntimeReplaySupportTest, RecordedCloseInvalidatesPendingPreviewBeforeNextOpen) {
    RuntimeReplay h;
    h.join();
    h.runtime.autoRunGameThreadTasks = false;
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen(-1, 1));
    h.backend.applyGamePacket(Packets::ContainerClose, ports::packetCodec().encodeContainerClose(5, 1, true));
    auto const next = containerOpen(-1, 1, 6);
    h.backend.applyGamePacket(Packets::ContainerOpen, next);
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
    h.runtime.drainGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ContainerOpen);
    EXPECT_EQ(h.runtime.injectedPackets.front().second, next);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
}

TEST(GameRuntimeReplaySupportTest, ReplacementPreviewClosesPredecessorBeforeOpeningNewContainer) {
    RuntimeReplay h;
    h.join();
    h.openChest();
    h.runtime.autoRunGameThreadTasks = false;
    auto const next                  = containerOpen(-1, 1, 6);
    h.backend.applyGamePacket(Packets::ContainerOpen, next);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{true, false}));
    h.runtime.drainGameThreadTasks();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 3u);
    EXPECT_EQ(h.runtime.injectedPackets[1].first, Packets::ContainerClose);
    EXPECT_EQ(h.runtime.injectedPackets[1].second, ports::packetCodec().encodeContainerClose(5, 0, true));
    EXPECT_EQ(h.runtime.injectedPackets[2].first, Packets::ContainerOpen);
    EXPECT_EQ(h.runtime.injectedPackets[2].second, next);
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{true, false, true}));
}

TEST(GameRuntimeReplaySupportTest, DiscardedScreenProbeAllowsRetryOnNextTick) {
    RuntimeReplay h;
    h.join();
    h.runtime.onGameThread           = false;
    h.runtime.autoRunGameThreadTasks = false;
    h.runtime.knownEntities.insert(42);
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen(42));
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    h.runtime.discardGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_TRUE(h.runtime.pendingGameThreadTasks.empty());
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
    EXPECT_TRUE(h.runtime.injectedPackets.empty());

    // At the next tick the recorded screen is eligible again. A stale probe would block this retry.
    h.backend.onTickAdvanced(1, false);
    h.backend.afterReplayTickAdvanced(false);
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    h.runtime.drainGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    h.runtime.drainGameThreadTasks();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ContainerOpen);
}

TEST(GameRuntimeReplaySupportTest, RecordedCloseCancelsDeferredBlockProbe) {
    RuntimeReplay h;
    h.join();
    h.runtime.onGameThread           = false;
    h.runtime.autoRunGameThreadTasks = false;
    h.runtime.knownBlockEntities.emplace(-2, 64, 7);
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen());
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    h.backend.applyGamePacket(Packets::ContainerClose, ports::packetCodec().encodeContainerClose(5, 0, true));
    h.runtime.drainGameThreadTasks();
    h.backend.afterReplayTickAdvanced(false);
    h.runtime.drainGameThreadTasks();
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    EXPECT_TRUE(h.runtime.containerKeepOpenHistory.empty());
}

TEST(GameRuntimeReplaySupportTest, LeavingReplayClosesActiveContainer) {
    RuntimeReplay h;
    h.join();
    h.openChest();
    h.backend.leaveReplayWorld();
    h.expectClosed();
}

TEST(GameRuntimeReplaySupportTest, TradeRefreshUpdatesActiveScreenInPlace) {
    RuntimeReplay h;
    h.join();
    h.runtime.knownEntities.insert(42);
    core::format::ByteBuffer trade;
    trade.writeByte(3);
    trade.writeByte(15);
    trade.writeVarInt(0);
    trade.writeVarInt(1);
    trade.writeVarInt64(42);
    trade.writeVarInt64(99);
    h.backend.applyGamePacket(Packets::UpdateTrade, trade.view());
    h.runtime.topScreen = "trade_screen";
    trade.writeByte(10);
    h.backend.applyGamePacket(Packets::UpdateTrade, trade.view());
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::UpdateTrade);
    EXPECT_EQ(h.runtime.injectedPackets.back().second, trade.view());
    EXPECT_TRUE(h.runtime.poppedScreens.empty());
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
}

TEST(GameRuntimeReplaySupportTest, ModalFormClosesWithEmptyClientboundCloseScreen) {
    RuntimeReplay h;
    h.join();
    h.backend.applyGamePacket(Packets::ShowModalForm, "form");
    h.backend.setFollowingRecorder(false);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ShowModalForm);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::ClientboundCloseScreen);
    EXPECT_TRUE(h.runtime.injectedPackets.back().second.empty());
}

TEST(GameRuntimeReplaySupportTest, MatchingFastForwardPreservesPreviewButSnapshotWaitsForPop) {
    RuntimeReplay h;
    h.join();
    h.openChest();
    EXPECT_EQ(h.backend.prepareMutationForSeek(3, true), Gate::Ready);
    EXPECT_FALSE(h.backend.isWaitingForScreenClose());
    EXPECT_TRUE(h.runtime.poppedScreens.empty());
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
    EXPECT_EQ(h.backend.prepareMutationForSnapshot(), Gate::Wait);
    EXPECT_TRUE(h.backend.isWaitingForScreenClose());
    h.expectClosed();
    EXPECT_EQ(h.backend.prepareMutationForSnapshot(), Gate::Ready);
    EXPECT_FALSE(h.backend.isWaitingForScreenClose());
}

TEST(GameRuntimeReplaySupportTest, SeekGateBoundsWaitForUnresponsiveScreen) {
    RuntimeReplay h;
    h.join();
    h.openChest();
    h.runtime.delayScreenPop = true;
    for (int i = 0; i < Preview::kMaxCloseWaitTicks; ++i) {
        EXPECT_EQ(h.backend.prepareMutationForSeek(0, false), Gate::Wait);
        EXPECT_TRUE(h.backend.isWaitingForScreenClose());
    }
    EXPECT_FALSE(h.runtime.poppedScreens.empty());
    EXPECT_EQ(h.backend.prepareMutationForSeek(0, false), Gate::Ready);
    EXPECT_FALSE(h.backend.isWaitingForScreenClose());
    EXPECT_EQ(h.runtime.injectedPackets.size(), 2u);
}

TEST(GameRuntimeReplaySupportTest, ExportInitializationDefersRecordedPreviewUntilLanding) {
    RuntimeReplay h;
    h.join();
    h.runtime.knownBlockEntities.emplace(-2, 64, 7);
    h.backend.onExportTimeline(true);
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen());
    h.backend.onTickAdvanced(1, false);
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_TRUE(h.runtime.injectedPackets.empty());
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{false});
    h.backend.onExportInitFinished();
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::ContainerOpen);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{false, true}));
}

TEST(GameRuntimeReplaySupportTest, NativeCloseReleasesPreviewWithoutReopeningOrSendingClose) {
    RuntimeReplay h;
    h.join();
    h.openChest();
    h.runtime.topScreen = "hud_screen";
    h.backend.onTickAdvanced(1, false);
    for (int i = 1; i < Preview::kNativeCloseCheckMinTicks; ++i) h.backend.afterReplayTickAdvanced(false);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, std::vector<bool>{true});
    h.backend.afterReplayTickAdvanced(false);
    EXPECT_EQ(h.runtime.containerKeepOpenHistory, (std::vector<bool>{true, false}));
    h.backend.afterReplayTickAdvanced(false);
    h.backend.setFollowingRecorder(false);
    EXPECT_EQ(h.runtime.injectedPackets.size(), 1u);
}

struct ReplayGame {
    game::fake::ScopedFakeContext ctx;

    ReplayGame() {
        game::fake::setAllCapabilitiesAvailable(ctx, true);
        game::fake::setGameVersion(ctx, "1.26.60");
        game::fake::setRecordingInputs(ctx, {.protocolVersion = 944});
        game::fake::setStoragePaths(ctx, {.worldsRoot = "memory/worlds"});
        auto session            = game::client::sessionState(ctx);
        session.clientAvailable = true;
        session.leaveDone       = true;
        game::fake::setSessionState(ctx, session);
    }

    void join(core::replay::WorldDriver& driver) {
        auto const request = game::fake::replayState(ctx).launchRequest;
        ASSERT_TRUE(request);
        auto session = game::client::sessionState(ctx);
        ++session.guard.sessionId;
        session.inWorld         = true;
        session.leaveDone       = false;
        session.worldReady      = true;
        session.networkReady    = true;
        session.playerAvailable = true;
        session.levelId         = request->levelId;
        session.worldName       = request->worldName;
        game::fake::setSessionState(ctx, session);
        game::fake::setLaunchWorldStatus(ctx, {game::world::LaunchWorldOutcome::Ready, {}, session.levelId});
        driver.tickWorldLifecycle(0.25f);
        driver.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(driver.worldState().ready);
    }

    void enterArchive(core::replay::WorldDriver& driver, core::replay::ReplayArchiveDispatch const& dispatch) {
        core::replay::ReplayArchiveContext archive;
        archive.filePath              = dispatch.filePath();
        archive.meta                  = dispatch.meta();
        archive.compatibilityReport   = dispatch.compatibilityReport();
        archive.usingPersistentChunks = dispatch.usingPersistentChunks();
        archive.snapshotContexts      = dispatch.snapshotContexts();
        ASSERT_TRUE(driver.onArchiveOpened(archive));
        ASSERT_TRUE(driver.enterReplayWorld({}));
        join(driver);
    }

    std::vector<std::string> nativeChunkPayloads() const {
        std::vector<std::string> payloads;
        for (auto const& batch : game::fake::traceNativeChunks(ctx)) {
            for (auto const& packet : batch.packets) payloads.push_back(packet.payload);
        }
        return payloads;
    }
};

TEST(GameRuntimeReplaySupportTest, ClientTickRetriesInitialSnapshotAndPendingSeekAfterScreenClose) {
    ReplayGame                          h;
    fakes::FakeZipArchive               zip;
    fakes::ScopedFakeZipArchive         scopedZip(zip);
    core::format::PlaybackArchiveWriter writer;
    writer.begin({.displayName = "Gate", .gameVersion = "1.26.60", .protocolVersion = 944, .ticksPerChunk = 20}, {});
    writer.recordPacket(Packets::SetTime, encodeSetTimePayload(100));
    for (int i = 0; i < 8; ++i) writer.recordTick();
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(zip, "memory/gate.playback", &error)) << error;

    core::replay::ReplayEngine engine(*h.ctx);
    ASSERT_TRUE(engine.start("memory/gate.playback"));
    h.join(engine.driver());
    auto const tick = [&] {
        engine.onClientUpdate({});
        engine.onClientTick({});
    };
    game::fake::setScreenState(h.ctx, {true, false, "inventory_screen"});
    tick();
    EXPECT_TRUE(engine.isWaitingForScreenClose());
    EXPECT_TRUE(engine.driver().isReplaySettled());
    game::fake::setScreenState(h.ctx, {});
    tick();
    EXPECT_FALSE(engine.isWaitingForScreenClose());

    game::fake::setScreenState(h.ctx, {true, false, "trade_screen"});
    auto const applied = engine.getAppliedReplayTick();
    engine.requestSeek(5);
    tick();
    EXPECT_TRUE(engine.isWaitingForScreenClose());
    EXPECT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.getAppliedReplayTick(), applied);
    game::fake::setScreenState(h.ctx, {});
    for (int i = 0; i < 8 && engine.isSeekPending(); ++i) tick();
    EXPECT_FALSE(engine.isWaitingForScreenClose());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_EQ(engine.getAppliedReplayTick(), 5);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
}

TEST(GameRuntimeReplaySupportTest, MemoryAudioCapabilityTracksRuntime) {
    fakes::FakeGameRuntime                 runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    runtime.caps.memoryAudio = false;
    EXPECT_FALSE(backend.capabilities().supportsMemoryAudio);
    runtime.caps.memoryAudio = true;
    EXPECT_TRUE(backend.capabilities().supportsMemoryAudio);
}

TEST(GameRuntimeReplaySupportTest, MemorySoundForwardsPayloadAndAttenuatesFromRecorder) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio = true;
    runtime.base.livePose.valid   = true;
    runtime.base.worldEntities.push_back({.x = 17.0f, .y = runtime.base.livePose.y, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1, 0, 2};
    ports::ReplayMemorySoundEvent const    event{
           .soundName            = "voice",
           .contentHash          = 42,
           .minDistance          = 2.0f,
           .maxDistance          = 16.0f,
           .volume               = 0.8f,
           .pitch                = 1.25f,
           .useLegacyMaxDistance = true,
           .isTTS                = true,
           .blob                 = &blob,
    };
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    auto const& request = runtime.memorySounds.front();
    EXPECT_EQ(request.soundName, event.soundName);
    EXPECT_EQ(request.contentHash, event.contentHash);
    EXPECT_EQ(request.data, blob.data());
    EXPECT_EQ(request.size, blob.size());
    EXPECT_FALSE(request.is3D);
    EXPECT_EQ(request.minDistance, event.minDistance);
    EXPECT_EQ(request.maxDistance, event.maxDistance);
    EXPECT_NEAR(request.volume, 0.2f, 0.00001f);
    EXPECT_EQ(request.pitch, event.pitch);
    EXPECT_TRUE(request.useLegacyMaxDistance);
    EXPECT_TRUE(request.isTTS);

    backend.leaveReplayWorld();
    EXPECT_EQ(runtime.memoryCacheClears, 1);
}

TEST(GameRuntimeReplaySupportTest, MemorySoundSkipsBulkSeekAndSubthresholdEffectiveVolume) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio = true;
    runtime.base.livePose.valid   = true;
    runtime.base.worldEntities.push_back({.x = 17.0f, .y = runtime.base.livePose.y, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1};
    ports::ReplayMemorySoundEvent          event{.soundName = "voice", .blob = &blob};
    backend.setBulkSeekMode(true);
    backend.onMemorySound(event);
    EXPECT_TRUE(runtime.memorySounds.empty());
    backend.setBulkSeekMode(false);
    event.volume = 0.019f;
    backend.onMemorySound(event);
    EXPECT_TRUE(runtime.memorySounds.empty());
    event.volume = 0.02f;
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    EXPECT_EQ(runtime.memorySounds.front().volume, 0.005f);
}

TEST(GameRuntimeReplaySupportTest, EnterLeaveAndDestroyToggleWorldEnvActive) {
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.worldLaunch = false;
    runtime.base.worldsRoot       = "memory/worlds";
    runtime.base.inWorld          = false;

    core::replay::ReplayWorldSpec spec;
    spec.levelName = "world-env-lifecycle";

    {
        core::replay::GameRuntimeReplayBackend backend(runtime);
        std::string                            err;
        EXPECT_FALSE(backend.enterReplayWorld(spec, &err));
        EXPECT_TRUE(runtime.worldEnvActiveCalls.empty());

        runtime.base.inWorld = true;
        EXPECT_FALSE(backend.enterReplayWorld(spec, &err));
        runtime.base.caps.worldLaunch = true;
        runtime.base.worldsRoot.clear();
        EXPECT_FALSE(backend.enterReplayWorld(spec, &err));
        EXPECT_TRUE(runtime.worldEnvActiveCalls.empty());

        runtime.base.worldsRoot = "memory/worlds";
        runtime.base.inWorld    = false;
        ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
        EXPECT_EQ(runtime.worldEnvActiveCalls, std::vector<bool>{true});
        runtime.base.inWorld = true;
        backend.tickWorldLifecycle(0.25f);
        backend.tickWorldLifecycle(0.25f);
        ASSERT_TRUE(backend.worldState().joined);
        ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 1u);
        EXPECT_TRUE(runtime.worldEnvActiveCalls[0]);

        backend.leaveReplayWorld();
        ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 2u);
        EXPECT_FALSE(runtime.worldEnvActiveCalls[1]);
    }

    ASSERT_EQ(runtime.worldEnvActiveCalls.size(), 3u);
    EXPECT_FALSE(runtime.worldEnvActiveCalls[2]);
}

void joinWorldEnvReplay(
    RecordingWorldEnvRuntime&               runtime,
    core::replay::GameRuntimeReplayBackend& backend,
    std::string                             levelName
) {
    runtime.base.caps.worldLaunch = true;
    runtime.base.worldsRoot       = "memory/worlds";
    runtime.base.inWorld          = false;
    core::replay::ReplayWorldSpec spec;
    spec.levelName = std::move(levelName);
    std::string err;
    ASSERT_TRUE(backend.enterReplayWorld(spec, &err));
    runtime.base.inWorld = true;
    backend.tickWorldLifecycle(0.25f);
    backend.tickWorldLifecycle(0.25f);
    ASSERT_TRUE(backend.worldState().joined);
}

TEST(GameRuntimeReplaySupportTest, ReloadReplayResourcePacksMountsAndUnmountsViaRuntime) {
    fakes::FakePlatformHost       host;
    fakes::ScopedFakePlatformHost scopedHost(host);
    RecordingWorldEnvRuntime      runtime;
    runtime.base.caps.resourcePacks = true;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::filesystem::path const            replayFile = "memory/pack.playback";
    EXPECT_TRUE(backend.reloadReplayResourcePacks(replayFile));
    EXPECT_EQ(runtime.mountedReplayFiles, std::vector<std::filesystem::path>{replayFile});
    EXPECT_EQ(runtime.unmountCalls, 0);
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Loaded);
    EXPECT_TRUE(backend.reloadReplayResourcePacks({}));
    EXPECT_EQ(runtime.mountedReplayFiles.size(), 1u);
    EXPECT_EQ(runtime.unmountCalls, 1);
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::None);
}

TEST(GameRuntimeReplaySupportTest, UnmountReplayResourcePacksFailureReportsFailedStatus) {
    fakes::FakePlatformHost       host;
    fakes::ScopedFakePlatformHost scopedHost(host);
    RecordingWorldEnvRuntime      runtime;
    runtime.base.caps.resourcePacks = true;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    ASSERT_TRUE(backend.reloadReplayResourcePacks("memory/pack.playback"));

    runtime.base.unmountResult = false;
    std::string error;
    EXPECT_FALSE(backend.reloadReplayResourcePacks({}, &error));
    EXPECT_EQ(runtime.unmountCalls, 1);
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Failed);

    runtime.base.unmountResult = true;
    EXPECT_TRUE(backend.reloadReplayResourcePacks({}));
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::None);
}

TEST(GameRuntimeReplaySupportTest, WeatherOverrideForwardsWriteFogFalseAndPreservesFog) {
    fakes::FakePlatformHost                host;
    fakes::ScopedFakePlatformHost          scopedHost(host);
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    joinWorldEnvReplay(runtime, backend, "weather-no-fog");
    runtime.base.pinWeatherAsync(0.0f, 0.0f, 0.25f, true, {});
    ASSERT_TRUE(runtime.base.lastWriteFog);

    backend.setWeatherOverride(core::replay::ReplayWeatherMode::Thunder);
    backend.enforceReplayWorldTime();
    EXPECT_FALSE(runtime.base.lastWriteFog);
    ASSERT_TRUE(runtime.base.pinnedWeather.has_value());
    EXPECT_FLOAT_EQ(std::get<0>(*runtime.base.pinnedWeather), 1.0f);
    EXPECT_FLOAT_EQ(std::get<1>(*runtime.base.pinnedWeather), 1.0f);
    EXPECT_FLOAT_EQ(std::get<2>(*runtime.base.pinnedWeather), 0.25f);
}

TEST(GameRuntimeReplaySupportTest, OverridesAndSetTimeForwardVisualWorldEnvToRuntime) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    joinWorldEnvReplay(runtime, backend, "world-env-publish");

    backend.setTimeOfDayOverride(6000.5);
    ASSERT_FALSE(runtime.publishedTimeOverrides.empty());
    ASSERT_TRUE(runtime.publishedTimeOverrides.back().has_value());
    EXPECT_DOUBLE_EQ(*runtime.publishedTimeOverrides.back(), 6000.5);

    backend.setWeatherOverride(core::replay::ReplayWeatherMode::Thunder);
    ASSERT_FALSE(runtime.publishedWeatherOverrides.empty());
    EXPECT_EQ(runtime.publishedWeatherOverrides.back(), core::replay::ReplayWeatherMode::Thunder);

    backend.applyGamePacket(core::protocol::PacketIds::SetTime, encodeSetTimePayload(1000));
    backend.onTickAdvanced(1, /*bulkSeek=*/false);

    ASSERT_FALSE(runtime.publishedTimeStates.empty());
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_TRUE(runtime.publishedTimeStates.back().daylightRunning);
    EXPECT_FLOAT_EQ(runtime.publishedTimeStates.back().partialTick, 0.0f);

    ASSERT_FALSE(runtime.base.daylightStoppedCalls.empty());
    EXPECT_FALSE(runtime.base.daylightStoppedCalls.back());

    backend.setTimeOfDayOverride(std::nullopt);
    ASSERT_FALSE(runtime.publishedTimeOverrides.empty());
    EXPECT_FALSE(runtime.publishedTimeOverrides.back().has_value());

    backend.setWeatherOverride(core::replay::ReplayWeatherMode::Recorded);
    ASSERT_FALSE(runtime.publishedWeatherOverrides.empty());
    EXPECT_EQ(runtime.publishedWeatherOverrides.back(), core::replay::ReplayWeatherMode::Recorded);
}

TEST(GameRuntimeReplaySupportTest, PauseFreezesLevelAndHoldsRecordedWorldTime) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    joinWorldEnvReplay(runtime, backend, "level-sim-pause");
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, 0);

    backend.applyGamePacket(core::protocol::PacketIds::SetTime, encodeSetTimePayload(1000));
    backend.onTickAdvanced(1, /*bulkSeek=*/false);
    ASSERT_FALSE(runtime.publishedTimeStates.empty());
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_TRUE(runtime.publishedTimeStates.back().daylightRunning);

    backend.onPausedChanged(true);
    EXPECT_TRUE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, 1);
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_FALSE(runtime.publishedTimeStates.back().daylightRunning);
    EXPECT_FLOAT_EQ(runtime.publishedTimeStates.back().partialTick, 0.0f);

    backend.enforceReplayWorldTime();
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_FALSE(runtime.publishedTimeStates.back().daylightRunning);

    backend.onPausedChanged(false);
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, 2);
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1001);
    EXPECT_TRUE(runtime.publishedTimeStates.back().daylightRunning);
}

TEST(GameRuntimeReplaySupportTest, SeekClientTickAndLeaveDriveLevelSimPause) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    joinWorldEnvReplay(runtime, backend, "level-sim-seek");

    backend.onPausedChanged(true);
    EXPECT_TRUE(runtime.base.levelSimPaused);
    int const frozenCalls = runtime.base.setLevelSimPausedCalls;

    backend.onSeekRequested(12, false, false);
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 1);

    backend.onSeekFinished(12, false);
    EXPECT_TRUE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 2);

    backend.endClientTick(true);
    EXPECT_TRUE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 2);
    backend.endClientTick(false);
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 3);
    backend.endClientTick(false);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 3);
    backend.endClientTick(true);
    EXPECT_TRUE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 4);
    backend.endClientTick(true);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 4);

    backend.leaveReplayWorld();
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.setLevelSimPausedCalls, frozenCalls + 5);
}

TEST(GameRuntimeReplaySupportTest, EnforceReplayWorldTimeForwardsPartialTick) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    joinWorldEnvReplay(runtime, backend, "level-sim-partial");

    backend.applyGamePacket(core::protocol::PacketIds::SetTime, encodeSetTimePayload(1000));
    backend.enforceReplayWorldTime(0.35f);

    ASSERT_FALSE(runtime.publishedTimeStates.empty());
    EXPECT_EQ(runtime.publishedTimeStates.back().recordedTicks, 1000);
    EXPECT_TRUE(runtime.publishedTimeStates.back().daylightRunning);
    EXPECT_FLOAT_EQ(runtime.publishedTimeStates.back().partialTick, 0.35f);
}

TEST(GameRuntimeReplaySupportTest, MergeCompatibilityStatsIncludesOrdinaryPacketInjectFailuresAndResetsOnOpen) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = true;
    h.join();
    h.runtime.injectPacketResult = false;
    h.backend.applyGamePacket(Packets::SetTime, encodeSetTimePayload(1000));
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.backend.streamer().injectedFailCount(), 1u);

    core::format::ReplayCompatibilityReport report;
    report.droppedPackets = 3;
    h.backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, 4u);

    ports::ReplayArchiveContext context;
    context.snapshotContexts.emplace_back();
    EXPECT_TRUE(h.backend.onArchiveOpened(context));
    EXPECT_EQ(h.backend.streamer().injectedFailCount(), 0u);
    core::format::ReplayCompatibilityReport fresh;
    h.backend.mergeCompatibilityStats(fresh);
    EXPECT_EQ(fresh.droppedPackets, 0u);
}

TEST(GameRuntimeReplaySupportTest, ScreenPreviewPacketsInterceptedEvenWhenCapabilityDisabled) {
    RuntimeReplay h;
    h.runtime.caps.screenPreview = false;
    h.runtime.caps.packetReplay  = true;
    h.join();
    h.runtime.knownBlockEntities.emplace(-2, 64, 7);
    h.backend.applyGamePacket(Packets::ContainerOpen, containerOpen());
    h.backend.applyGamePacket(Packets::ShowModalForm, "form");
    h.backend.applyGamePacket(Packets::SetTime, encodeSetTimePayload(1000));
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
    EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::SetTime);
}

struct PreviewAudioStateGuard {
    PreviewAudioStateGuard() { audio::preview::resetState(); }
    ~PreviewAudioStateGuard() { audio::preview::resetState(); }
};

TEST(GameRuntimeReplaySupportTest, MemorySoundDispatchRespectsPausePreviewDropAndFirstPersonFollow) {
    PreviewAudioStateGuard                 guard;
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    runtime.base.caps.memoryAudio = true;
    joinWorldEnvReplay(runtime, backend, "memory-sound-follow");
    runtime.base.livePose.valid = true;
    runtime.base.worldEntities.push_back({.x = 128.0f, .y = runtime.base.livePose.y, .recorder = true});

    EXPECT_TRUE(backend.shouldDispatchMemorySounds());
    backend.onPausedChanged(true);
    EXPECT_FALSE(backend.shouldDispatchMemorySounds());
    backend.onPausedChanged(false);
    EXPECT_TRUE(backend.shouldDispatchMemorySounds());
    backend.beginSnapshot(0, {});
    EXPECT_FALSE(backend.shouldDispatchMemorySounds());
    backend.endSnapshot(0);
    EXPECT_TRUE(backend.shouldDispatchMemorySounds());
    backend.setBulkSeekMode(true);
    EXPECT_FALSE(backend.shouldDispatchMemorySounds());
    backend.setBulkSeekMode(false);
    EXPECT_TRUE(backend.shouldDispatchMemorySounds());
    audio::preview::setShouldDropNewSounds(true);
    ASSERT_TRUE(audio::preview::shouldDropNewSounds());
    EXPECT_FALSE(backend.shouldDispatchMemorySounds());
    audio::preview::setShouldDropNewSounds(false);
    EXPECT_TRUE(backend.shouldDispatchMemorySounds());

    std::vector<uint8_t> const    blob{1};
    ports::ReplayMemorySoundEvent event{.soundName = "voice", .maxDistance = 16.0f, .volume = 0.8f, .blob = &blob};
    backend.setFollowingRecorder(true, true);
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    EXPECT_FLOAT_EQ(runtime.memorySounds.back().volume, event.volume);
    backend.setFollowingRecorder(true, false);
    backend.onMemorySound(event);
    EXPECT_EQ(runtime.memorySounds.size(), 1u);
    backend.setFollowingRecorder(false, false);
    backend.onMemorySound(event);
    EXPECT_EQ(runtime.memorySounds.size(), 1u);
    event.is3D                           = true;
    runtime.base.caps.nativeSpatialAudio = false;
    backend.onMemorySound(event);
    EXPECT_EQ(runtime.memorySounds.size(), 1u);
    runtime.base.caps.nativeSpatialAudio = true;
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 2u);
    EXPECT_TRUE(runtime.memorySounds.back().is3D);
    EXPECT_FLOAT_EQ(runtime.memorySounds.back().volume, event.volume);
}

TEST(GameRuntimeReplaySupportTest, SoftwareSpatialAudioUsesPublishedListenerThenLivePoseFallback) {
    PreviewAudioStateGuard   guard;
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio        = true;
    runtime.base.caps.nativeSpatialAudio = false;
    runtime.base.livePose                = {.x = 6.0f, .y = 70.0f, .valid = true};
    runtime.base.worldEntities.push_back({.x = 10.0f, .y = 70.0f, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1};
    ports::ReplayMemorySoundEvent const    event{
           .soundName   = "voice",
           .is3D        = true,
           .minDistance = 2.0f,
           .maxDistance = 10.0f,
           .volume      = 0.8f,
           .blob        = &blob,
    };
    backend.setAudioListenerSample({.x = 12.0f, .y = 70.0f, .valid = true});
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    EXPECT_FLOAT_EQ(runtime.memorySounds.back().volume, event.volume);

    backend.setAudioListenerSample({.x = 16.0f, .y = 70.0f, .valid = true});
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 2u);
    EXPECT_NEAR(runtime.memorySounds.back().volume, 0.2f, 0.00001f);

    backend.setAudioListenerSample({.x = 21.0f, .y = 70.0f, .valid = true});
    backend.onMemorySound(event);
    EXPECT_EQ(runtime.memorySounds.size(), 2u);

    backend.setAudioListenerSample({});
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 3u);
    EXPECT_NEAR(runtime.memorySounds.back().volume, 0.45f, 0.00001f);
}

TEST(GameRuntimeReplaySupportTest, NativeSpatialAudioForwards3DParametersWithoutSoftwareFalloff) {
    PreviewAudioStateGuard   guard;
    RecordingWorldEnvRuntime runtime;
    runtime.base.caps.memoryAudio        = true;
    runtime.base.caps.nativeSpatialAudio = true;
    runtime.base.worldEntities.push_back({.x = 10.0f, .y = 70.0f, .recorder = true});
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::vector<uint8_t> const             blob{1};
    ports::ReplayMemorySoundEvent const    event{
           .soundName   = "voice",
           .is3D        = true,
           .minDistance = 2.0f,
           .maxDistance = 10.0f,
           .volume      = 0.8f,
           .pitch       = 1.25f,
           .blob        = &blob,
    };
    backend.setAudioListenerSample({.x = 16.0f, .y = 70.0f, .valid = true});
    backend.onMemorySound(event);
    ASSERT_EQ(runtime.memorySounds.size(), 1u);
    auto const& request = runtime.memorySounds.front();
    EXPECT_TRUE(request.is3D);
    EXPECT_FLOAT_EQ(request.minDistance, event.minDistance);
    EXPECT_FLOAT_EQ(request.maxDistance, event.maxDistance);
    EXPECT_FLOAT_EQ(request.volume, event.volume);
    EXPECT_FLOAT_EQ(request.pitch, event.pitch);
    EXPECT_FALSE(request.useLegacyMaxDistance);
}

TEST(GameRuntimeReplaySupportTest, PreviewSeekSurvivesBulkExitAndAgesEachFinalTickOnce) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    runtime.base.caps.particleAging = true;
    joinWorldEnvReplay(runtime, backend, "preview-particles");
    backend.onPausedChanged(true);
    backend.onSeekRequested(60, false, false);
    backend.setBulkSeekMode(true);
    backend.beforeSeekCatchUpTick(19, 60, false, true);
    backend.setBulkSeekMode(false);
    backend.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(backend.isSeekDrainPending());
    EXPECT_FALSE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.ageReplayParticlesCalls, 0);
    backend.beforeSeekCatchUpTick(20, 60, false, true);
    EXPECT_EQ(runtime.ageReplayParticlesCalls, 0);
    for (int tick = 20; tick < 60; ++tick) {
        backend.beforeSeekCatchUpTick(tick, 60, false, false);
        EXPECT_EQ(runtime.ageReplayParticlesCalls, tick - 19);
        backend.beforeSeekCatchUpTick(tick, 60, false, false); // Resume the same suspended tick.
        EXPECT_EQ(runtime.ageReplayParticlesCalls, tick - 19);
    }
    EXPECT_EQ(runtime.base.clearReplayParticlesCalls, 1);
    backend.onSeekFinished(60, false);
    EXPECT_FALSE(backend.isSeekDrainPending());
    EXPECT_TRUE(runtime.base.levelSimPaused);
    EXPECT_EQ(runtime.base.clearReplayParticlesCalls, 1);
}

TEST(GameRuntimeReplaySupportTest, SeekLandingClearsStaleParticlesWithoutAgingExportTicks) {
    RecordingWorldEnvRuntime               runtime;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    runtime.base.caps.particleAging = true;
    backend.onSeekRequested(60, true, false);
    backend.beforeSeekCatchUpTick(59, 60, true, false);
    EXPECT_EQ(runtime.ageReplayParticlesCalls, 0);
    EXPECT_EQ(runtime.base.clearReplayParticlesCalls, 0);
    backend.onSeekFinished(60, false);
    EXPECT_EQ(runtime.base.clearReplayParticlesCalls, 1);

    backend.onSeekRequested(120, false, false);
    backend.beforeSeekCatchUpTick(79, 120, false, false);
    EXPECT_EQ(runtime.ageReplayParticlesCalls, 0);
    backend.onSeekFinished(120, false);
    EXPECT_EQ(runtime.base.clearReplayParticlesCalls, 2);
    runtime.base.caps.particleAging = false;
    backend.onSeekRequested(121, false, false);
    backend.beforeSeekCatchUpTick(120, 121, false, false);
    EXPECT_EQ(runtime.ageReplayParticlesCalls, 0);
}

TEST(GameRuntimeReplaySupportTest, SeekParticleWindowClearsStaleParticlesOnceAndAllowsParticlesInFinal40Ticks) {
    for (bool exportSeek : {false, true}) {
        RuntimeReplay h;
        h.runtime.caps.packetReplay = true;
        h.join();
        h.backend.onSeekRequested(60, exportSeek, false);
        h.backend.setBulkSeekMode(true);
        h.backend.beforeSeekCatchUpTick(10, 60, exportSeek, true);
        h.backend.applyGamePacket(Packets::SpawnParticleEffect, "p_early");
        h.backend.tickWorldLifecycle(0.05f);
        EXPECT_TRUE(h.runtime.injectedPackets.empty());
        EXPECT_EQ(h.runtime.clearReplayParticlesCalls, 0);

        h.backend.beforeSeekCatchUpTick(exportSeek ? 55 : 25, 60, exportSeek, true);
        h.backend.applyGamePacket(Packets::SpawnParticleEffect, "p_late");
        h.backend.tickWorldLifecycle(0.05f);
        if (exportSeek) {
            EXPECT_TRUE(h.runtime.injectedPackets.empty());
            EXPECT_EQ(h.runtime.clearReplayParticlesCalls, 0);
        } else {
            EXPECT_EQ(h.runtime.clearReplayParticlesCalls, 1);
            ASSERT_EQ(h.runtime.injectedPackets.size(), 1u);
            EXPECT_EQ(h.runtime.injectedPackets.front().first, Packets::SpawnParticleEffect);
            EXPECT_EQ(h.runtime.injectedPackets.front().second, "p_late");
            h.backend.beforeSeekCatchUpTick(30, 60, false, true);
            EXPECT_EQ(h.runtime.clearReplayParticlesCalls, 1);
        }
    }
}

TEST(GameRuntimeReplaySupportTest, PersistentChunksRequirePacketCodec) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay     = true;
    h.runtime.caps.persistentBlocks = true;
    h.runtime.caps.persistentItems  = true;
    h.runtime.caps.packetCodec      = false;
    EXPECT_FALSE(h.backend.capabilities().supportsPersistentChunks);
    h.runtime.caps.packetCodec = true;
    EXPECT_TRUE(h.backend.capabilities().supportsPersistentChunks);
}

TEST(GameRuntimeReplaySupportTest, LiveWorldAndDimensionChangeCapabilitiesTrackRuntime) {
    RuntimeReplay h;
    for (int mask = 0; mask < 4; ++mask) {
        h.runtime.caps.worldLaunch     = (mask & 1) != 0;
        h.runtime.caps.dimensionChange = (mask & 2) != 0;
        auto const caps                = h.backend.capabilities();
        EXPECT_EQ(caps.supportsLiveWorld, h.runtime.caps.worldLaunch);
        EXPECT_EQ(caps.supportsDimensionChange, h.runtime.caps.dimensionChange);
    }
}

TEST(GameRuntimeReplaySupportTest, SeekDrainPendingStaysIndependentOfSeekFreezeCapability) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = true;
    h.runtime.caps.seekFreeze   = false;
    h.join();
    EXPECT_FALSE(h.backend.capabilities().supportsSeekFreeze);
    EXPECT_FALSE(h.backend.isSeekDrainPending());
    h.backend.setBulkSeekMode(true);
    EXPECT_TRUE(h.backend.isSeekDrainPending());
    h.backend.setBulkSeekMode(false);
    EXPECT_FALSE(h.backend.isSeekDrainPending());

    h.backend.beginSnapshot(0, {});
    EXPECT_TRUE(h.backend.streamer().drainState().phase1Pending);
    EXPECT_FALSE(h.backend.isReplaySettled());
    EXPECT_TRUE(h.backend.isSeekDrainPending());
    auto const packets = ports::packetCodec().encodePersistentChunkPackets(
        {.biomesAndBorders = "bio", .subChunks = {{.serializedSubChunk = "data"}}}
    );
    h.backend.applyGamePacket(Packets::FullChunkData, packets.levelChunkPayload);
    h.backend.applyGamePacket(Packets::SubChunkPacket, packets.subChunkPayload);
    h.backend.endSnapshot(0);
    core::format::ByteBuffer request;
    request.writeVarInt(0);         // Dimension.
    request.writeUnsignedVarInt(1); // One offset at the origin.
    for (int i = 0; i < 3; ++i) request.writeByte(0);
    for (int i = 0; i < 3; ++i) request.writeUnsignedInt(0);
    h.runtime.pushSubChunkRequest(std::move(request.mBuffer));
    h.backend.tickWorldLifecycle(0.05f);
    auto const drain = h.backend.streamer().drainState();
    EXPECT_FALSE(drain.injectionQueuePending);
    EXPECT_TRUE(drain.phase1Pending);
    EXPECT_TRUE(drain.queuedSubChunkRequestsPending);
    EXPECT_TRUE(h.backend.isSeekDrainPending());
    EXPECT_FALSE(h.backend.isReplaySettled());
    h.backend.tickWorldLifecycle(0.05f);
    EXPECT_TRUE(h.backend.isReplaySettled());
    EXPECT_FALSE(h.backend.isSeekDrainPending());
    ASSERT_EQ(h.runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(h.runtime.injectedPackets.back().first, Packets::SubChunkPacket);
}

TEST(GameRuntimeReplaySupportTest, NativeOnlySnapshotKeepsPersistentChunksEnabled) {
    fakes::FakePlatformHost             host;
    fakes::ScopedFakePlatformHost       scopedHost(host);
    fakes::FakeZipArchive               zip;
    fakes::ScopedFakeZipArchive         scopedZip(zip);
    core::format::PlaybackArchiveWriter writer;
    writer.begin(
        {
            .displayName     = "Fallback",
            .gameVersion     = "1.26.20",
            .protocolVersion = 924,
            .storageVersion  = 1,
            .ticksPerChunk   = 20,
        },
        {}
    );
    writer.recordSnapshotPacket(Packets::FullChunkData, "native_chunk");
    writer.recordTick();
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(zip, "memory/persistent_fallback.playback", &error)) << error;

    core::replay::ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, "memory/persistent_fallback.playback", "1.26.60", 944, &error)) << error;
    ASSERT_TRUE(dispatch.usingPersistentChunks());

    ReplayGame                h;
    core::replay::WorldDriver driver(*h.ctx);
    h.enterArchive(driver, dispatch);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    EXPECT_EQ(h.nativeChunkPayloads(), std::vector<std::string>{"native_chunk"});
}

TEST(GameRuntimeReplaySupportTest, PersistentCoverageSuppressesOnlyAcceptedColumnsInCurrentBatch) {
    fakes::FakePlatformHost       host;
    fakes::ScopedFakePlatformHost scopedHost(host);
    fakes::FakeZipArchive         zip;
    fakes::ScopedFakeZipArchive   scopedZip(zip);
    auto                          column = [](int x, int z, int dimension) {
        return core::format::PersistentChunkColumn{
                                     .chunkX           = x,
                                     .chunkZ           = z,
                                     .dimensionId      = dimension,
                                     .biomesAndBorders = "bio",
                                     .subChunks        = {{.serializedSubChunk = "data"}}
        };
    };
    auto const& codec    = ports::packetCodec();
    auto const  accepted = codec.encodePersistentChunkPackets(column(4, -7, 0));
    auto        rejected = column(5, -7, 0);
    auto const  failed   = codec.encodePersistentChunkPackets(rejected);
    // A truncated height map decodes from the archive but cannot be encoded for injection.
    rejected.subChunks.front().heightMapType  = 1;
    rejected.subChunks.front().heightMapBytes = "short";
    ASSERT_TRUE(codec.encodePersistentChunkPackets(rejected).levelChunkPayload.empty());
    auto const                        uncovered = codec.encodePersistentChunkPackets(column(4, -8, 0));
    auto const                        otherDim  = codec.encodePersistentChunkPackets(column(4, -7, 1));
    core::format::PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext({.dimensionId = 0, .dimensionName = "overworld"});
    writer.writeGamePacket(Packets::FullChunkData, accepted.levelChunkPayload);
    writer.writeGamePacket(Packets::SubChunkPacket, accepted.subChunkPayload);
    writer.writeGamePacket(Packets::FullChunkData, failed.levelChunkPayload);
    writer.writeGamePacket(Packets::SubChunkPacket, failed.subChunkPayload);
    writer.writeGamePacket(Packets::FullChunkData, uncovered.levelChunkPayload);
    writer.writeGamePacket(Packets::FullChunkData, otherDim.levelChunkPayload);
    for (int index : {0, 1}) {
        writer.startAction(core::action::ActionNames::PersistentChunkCached);
        writer.stream().writeVarInt(index);
        writer.finishAction(core::action::ActionNames::PersistentChunkCached);
    }
    writer.endSnapshot();
    writer.writeGamePacket(Packets::FullChunkData, accepted.levelChunkPayload);
    writer.writeNextTick();
    std::string cache;
    ASSERT_TRUE(
        core::format::encodeChunkCache(
            {core::format::encodePersistentChunkColumn(column(4, -7, 0)),
             core::format::encodePersistentChunkColumn(rejected)},
            cache
        )
    );
    core::format::PlaybackMeta meta;
    meta.schemaVersion   = core::format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "terrain-coverage";
    meta.name            = "Coverage";
    meta.worldName       = "TestWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.20";
    meta.protocolVersion = 924;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", core::format::PlaybackChunkMeta{1, false});
    auto        bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::string error;
    ASSERT_TRUE(zip.writeArchive(
        "memory/coverage.playback",
        {
            {"metadata.json",            bytes(meta.toJson())     },
            {"chunk_0.bin",              bytes(writer.popBuffer())},
            {"level_chunk_caches/0.bin", bytes(cache)             }
    },
        error
    )) << error;
    core::replay::ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, "memory/coverage.playback", "1.26.60", 944, &error)) << error;
    ReplayGame                h;
    core::replay::WorldDriver driver(*h.ctx);
    h.enterArchive(driver, dispatch);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    core::format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 1u);
    EXPECT_EQ(driver.streamer().indexedSubChunkCount(), 1u);
    EXPECT_EQ(
        h.nativeChunkPayloads(),
        (std::vector<std::string>{
            failed.levelChunkPayload,
            failed.subChunkPayload,
            uncovered.levelChunkPayload,
            otherDim.levelChunkPayload
        })
    );
    game::fake::clearTrace(h.ctx);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &error)) << error;
    EXPECT_EQ(h.nativeChunkPayloads(), std::vector<std::string>{accepted.levelChunkPayload});
}

TEST(GameRuntimeReplaySupportTest, MountReplayResourcePacksFailureReportsFailedStatus) {
    fakes::FakePlatformHost       host;
    fakes::ScopedFakePlatformHost scopedHost(host);
    RecordingWorldEnvRuntime      runtime;
    runtime.base.caps.resourcePacks        = true;
    runtime.mountReplayResourcePacksResult = false;
    core::replay::GameRuntimeReplayBackend backend(runtime);
    std::string                            error;
    EXPECT_FALSE(backend.reloadReplayResourcePacks("memory/pack_fail.playback", &error));
    EXPECT_FALSE(error.empty());
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Failed);
}

TEST(GameRuntimeReplaySupportTest, ReplayWorldLifecycleValidatesWorldIdentityBeforeEntering) {
    RecordingWorldEnvRuntime runtime;
    runtime.deferLaunch           = true;
    runtime.base.caps.worldLaunch = true;
    runtime.base.worldsRoot       = "memory/worlds";
    runtime.base.sessionId        = 10;
    runtime.base.inWorld          = false;
    core::replay::ReplayWorldLifecycle lifecycle;
    core::replay::ReplayWorldSpec      spec;
    spec.levelName = "expected-replay-world";

    ASSERT_TRUE(lifecycle.beginReplayWorld(runtime, spec).ok);
    ASSERT_EQ(lifecycle.phase(), core::replay::ReplayWorldPhase::LaunchingWorld);
    ASSERT_EQ(runtime.pendingLaunchCallbacks.size(), 1u);

    // (a) inWorld before launch completion callback reports ok == true must stay in LaunchingWorld.
    runtime.base.inWorld                      = true;
    runtime.base.sessionId                    = 11;
    runtime.base.worldIdentity.worldSessionId = 11;
    runtime.base.worldIdentity.levelId        = lifecycle.activeLevelId();
    runtime.base.worldIdentity.worldName      = lifecycle.expectedWorldName();
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());

    runtime.pendingLaunchCallbacks.front()(true, {});

    // (b) Remote server must be rejected even after launch callback succeeds.
    runtime.base.inServer = true;
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    runtime.base.inServer                     = false;
    runtime.base.worldIdentity.isRemoteServer = true;
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    runtime.base.worldIdentity.isRemoteServer = false;

    // (c) Mismatched levelId or worldName must be rejected.
    runtime.base.worldIdentity.levelId = "other-level";
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    runtime.base.worldIdentity.levelId   = lifecycle.activeLevelId();
    runtime.base.worldIdentity.worldName = "Other World";
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    runtime.base.worldIdentity.worldName = lifecycle.expectedWorldName();

    // Only enters InReplayWorld once launchResultOk == true and identity matches across settle window.
    EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    EXPECT_TRUE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    EXPECT_TRUE(lifecycle.hasJoinedReplayWorld());
    EXPECT_EQ(lifecycle.phase(), core::replay::ReplayWorldPhase::InReplayWorld);

    // (d) Launching while already in a prior world captures its session ID and rejects stale re-entry.
    RecordingWorldEnvRuntime priorWorldRuntime;
    priorWorldRuntime.deferLaunch           = true;
    priorWorldRuntime.base.caps.worldLaunch = true;
    priorWorldRuntime.base.worldsRoot       = "memory/worlds";
    priorWorldRuntime.base.inWorld          = true;
    priorWorldRuntime.base.sessionId        = 41;

    core::replay::ReplayWorldLifecycle priorWorldLifecycle;
    ASSERT_TRUE(priorWorldLifecycle.beginReplayWorld(priorWorldRuntime, spec).ok);
    ASSERT_EQ(priorWorldLifecycle.phase(), core::replay::ReplayWorldPhase::LeavingExistingWorld);

    priorWorldRuntime.base.inWorld        = false;
    priorWorldRuntime.base.leaveWorldDone = true;
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(priorWorldLifecycle.tick(priorWorldRuntime, 0.25f).justEnteredReplayWorld);
    }
    ASSERT_EQ(priorWorldLifecycle.phase(), core::replay::ReplayWorldPhase::LaunchingWorld);
    ASSERT_EQ(priorWorldRuntime.pendingLaunchCallbacks.size(), 1u);
    priorWorldRuntime.pendingLaunchCallbacks.front()(true, {});

    priorWorldRuntime.base.inWorld                      = true;
    priorWorldRuntime.base.sessionId                    = 41;
    priorWorldRuntime.base.worldIdentity.worldSessionId = 41;
    priorWorldRuntime.base.worldIdentity.levelId        = priorWorldLifecycle.activeLevelId();
    priorWorldRuntime.base.worldIdentity.worldName      = priorWorldLifecycle.expectedWorldName();
    for (int i = 0; i < 2; ++i) {
        EXPECT_FALSE(priorWorldLifecycle.tick(priorWorldRuntime, 0.25f).justEnteredReplayWorld);
    }
    EXPECT_FALSE(priorWorldLifecycle.hasJoinedReplayWorld());

    priorWorldRuntime.base.sessionId                    = 42;
    priorWorldRuntime.base.worldIdentity.worldSessionId = 42;
    EXPECT_FALSE(priorWorldLifecycle.tick(priorWorldRuntime, 0.25f).justEnteredReplayWorld);
    EXPECT_TRUE(priorWorldLifecycle.tick(priorWorldRuntime, 0.25f).justEnteredReplayWorld);
    EXPECT_TRUE(priorWorldLifecycle.hasJoinedReplayWorld());
    EXPECT_EQ(priorWorldLifecycle.phase(), core::replay::ReplayWorldPhase::InReplayWorld);
}

TEST(GameRuntimeReplaySupportTest, ReplayWorldLifecycleCancelsPendingLaunchAndIgnoresLateCallbackOnStop) {
    RecordingWorldEnvRuntime runtime;
    runtime.deferLaunch           = true;
    runtime.base.caps.worldLaunch = true;
    runtime.base.worldsRoot       = "memory/worlds";
    runtime.base.inWorld          = false;

    core::replay::ReplayWorldLifecycle lifecycle;
    core::replay::ReplayWorldSpec      spec;
    spec.levelName = "cancel-pending-launch";
    ASSERT_TRUE(lifecycle.beginReplayWorld(runtime, spec).ok);
    ASSERT_EQ(lifecycle.phase(), core::replay::ReplayWorldPhase::LaunchingWorld);
    ASSERT_EQ(runtime.pendingLaunchCallbacks.size(), 1u);

    lifecycle.beginStop(runtime);
    EXPECT_GE(runtime.base.cancelPendingWorldLaunchCalls, 1);
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());

    // Late stale callback and unrelated world arrival must be ignored.
    runtime.pendingLaunchCallbacks.front()(true, {});
    runtime.base.inWorld               = true;
    runtime.base.worldIdentity.levelId = "unrelated-world";
    for (int i = 0; i < 4; ++i) {
        EXPECT_FALSE(lifecycle.tick(runtime, 0.25f).justEnteredReplayWorld);
    }
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());
    EXPECT_NE(lifecycle.phase(), core::replay::ReplayWorldPhase::InReplayWorld);
}

TEST(GameRuntimeReplaySupportTest, WorldStateRequiresPacketReplayCapabilityBeforeReady) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = false;
    h.join();

    auto const unready = h.backend.worldState();
    EXPECT_TRUE(unready.joined);
    EXPECT_TRUE(unready.joined);
    EXPECT_FALSE(unready.ready);
    EXPECT_FALSE(unready.networkReady);

    h.runtime.caps.packetReplay = true;
    auto const ready            = h.backend.worldState();
    EXPECT_TRUE(ready.joined);
    EXPECT_TRUE(ready.joined);
    EXPECT_TRUE(ready.ready);
    EXPECT_TRUE(ready.networkReady);
}

TEST(GameRuntimeReplaySupportTest, PostOrderPacketTicketsWaitForExactSetTimeAndWeatherBatchCompletion) {
    RuntimeReplay h;
    h.runtime.caps.packetReplay = true;
    h.join();

    h.backend.setTimeOfDayOverride(6000.0);
    h.backend.setWeatherOverride(core::replay::ReplayWeatherMode::Clear);
    h.backend.enforceReplayWorldTime();
    h.runtime.appliedWorldTimes.clear();
    h.runtime.pinnedWeather.reset();
    h.runtime.autoRunGameThreadTasks = false;

    // SetTime buffered inside an external snapshot behind an earlier in-flight batch.
    h.backend.applyGamePacket(Packets::FullChunkData, "earlier_time_batch");
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);

    h.backend.beginSnapshot(0, {});
    h.backend.applyGamePacket(Packets::SetTime, encodeSetTimePayload(12000));
    h.backend.endSnapshot(0);

    // Completing the earlier batch must not satisfy the SetTime ticket prematurely.
    h.runtime.drainGameThreadTasks();
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    EXPECT_TRUE(h.runtime.appliedWorldTimes.empty());

    // Re-enforcement triggers only after the SetTime batch finishes native handling.
    h.runtime.drainGameThreadTasks();
    h.backend.tickWorldLifecycle(0.05f);
    EXPECT_EQ(h.runtime.appliedWorldTimes, std::vector<int32_t>{6000});

    // Weather LevelEvent queued behind an earlier in-flight batch.
    core::format::ByteBuffer weatherBuf;
    weatherBuf.writeVarInt(3001);
    weatherBuf.writeFloat(0.0f);
    weatherBuf.writeFloat(0.0f);
    weatherBuf.writeFloat(0.0f);
    weatherBuf.writeVarInt(65535);

    h.backend.applyGamePacket(Packets::FullChunkData, "earlier_weather_batch");
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);

    h.backend.applyGamePacket(Packets::LevelEvent, weatherBuf.view());

    h.runtime.drainGameThreadTasks();
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_EQ(h.runtime.pendingGameThreadTasks.size(), 1u);
    EXPECT_FALSE(h.runtime.pinnedWeather.has_value());

    h.runtime.drainGameThreadTasks();
    h.backend.tickWorldLifecycle(0.05f);
    ASSERT_TRUE(h.runtime.pinnedWeather.has_value());
    EXPECT_FLOAT_EQ(std::get<0>(*h.runtime.pinnedWeather), 0.0f);
}

} // namespace
} // namespace playback::testing
