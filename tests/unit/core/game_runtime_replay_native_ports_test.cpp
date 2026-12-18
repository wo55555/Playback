#include "playback/core/format/ByteBuffer.h"
#include "playback/core/model/CameraKeyframeMode.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/integration/CompatClock.h"
#include "playback/ports/NativeReplayPorts.h"
#include "playback/ports/PacketCodec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/test_framework.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace playback::testing {
namespace {

namespace packets = core::protocol::PacketIds;
using core::model::CameraKeyframeMode;
using core::model::Vec3;
using core::replay::ChunkColumnKey;
using keyframe::CameraRenderState;
using Path = std::filesystem::path;

struct FakeNativeWorldLaunch final : ports::INativeWorldLaunch {
    ports::NativeWorldLaunchState state{};
    std::string                   level;
    Path                          mounted, reload;
    int                           restoreTick{-1}, ticks{}, sweeps{}, leaves{}, disables{};
    std::vector<std::string>      preparation;
    SnapshotContexts              snapshots;
    bool                          dimensionConfigValid{};
    bool                            launchReady{true}, packsReady{true};
    ports::ServerResourcePackStatus packStatus{ports::ServerResourcePackStatus::Loaded};

    bool                            isWorldLaunchReady() const noexcept override { return launchReady; }
    bool                            areResourcePacksReady() const noexcept override { return packsReady; }
    ports::ServerResourcePackStatus replayResourcePackStatus() const noexcept override { return packStatus; }
    bool enterReplayWorld(core::replay::ReplayWorldSpec const& spec, std::string*) override {
        level = spec.levelName;
        return true;
    }
    void leaveReplayWorld() override { ++leaves; }
    void sweepOrphanWorldsIfIdle() override { ++sweeps; }
    bool record(std::string step, ConfigurationPackets config) {
        preparation.push_back(std::move(step));
        return config.size() == 1 && config.front().packetId == packets::StartGame && config.front().payload == "cfg";
    }
    bool mountReplayResourcePacks(Path const& path, ConfigurationPackets config, std::string*) override {
        mounted = path;
        return record("mount", config);
    }
    bool disableReplayResourcePacks(std::string*) override {
        ++disables;
        return true;
    }
    bool prepareStartGame(ConfigurationPackets p, std::string*) override { return record("start", p); }
    bool prepareRecordedBlockRegistry(ConfigurationPackets p, std::string*) override { return record("blocks", p); }
    bool prepareRecordedItemRegistry(ConfigurationPackets p, std::string*) override { return record("items", p); }
    void prepareCustomDimensions(ConfigurationPackets configPackets, SnapshotContexts snapshotContexts) override {
        dimensionConfigValid = record("dimensions", configPackets);
        snapshots            = snapshotContexts;
    }
    bool schedulePendingReload(Path const& file, int tick, std::string*) override {
        reload      = file;
        restoreTick = tick;
        return true;
    }
    bool                          hasPendingReload() const noexcept override { return !reload.empty(); }
    ports::NativeWorldLaunchState observeWorldLaunchState() const noexcept override { return state; }
    void                          cancelPendingWorldLaunch() override {}
    void                          tickWorldLaunch() override { ++ticks; }
};

struct FakeNativeChunkInjection final : ports::INativeChunkInjection {
    using Deadline = std::optional<std::chrono::steady_clock::time_point>;
    ApplyResult                                     result{ApplyResult::Applied};
    mutable std::string                             decodedLevel, decodedSub;
    std::string                                     appliedLevel, appliedSub;
    std::vector<CompletionReceipt>                  receipts;
    std::vector<std::pair<int32_t, ChunkColumnKey>> retained;
    Deadline                                        deadline;
    bool                                            exportSeek{}, settled{true}, holds{}, suppressed{};
    int                                             resets{}, clears{}, releases{};

