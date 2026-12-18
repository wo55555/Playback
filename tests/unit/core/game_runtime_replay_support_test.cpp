#include "fakes/FakeGame.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/model/Vec3.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/EntityVisibilityDiff.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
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

TEST(GameRuntimeReplaySupportTest, RespawnRefreshesFallbackUuidWithoutOverridingPlayerListOrRecorder) {
    fakes::FakePlatformHost            host;
    fakes::ScopedFakePlatformHost      scopedHost(host);
    fakes::FakeGameRuntime             runtime;
    runtime.onGameThread = true;
    core::replay::ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    ports::MinimalAddPlayerSpec player{};
    player.uuid       = {1, 2, 3, 4};
    player.name       = "Alice";
    auto const choice = core::protocol::formatUuidString(player.uuid);
    auto       inject = [&](uint16_t id, std::string_view payload, bool local = false) {
        streamer.pushExternalPacket(id, payload, false, local, false);
        streamer.dispatchInjectBatch(runtime, true);
        runtime.drainGameThreadTasks();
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

} // namespace
} // namespace playback::testing