    core::replay::LevelChunkPlanMeta decodeLevelChunkMeta(int, std::string_view payload) const override {
        decodedLevel = payload;
        return {.decoded = true, .clientNeedsToRequestSubchunks = true};
    }
    core::replay::SubChunkPlanMeta decodeSubChunkMeta(int, std::string_view payload) const override {
        decodedSub = payload;
        return {.decoded = true};
    }
    ApplyResult applyRequestModeLevelChunkDirect(std::string_view payload) override {
        appliedLevel = payload;
        return result;
    }
    ApplyResult applySubChunkDirect(std::string_view payload) override {
        appliedSub = payload;
        return result;
    }
    bool retainChunk(int32_t dimension, ChunkColumnKey column) override {
        retained.emplace_back(dimension, column);
        return true;
    }
    void                        releaseRetainedChunks() override { ++releases; }
    void                        setNativeChunkSuppression(bool enabled) override { suppressed = enabled; }
    ports::InjectionDrainStatus drainPendingInjection(Deadline until, bool exporting) override {
        deadline   = until;
        exportSeek = exporting;
        return ports::InjectionDrainStatus::CompletedYieldOneTick;
    }
    bool                           isReplaySettled() const override { return settled; }
    std::vector<CompletionReceipt> takeCompletionReceipts() override { return std::exchange(receipts, {}); }
    void                           resetForSnapshot() override { ++resets; }
    void                           clearPendingInjectionQueues() override { ++clears; }
    bool                           flushSeekLandingChunks() override { return false; }
    bool                           chunkInjectionHoldsReplay() const noexcept override { return holds; }
};

struct FakeNativeEntityView final : ports::INativeEntityView {
    std::vector<core::format::EntityMoveSample> moves;
    float                                       yaw{};
    int                                         nextPreviewTick{};
    bool                                        hidden{}, held{}, skinRestored{}, hudRestored{};

    std::optional<CameraRenderState> sampleEntityAnchor(core::replay::ReplaySampleTime const&, int64_t) const override {
        return {};
    }
    std::unique_ptr<RenderPoseScope> createReplayEntityRenderScope(core::replay::ReplaySampleTime const&) override {
        return {};
    }
    void applyEntityMoves(std::span<core::format::EntityMoveSample const> samples) override {
        moves.assign(samples.begin(), samples.end());
    }
    void applyLocalViewSamples(std::span<ports::ReplayLocalViewSample const> samples) override {
        if (!samples.empty()) yaw = samples.front().yaw;
    }
    void holdItemUseBetweenTicks() override { held = true; }
    void beforePreviewTickAdvance(int nextTick) override { nextPreviewTick = nextTick; }
    void updateEntityComponents(int64_t, uint16_t, std::string_view) override {}
    void applyObserverSkin(int64_t) override {}
    void restoreObserverSkin() override { skinRestored = true; }
    void syncFollowedPlayerHud(int64_t) override {}
    void restoreFollowedPlayerHud() override { hudRestored = true; }
    void syncFollowedPlayerHotbar(int64_t) override {}
    void setEntityVisibility(core::replay::EntityVisibilityState const& state) override {
        hidden = state.hideParticles;
    }
    void clearEntityVisibility() override { hidden = false; }
    void setSubjectHidden(int64_t, bool) override {}
    bool clearRecordedEntities(std::span<int64_t const>) override { return true; }
    bool clearReplayObjectives(std::span<std::string const>) override { return true; }
};

struct FakeNativeObserverCamera final : ports::INativeObserverCamera {
    using Ray = std::array<float, 3>;
    CameraRenderState                          pose{}, pinned{};
    float                                      roll{}, offset{}, speed{};
    bool                                       particlesHidden{}, weatherTicked{};
    uint32_t                                   sky{};
    CameraKeyframeMode                         mode{};
    std::string                                subject;
    mutable integration::CompatSessionSnapshot snapshot{};

    std::optional<std::array<int, 3>>        pickBlock(Ray const&, Ray const&, float) const override { return {}; }
    uint64_t                                 requestBlockPick(Ray const&, Ray const&, float) override { return 0; }
    ports::BlockPickResult                   pollBlockPick(uint64_t) const override { return {}; }
    std::optional<ports::CapturedCameraPose> captureClientCamera() const override {
        return ports::CapturedCameraPose{.x = 14.5, .roll = 8};
    }
    void        pinCameraForRender(CameraRenderState const& value) override { pinned = value; }
    void        setObserverPose(CameraRenderState const& value) override { pose = value; }
    void        invalidateObserverServerSync() noexcept override {}
    bool        hasPendingObserverServerSync() const noexcept override { return false; }
    void        setPerspective(Perspective) override {}
    Vec3        clipCameraRay(Vec3 const& a, Vec3 const& b) const override { return {(a.x + b.x) / 2, 0, 0}; }
    void        setSolidSky(bool enabled, uint32_t color) override { sky = enabled ? color : 0; }
    void        setHideParticles(bool hidden) override { particlesHidden = hidden; }
    void        setCameraRoll(float value) override { roll = value; }
    void publishCompatSnapshot(integration::CompatSessionSnapshot const& value) const override { snapshot = value; }
    void applyLocalCameraOffset(ports::ReplayCameraOffsetEvent const& event) override { offset = event.offsetZ; }
    void onPlaybackSpeedChanged(float value) override { speed = value; }
    void onExportCompatCameraChanged(CameraKeyframeMode value, std::optional<std::string_view> key) override {
        mode    = value;
        subject = key.value_or("");
    }
    void tickWeatherRendererIfNeeded() override { weatherTicked = true; }
};

struct NativeReplay {
    fakes::FakePlatformHost                host;
    fakes::ScopedFakePlatformHost          scopedHost{host};
    fakes::FakeGameRuntime                 runtime;
    FakeNativeWorldLaunch                  world;
    FakeNativeChunkInjection               chunks;
    FakeNativeEntityView                   view;
    FakeNativeObserverCamera               camera;
    core::replay::GameRuntimeReplayBackend backend{
        runtime,
        {&world, &chunks, &view, &camera}
    };
};

TEST(GameRuntimeReplayNativePortsTest, CapabilitiesReflectNativePortsWithoutEnablingLegacyOwnership) {
    NativeReplay h;
    h.runtime.caps = {};
    EXPECT_FALSE(h.backend.capabilities().usesClientTickLoop);
    h.runtime.caps.clientTick    = true;
    h.runtime.caps.cameraRoll    = true;
    h.runtime.caps.hideParticles = true;
    h.runtime.caps.solidSky      = true;
    h.runtime.caps.blockRaycast  = true;
    auto const native            = h.backend.capabilities();
    EXPECT_TRUE(native.usesClientTickLoop);
    EXPECT_TRUE(native.supportsAsyncWorldReload);
    EXPECT_TRUE(native.supportsLiveWorld);
    EXPECT_TRUE(native.supportsResourcePacks);
    EXPECT_FALSE(native.usesFreeCameraViewpoint);
    EXPECT_TRUE(native.supportsCameraRoll);
    EXPECT_TRUE(native.supportsHideParticles);
    EXPECT_TRUE(native.supportsSolidSky);
    EXPECT_TRUE(native.supportsBlockRaycast);
    EXPECT_EQ(h.backend.worldPicker(), &h.camera);

    h.backend.setNativePorts({});
    h.runtime.caps            = {};
    h.runtime.caps.clientTick = true;
    auto const plain = h.backend.capabilities();
    EXPECT_FALSE(plain.usesClientTickLoop);
    EXPECT_FALSE(plain.supportsAsyncWorldReload);
    EXPECT_TRUE(plain.usesFreeCameraViewpoint);
    EXPECT_FALSE(plain.supportsCameraRoll);
    EXPECT_FALSE(plain.supportsHideParticles);
    EXPECT_FALSE(plain.supportsSolidSky);
    EXPECT_FALSE(plain.supportsBlockRaycast);
    EXPECT_EQ(h.backend.worldPicker(), nullptr);
}

TEST(GameRuntimeReplayNativePortsTest, NativePortsDoNotPromoteUnavailableCapabilities) {
    NativeReplay h;
    h.runtime.caps               = {};
    h.runtime.caps.worldLaunch   = true;
    h.runtime.caps.resourcePacks = true;
    h.world.launchReady          = false;
    h.world.packsReady           = false;
    auto const caps              = h.backend.capabilities();
    EXPECT_FALSE(caps.supportsBlockRaycast);
    EXPECT_FALSE(caps.supportsCameraRoll);
    EXPECT_FALSE(caps.supportsHideParticles);
    EXPECT_FALSE(caps.supportsSolidSky);
    EXPECT_FALSE(caps.supportsLiveWorld);
    EXPECT_FALSE(caps.supportsAsyncWorldReload);
    EXPECT_FALSE(caps.supportsResourcePacks);
}

TEST(GameRuntimeReplayNativePortsTest, ReloadUsesNativePackStatusAfterSuccessfulMount) {
    NativeReplay h;
    h.host.config().replay.disableServerResourcePacks = false;
    ports::ReplayArchiveContext archive;
    archive.filePath               = "native.zip";
    archive.hasServerResourcePacks = true;
    archive.initialConfigPackets.push_back({packets::StartGame, "cfg"});
    ASSERT_TRUE(h.backend.onArchiveOpened(archive));
    ASSERT_EQ(h.backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Loaded);

    h.world.packStatus = ports::ServerResourcePackStatus::Skipped;
    ASSERT_TRUE(h.backend.reloadReplayResourcePacks("next.zip"));
    EXPECT_EQ(h.world.mounted, Path("next.zip"));
    EXPECT_EQ(h.backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Skipped);
}

TEST(GameRuntimeReplayNativePortsTest, WorldLaunchPortDelegationAndLifecycleObservation) {
    NativeReplay h;
    h.runtime.caps                                    = {};
    h.host.config().replay.disableServerResourcePacks = false;
    auto& backend                                     = h.backend;
    backend.sweepOrphanWorldsIfIdle();
    EXPECT_EQ(h.world.sweeps, 1);
    ports::ReplayArchiveContext archive;
    archive.filePath               = "native.zip";
    archive.hasServerResourcePacks = true;
    archive.initialConfigPackets.push_back({packets::StartGame, "cfg"});
    archive.snapshotContexts.resize(2);
    ASSERT_TRUE(backend.onArchiveOpened(archive));
    EXPECT_TRUE(h.world.dimensionConfigValid);
    EXPECT_EQ(h.world.snapshots.size(), archive.snapshotContexts.size());
    EXPECT_EQ(h.world.snapshots.data(), archive.snapshotContexts.data());
    EXPECT_EQ(h.world.mounted, archive.filePath);
    EXPECT_EQ(backend.serverResourcePackStatus(), ports::ServerResourcePackStatus::Loaded);
    EXPECT_EQ(h.world.preparation, (std::vector<std::string>{"mount", "start", "blocks", "items", "dimensions"}));

    core::replay::ReplayWorldSpec spec;
    spec.levelName = "Native replay";
    ASSERT_TRUE(backend.enterReplayWorld(spec, nullptr));
    EXPECT_EQ(h.world.level, spec.levelName);
    EXPECT_TRUE(h.runtime.launchedWorlds.empty());
    h.world.state.joined = true;
    backend.tickWorldLifecycle(0.05f);
    EXPECT_EQ(h.world.ticks, 1);
    EXPECT_TRUE(backend.worldState().joined);
    EXPECT_FALSE(backend.worldState().networkReady);
    EXPECT_FALSE(backend.worldState().ready);
    h.world.state.networkReady = true;
    EXPECT_TRUE(backend.worldState().ready);
    h.world.state.cleanupPending = true;
    EXPECT_TRUE(backend.worldState().transitioning);
    EXPECT_FALSE(backend.worldState().ready);
    h.world.state.cleanupPending = false;
    h.world.state.failed         = true;
    EXPECT_TRUE(backend.worldState().failed);
    EXPECT_FALSE(backend.worldState().ready);
    h.world.state.failed = false;
    EXPECT_FALSE(backend.hasPendingReload());
    ASSERT_TRUE(backend.schedulePendingReload("next.zip", 72));
    EXPECT_TRUE(backend.hasPendingReload());
    EXPECT_EQ(h.world.reload, Path("next.zip"));
    EXPECT_EQ(h.world.restoreTick, 72);
    backend.leaveReplayWorld();
    EXPECT_EQ(h.world.leaves, 1);
    EXPECT_EQ(h.world.disables, 1);
}

TEST(GameRuntimeReplayNativePortsTest, ChunkInjectionPortDirectApplyFallbackDrainAndSettlement) {
    NativeReplay h;
    auto&        backend = h.backend;
    auto&        chunks  = h.chunks;
    ASSERT_TRUE(backend.enterReplayWorld({}, nullptr));
    h.world.state  = {.joined = true, .networkReady = true};
    chunks.settled = false;
    EXPECT_FALSE(backend.isReplaySettled());
    chunks.settled = true;
    EXPECT_TRUE(backend.isReplaySettled());
    backend.beginSnapshot(0, {});
    EXPECT_EQ(chunks.resets, 1);
    chunks.receipts = {
        {2, {4, -7}, true}
    };
    backend.applyGamePacket(packets::FullChunkData, "level");
    EXPECT_EQ(chunks.decodedLevel, "level");
    EXPECT_EQ(chunks.appliedLevel, "level");
    ASSERT_EQ(chunks.retained.size(), 1u);
    EXPECT_EQ(chunks.retained.front().first, 2);
    EXPECT_EQ(chunks.retained.front().second, (ChunkColumnKey{4, -7}));
    backend.applyGamePacket(packets::SubChunkPacket, "sub");
    EXPECT_EQ(chunks.decodedSub, "sub");
    EXPECT_EQ(chunks.appliedSub, "sub");
    backend.endSnapshot(0);
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 0u);
    EXPECT_FALSE(backend.streamer().drainState().injectionQueuePending);

    chunks.result = FakeNativeChunkInjection::ApplyResult::TargetBusy;
    backend.applyGamePacket(packets::FullChunkData, "busy");
    chunks.result = FakeNativeChunkInjection::ApplyResult::Failed;
    backend.applyGamePacket(packets::SubChunkPacket, "failed");
    EXPECT_EQ(chunks.appliedLevel, "busy");
    EXPECT_EQ(chunks.appliedSub, "failed");
    EXPECT_EQ(backend.streamer().pendingNormalCount(), 2u);
    backend.tickWorldLifecycle(0.05f);
    EXPECT_EQ(
        h.runtime.injectedPackets,
        (decltype(h.runtime.injectedPackets){
            {packets::FullChunkData,  "busy"  },
            {packets::SubChunkPacket, "failed"}
    })
    );

    chunks.receipts = {
        {1, {2, 3}, false}
    };
    auto const deadline = std::chrono::steady_clock::now();
    EXPECT_EQ(backend.drainPendingInjection(deadline, true), ports::InjectionDrainStatus::CompletedYieldOneTick);
    EXPECT_EQ(chunks.deadline, deadline);
    EXPECT_TRUE(chunks.exportSeek);
    core::format::ReplayCompatibilityReport report{};
    backend.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedPackets, 1u);
    EXPECT_EQ(chunks.retained.size(), 1u);
    chunks.holds = true;
    EXPECT_TRUE(backend.chunkInjectionHoldsReplay());
    EXPECT_TRUE(backend.worldState().readerBoundaryPending);
    chunks.receipts = {
        {1, {2, 3}, true}
    };
    EXPECT_FALSE(backend.flushSeekLandingChunks());
    EXPECT_EQ(chunks.retained.size(), 2u);
    backend.setBulkSeekMode(true);
    EXPECT_TRUE(chunks.suppressed);
    backend.setBulkSeekMode(false);
    EXPECT_FALSE(chunks.suppressed);
    backend.clearPendingDispatches();
    EXPECT_EQ(chunks.clears, 1);
    backend.leaveReplayWorld();
    EXPECT_EQ(chunks.releases, 1);
}

TEST(GameRuntimeReplayNativePortsTest, SubChunkRetriesAfterEvictionAndRejectionUntilInjectionSucceeds) {
    fakes::FakePlatformHost            host;
    fakes::ScopedFakePlatformHost      scopedHost(host);
    fakes::FakeGameRuntime             runtime;
    core::replay::ReplayPacketStreamer streamer;
    runtime.autoRunGameThreadTasks = false;
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, {});
    auto const terrain = ports::packetCodec().encodePersistentChunkPackets(
        {.biomesAndBorders = "bio", .subChunks = {{.serializedSubChunk = "data"}}}
    );
    streamer.pushExternalPacket(packets::SubChunkPacket, terrain.subChunkPayload, false, false, false);
    streamer.endExternalSnapshot();

    core::format::ByteBuffer request;
    request.writeVarInt(0);
    request.writeUnsignedVarInt(1);
    for (int i = 0; i < 3; ++i) request.writeByte(0);
    for (int i = 0; i < 3; ++i) request.writeUnsignedInt(0);
    std::array<std::string, 1> const requests{std::move(request.mBuffer)};
    uint64_t                         count{};
    auto                             send = [&] { streamer.tickSubChunkWaves(0.05f, ++count, requests); };
    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    streamer.dispatchInjectBatch(runtime, true);
    ASSERT_EQ(runtime.pendingGameThreadTasks.size(), 1u);
    send();
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);
    runtime.discardGameThreadTasks();
    EXPECT_TRUE(runtime.injectedPackets.empty());

    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    runtime.injectPacketResult = false;
    streamer.dispatchInjectBatch(runtime, true);
    runtime.drainGameThreadTasks();
    EXPECT_EQ(streamer.injectedFailCount(), 1u);

    send();
    ASSERT_EQ(streamer.pendingSubChunkCount(), 1u);
    runtime.injectPacketResult = true;
    streamer.dispatchInjectBatch(runtime, true);
    runtime.drainGameThreadTasks();
    ASSERT_EQ(streamer.injectedOkCount(), 1u);
    ASSERT_EQ(runtime.injectedPackets.size(), 2u);
    EXPECT_EQ(runtime.injectedPackets.front().first, packets::SubChunkPacket);
    EXPECT_EQ(runtime.injectedPackets.front(), runtime.injectedPackets.back());
    send();
    EXPECT_EQ(streamer.pendingSubChunkCount(), 0u);
}

TEST(GameRuntimeReplayNativePortsTest, EntityViewAndObserverCameraPortDelegation) {
    NativeReplay h;
    auto&        backend = h.backend;
    auto&        camera  = h.camera;
    ASSERT_TRUE(backend.enterReplayWorld({}, nullptr));
    std::vector<core::format::EntityMoveSample> const moves{
        {.actorUniqueId = 17, .x = 3}
    };
    backend.applyEntityMoves(moves);
    EXPECT_EQ(h.view.moves, moves);
    backend.applyEntityVisibility({.hideParticles = true}, 1);
    EXPECT_TRUE(h.view.hidden);
    EXPECT_TRUE(camera.particlesHidden);
    backend.clearEntityVisibility();
    EXPECT_FALSE(h.view.hidden);
    EXPECT_FALSE(camera.particlesHidden);
    std::array const samples{ports::ReplayLocalViewSample{.yaw = 45}};
    backend.onLocalViewSamples(samples);
    backend.holdItemUseBetweenTicks();
    backend.beforePreviewTickAdvance(4);
    EXPECT_EQ(h.view.yaw, 45);
    EXPECT_TRUE(h.view.held);
    EXPECT_EQ(h.view.nextPreviewTick, 4);

    auto const captured = backend.captureClientCamera();
    ASSERT_TRUE(captured.has_value());
    EXPECT_EQ(captured->x, 14.5);
    auto pose = captured->toRenderState();
    backend.setObserverPose(pose);
    EXPECT_EQ(camera.pose, pose);
    EXPECT_EQ(camera.pinned, pose);
    EXPECT_EQ(camera.roll, 8);
    pose.roll = -12;
    backend.moveExportObserver(pose);
    EXPECT_EQ(camera.pose, pose);
    EXPECT_EQ(camera.roll, -12);
    EXPECT_EQ(backend.clipCameraRay({2, 0, 0}, {8, 0, 0}).x, 5);
    backend.setSolidSky(true, 0x123456);
    EXPECT_EQ(camera.sky, 0x123456u);
    backend.onLocalCameraOffset({.offsetZ = 6});
    EXPECT_EQ(camera.offset, 6);
    backend.onPlaybackSpeedChanged(1.5f);
    EXPECT_EQ(camera.speed, 1.5f);
    backend.onExportCompatCameraChanged(CameraKeyframeMode::ThirdPerson, "entity:17");
    EXPECT_EQ(camera.mode, CameraKeyframeMode::ThirdPerson);
    EXPECT_EQ(camera.subject, "entity:17");
    backend.publishCompatSnapshot();
    EXPECT_TRUE(camera.snapshot.replayActive);
    EXPECT_EQ(camera.snapshot.playbackSpeed, 1.5);
    backend.enforceReplayWorldTime();
    EXPECT_TRUE(camera.weatherTicked);
    backend.leaveReplayWorld();
    EXPECT_TRUE(h.view.skinRestored);
    EXPECT_TRUE(h.view.hudRestored);
}

} // namespace
} // namespace playback::testing
