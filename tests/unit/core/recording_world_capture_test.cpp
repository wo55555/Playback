#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/recording/WorldCapture.h"
#include "playback/media/ImageCodec.h"
#include "playback/io/ArchiveEntryWriter.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/io/ZipArchive.h"
#include "playback/utils/PathUtf8.h"
#include "fakes/FakeGame.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iterator>
#include <zip.h>

namespace playback::core::recording {
namespace {
namespace ids = protocol::PacketIds;
namespace fake = game::fake;
using Status = RecordingSnapshotStatus;

struct SnapshotStepperTest : ::testing::Test {
    SnapshotStepper          stepper;
    WorldSnapshotStepRequest request;
    SnapshotCaptureCallbacks callbacks;
    int                      enumerations{}, count{6};
    std::vector<int>         scanned, serialized;

    void SetUp() override {
        callbacks.isWorldReady = [] { return true; };
        callbacks.readLocalPose = [] { return LivePoseSample{.valid = true, .hasPosition = true}; };
        callbacks.readDimensionProfile = [](int dim) { return protocol::DimensionProfile{dim, "world", {-32, 192}}; };
        callbacks.captureActorSpawns = [](int, auto const&) { return SnapshotCaptureCallbacks::Packets{}; };
        callbacks.captureLocalPlayer = [](auto const&) { return std::string("player"); };
        callbacks.enumerateLoadedColumns = [this](int, int, int) {
            ++enumerations;
            SnapshotCaptureCallbacks::Columns keys{{0, 0}};
            for (int x = count - 1; x >= 0; --x) keys.emplace_back(x, 0);
            return keys;
        };
        callbacks.readColumnState = [this](int, int x, int) {
            scanned.push_back(x);
            return ColumnState{.loaded = true, .fingerprint = 1};
        };
        callbacks.serializeColumn = [this](int, int x, int z) {
            serialized.push_back(x);
            format::PersistentChunkColumn column;
            column.chunkX = x;
            column.chunkZ = z;
            column.biomesAndBorders = "biomes";
            column.subChunks.emplace_back().allAir = true;
            auto packets = protocol::encodePersistentChunkPackets(column);
            return SerializedColumn{{ids::FullChunkData, packets.levelChunkPayload},
                                    {{ids::SubChunkPacket, packets.subChunkPayload}}, {}};
        };
    }
};

TEST_F(SnapshotStepperTest, ResumesSortedColumnsBeyondOneHundredSlicesUntilExplicitFinish) {
    count = 120;
    request.maxColumnsPerSlice = 1;
    request.timeBudget = std::chrono::seconds(10);
    for (int i = 0; i < 105; ++i) {
        auto result = stepper.stepInitial(request, callbacks);
        ASSERT_EQ(result.status, Status::Pending) << result.error;
        ASSERT_EQ(scanned.size(), static_cast<std::size_t>(i + 1));
        EXPECT_EQ(scanned.back(), i);
        EXPECT_EQ(serialized, scanned);
        EXPECT_EQ(enumerations, 1);
    }
    ++count;
    request.finishNow = true;
    auto result = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(enumerations, 2);
    EXPECT_EQ(result.levelChunkPackets.size(), 121u);
    EXPECT_EQ(serialized.size(), 121u);
}

TEST_F(SnapshotStepperTest, BudgetsCacheHitsAndRevisitsDirtyColumnsWithoutRestarting) {
    request.timeBudget = std::chrono::seconds(10);
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    EXPECT_EQ(serialized, (std::vector<int>{0, 1, 2, 3}));
    auto initial = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(initial.status, Status::Ready) << initial.error;
    stepper.notifyCommitted(initial);
    scanned.clear();
    serialized.clear();
    request.timeBudget = std::chrono::milliseconds::zero();
    ASSERT_TRUE(stepper.beginRotation(request));
    for (int i = 0; i < count; ++i) {
        ASSERT_EQ(stepper.stepRotation(request, false, callbacks).status, Status::Pending);
        if (!i) {
            stepper.markColumnDirty(0, 0, 0);
            stepper.markColumnDirty(0, 0, 0);
            stepper.markColumnDirty(1, 2, 0);
        }
        ASSERT_EQ(scanned.size(), static_cast<std::size_t>(i + 1));
        EXPECT_EQ(scanned.back(), i);
        EXPECT_TRUE(serialized.empty());
    }
    ASSERT_EQ(stepper.stepRotation(request, false, callbacks).status, Status::Pending);
    EXPECT_EQ(serialized, std::vector<int>{0});
    scanned.clear();
    for (int i = 0; i < count - 1; ++i) {
        ASSERT_EQ(stepper.stepRotation(request, false, callbacks).status, Status::Pending);
        ASSERT_EQ(scanned.size(), static_cast<std::size_t>(i + 1));
        EXPECT_EQ(scanned.back(), i);
    }
    auto result = stepper.stepRotation(request, false, callbacks);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(enumerations, 2);
    EXPECT_EQ(serialized, std::vector<int>{0});
    EXPECT_EQ(result.levelChunkPackets.size(), 6u);
}

TEST_F(SnapshotStepperTest, ChestLidTileEventRefreshesOnlyCenterAndFourNeighbors) {
    using Columns = SnapshotCaptureCallbacks::Columns;
    callbacks.enumerateLoadedColumns = [](int, int, int) {
        return Columns{{0, 0}, {-1, 0}, {0, -1}, {0, 1}, {1, 0}, {1, 1}};
    };
    Columns refreshed;
    callbacks.serializeColumn = [&, serialize = callbacks.serializeColumn](int dim, int x, int z) {
        refreshed.emplace_back(x, z);
        return serialize(dim, x, z);
    };
    request.finishNow = true;
    auto initial = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(initial.status, Status::Ready) << initial.error;
    stepper.notifyCommitted(initial);
    refreshed.clear();
    // Block (8, 64, 8), type 1, data 1: away from every chunk edge.
    stepper.markColumnsDirtyFromPacket(ids::TileEvent, "\x10\x40\x10\x02\x02", 0);
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Ready);
    std::ranges::sort(refreshed);
    EXPECT_EQ(refreshed, (Columns{{-1, 0}, {0, -1}, {0, 0}, {0, 1}, {1, 0}}));
}

TEST_F(SnapshotStepperTest, TruncatedTileEventInvalidatesAllCachedColumns) {
    request.finishNow = true;
    auto initial = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(initial.status, Status::Ready) << initial.error;
    stepper.notifyCommitted(initial);
    serialized.clear();
    stepper.markColumnsDirtyFromPacket(ids::TileEvent, "\x10\x40\x10\x02\x80", 0); // Incomplete data varint.
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Ready);
    EXPECT_EQ(serialized, (std::vector<int>{0, 1, 2, 3, 4, 5}));
}

TEST_F(SnapshotStepperTest, VerifiesUnloadedChangedAndNewlyReadyColumnsWithoutNotifications) {
    count = 4;
    request.timeBudget = std::chrono::seconds(10);
    request.maxColumnsPerSlice = 1;
    bool changed = false;
    callbacks.readColumnState = [&](int, int x, int) {
        if (x == (changed ? 0 : 1)) return ColumnState{};
        return ColumnState{.loaded = true, .fingerprint = changed && x == 2 ? 2 : 1};
    };
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    ASSERT_EQ(serialized, (std::vector<int>{0, 2}));
    changed = true;
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    EXPECT_EQ(serialized, (std::vector<int>{0, 2, 3}));
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    EXPECT_EQ(serialized, (std::vector<int>{0, 2, 3, 1}));
    auto result = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(result.levelChunkPackets.size(), 3u);
    EXPECT_EQ(serialized, (std::vector<int>{0, 2, 3, 1, 2}));
    stepper.notifyCommitted(result);
    serialized.clear();
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Ready);
    EXPECT_TRUE(serialized.empty());
}

TEST_F(SnapshotStepperTest, NotReadyDiscardsStagedColumnsAndQueuedRefreshes) {
    request.timeBudget = std::chrono::seconds(10);
    request.maxColumnsPerSlice = 1;
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    stepper.markColumnDirty(0, 5, 0);
    callbacks.isWorldReady = [] { return false; };
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::NotReady);
    callbacks.isWorldReady = [] { return true; };
    callbacks.enumerateLoadedColumns = [this](int, int, int) {
        ++enumerations;
        return SnapshotCaptureCallbacks::Columns{{7, 0}};
    };
    auto result = stepper.stepInitial(request, callbacks);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(enumerations, 2);
    EXPECT_EQ(serialized, (std::vector<int>{0, 7}));
    EXPECT_EQ(result.levelChunkPackets.size(), 1u);
}

TEST_F(SnapshotStepperTest, ContinuouslyDirtyColumnsTakeTurnsAndFinishWithinRefreshLimit) {
    count = 3;
    request.timeBudget = std::chrono::seconds(10);
    request.maxColumnsPerSlice = 1;
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    ASSERT_EQ(stepper.stepInitial(request, callbacks).status, Status::Pending);
    ASSERT_EQ(serialized, (std::vector<int>{0, 1}));
    WorldSnapshotStepResult result;
    for (int slice = 0; slice < 5; ++slice) {
        stepper.markColumnDirty(0, 0, 0);
        stepper.markColumnDirty(0, 1, 0);
        result = stepper.stepInitial(request, callbacks);
        ASSERT_EQ(result.status, slice == 4 ? Status::Ready : Status::Pending) << result.error;
        EXPECT_EQ(serialized.size(), static_cast<std::size_t>(slice + 3));
    }
    EXPECT_EQ(serialized, (std::vector<int>{0, 1, 2, 0, 1, 0, 1}));
    EXPECT_EQ(result.levelChunkPackets.size(), 3u);
    EXPECT_EQ(enumerations, 1);
}

struct WorldCaptureTest : ::testing::Test {
    fake::ScopedFakeContext ctx;
    WorldCapture capture{*ctx};
    game::SessionState session;
    fake::RecordingInputs inputs;
    std::string error;

    void enterWorld() {
        fake::setAllCapabilitiesAvailable(ctx,true);
        session.guard = {1,42,0};
        session.inWorld = session.worldReady = session.playerAvailable = true;
        session.clientAvailable = session.readyToRender = session.networkReady = true;
        session.worldName = "Test world";
        session.localIdentityTrusted = true;
        session.localRuntimeId = 123;
        session.localActorId = 42;
        fake::setSessionState(ctx,session);
        inputs.protocolVersion = 944;
        inputs.profiles[0] = {0,"Overworld",{-32,192}};
        inputs.localActor = game::ActorState{.uniqueId=42,.runtimeId=123,.displayName="Recorder",.position={25,65,7},.isPlayer=true};
        format::ByteBuffer registry;
        registry.writeUnsignedVarInt(1);
        registry.writeString("minecraft:stone");
        registry.write(std::string("\x01\0\0\0\x0a\0\0",7).data(),7);
        inputs.itemRegistry = registry.mBuffer;
        fake::setRecordingInputs(ctx,inputs);
    }
    void start() {
        enterWorld();
        capture.onRecordingStarted(session,{17,{}});
    }
    void expectWorldState(
        WorldSnapshotStepResult const& bundle, int32_t time, int32_t rain, int32_t thunder, int32_t expectedMode
    ) {
        auto const& packets = bundle.entityPackets;
        auto const id = &format::SerializedPacket::packetId;
        ASSERT_EQ(std::ranges::count(packets, ids::SetTime, id), 1);
        auto const clock = protocol::parseSetTime(std::ranges::find(packets, ids::SetTime, id)->payload);
        ASSERT_TRUE(clock);
        EXPECT_EQ(clock->time, time);

        ASSERT_EQ(std::ranges::count(packets, ids::UpdatePlayerGameType, id), 1);
        int64_t target{};
        auto const mode = protocol::extractUpdatePlayerGameType(
            std::ranges::find(packets, ids::UpdatePlayerGameType, id)->payload, &target
        );
        ASSERT_TRUE(mode);
        EXPECT_EQ(*mode, expectedMode);
        EXPECT_EQ(target, protocol::kRecordedPlayerUniqueId);

        ASSERT_EQ(std::ranges::count(packets, ids::GameRulesChanged, id), 1);
        auto const rules = protocol::parseGameRulesChanged(std::ranges::find(packets, ids::GameRulesChanged, id)->payload);
        ASSERT_TRUE(rules);
        ASSERT_EQ(rules->rules.size(), 2u);
        EXPECT_EQ(rules->rules[0].name, "dodaylightcycle");
        EXPECT_EQ(rules->rules[0].type, protocol::GameRuleType::Bool);
        EXPECT_EQ(rules->rules[0].boolValue, inputs.world.daylightCycle);
        EXPECT_EQ(rules->rules[1].name, "doweathercycle");
        EXPECT_EQ(rules->rules[1].type, protocol::GameRuleType::Bool);
        EXPECT_EQ(rules->rules[1].boolValue, inputs.world.weatherCycle);

        ASSERT_EQ(std::ranges::count(packets, ids::LevelEvent, id), 2);
        bool sawRain = false, sawThunder = false;
        for (auto const& packet : packets) {
            if (packet.packetId != ids::LevelEvent) continue;
            auto const event = protocol::parseLevelEvent(packet.payload);
            ASSERT_TRUE(event);
            if (event->eventId == (rain > 0 ? 3001 : 3003)) {
                sawRain = true;
                EXPECT_EQ(event->data, rain);
            } else if (event->eventId == (thunder > 0 ? 3002 : 3004)) {
                sawThunder = true;
                EXPECT_EQ(event->data, thunder);
            }
        }
        EXPECT_TRUE(sawRain);
        EXPECT_TRUE(sawThunder);
    }
    void addColumn(int x = 0, int z = 0) {
        format::PersistentChunkColumn column;
        column.chunkX = x;
        column.chunkZ = z;
        column.biomesAndBorders = "biomes";
        column.subChunks.emplace_back().allAir = true;
        auto packets = protocol::encodePersistentChunkPackets(column);
        auto& col = inputs.columns[{x, z}];
        col.state.fingerprint=1;
        col.data.level={ids::FullChunkData,packets.levelChunkPayload};
        col.data.subs={{ids::SubChunkPacket,packets.subChunkPayload}};
        col.data.persistentChunk=format::encodePersistentChunkColumn(column);
        fake::setRecordingInputs(ctx,inputs);
    }
};

TEST_F(WorldCaptureTest, MapsCapabilitiesAndGatesPersistentAndAsyncSupportOnWorldSnapshots) {
    auto caps = capture.capabilities();
    EXPECT_FALSE(caps.packetCapture);
    EXPECT_FALSE(caps.packetCodec);
    EXPECT_FALSE(caps.clientTick);
    EXPECT_TRUE(caps.passivePacketCache);
    EXPECT_TRUE(caps.requireInWorldToStart);
    EXPECT_FALSE(caps.supportsPersistentCrossVersion);
    EXPECT_FALSE(caps.supportsResourcePackEmbed);
    EXPECT_FALSE(caps.supportsAsyncExport);

    game::CapabilitySnapshot available;
    available.packetCapture.available    = true;
    available.packEmbedding.available    = true;
    available.asyncExport.available      = true;
    available.persistentChunks.available = true;
    game::fake::setCapabilities(ctx, available);
    caps = capture.capabilities();
    EXPECT_TRUE(caps.packetCapture);
    EXPECT_TRUE(caps.supportsResourcePackEmbed);
    EXPECT_FALSE(caps.packetCodec);
    EXPECT_FALSE(caps.clientTick);
    EXPECT_FALSE(caps.supportsAsyncExport);
    EXPECT_FALSE(caps.supportsPersistentCrossVersion);

    available.worldSnapshot.available = true;
    available.packetCodec.available   = true;
    available.clientTick.available    = true;
    game::fake::setCapabilities(ctx, available);
    caps = capture.capabilities();
    EXPECT_TRUE(caps.packetCodec);
    EXPECT_TRUE(caps.clientTick);
    EXPECT_TRUE(caps.requireInWorldToStart);
    EXPECT_TRUE(caps.supportsPersistentCrossVersion);
    EXPECT_TRUE(caps.supportsAsyncExport);
}

TEST_F(WorldCaptureTest, WaitsForLoadingAndDimensionAckBeforeRequestingSnapshot) {
    start();
    auto step = [&](bool pending) {
        fake::setSessionState(ctx,session);
        return capture.stepInitialSnapshot(false,pending).status;
    };
    for (auto flag : {&game::SessionState::inWorld,&game::SessionState::playerAvailable,&game::SessionState::clientAvailable,&game::SessionState::readyToRender,&game::SessionState::worldReady}) {
        session.*flag=false;
        EXPECT_EQ(step(false),Status::NotReady);
        EXPECT_EQ(step(true),Status::NotReady);
        session.*flag=true;
    }
    for (auto flag : {&game::SessionState::loadingScreenVisible,&game::SessionState::waitingForDimensionAck}) {
        session.*flag=true;
        EXPECT_EQ(step(false),Status::NotReady);
        EXPECT_EQ(capture.stepRotationSnapshot(false).status,Status::NotReady);
        session.*flag=false;
    }
    session.guard.dimensionId=-1;
    EXPECT_EQ(step(false),Status::NotReady);
    session.guard.dimensionId=0;
    EXPECT_EQ(step(false),Status::Ready);
    EXPECT_EQ(capture.currentLocalPlayerRuntimeId(),123);
    EXPECT_EQ(capture.currentDimension().minHeight,-32);
    EXPECT_EQ(capture.currentDimension().maxHeight,192);
}

TEST_F(WorldCaptureTest, ReenumeratesColumnsAfterLoadingInterruptsInitialSnapshot) {
    start();
    for (int x = 0; x < 6; ++x)
        for (int z = 0; z < 6; ++z) addColumn(x, z);
    ASSERT_EQ(capture.stepInitialSnapshot(false, false).status, Status::Pending);
    ASSERT_GT(std::ranges::count(fake::traceSnapshot(ctx), "serializeColumn"), 0);

    session.loadingScreenVisible = true;
    fake::setSessionState(ctx, session);
    ASSERT_EQ(capture.stepInitialSnapshot(false, false).status, Status::NotReady);

    inputs.columns.clear();
    addColumn(7);
    session.loadingScreenVisible = false;
    fake::setSessionState(ctx, session);
    fake::clearTrace(ctx);
    auto result = capture.stepInitialSnapshot(false, false);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "enumerateLoadedColumns"), 1);
    if (result.status == Status::Pending) result = capture.stepInitialSnapshot(false, false);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    ASSERT_EQ(result.levelChunkPackets.size(), 1u);
    EXPECT_EQ(result.levelChunkPackets.front().payload, inputs.columns.begin()->second.data.level.payload);
}

TEST_F(WorldCaptureTest, CachesIdleAndPausedPacketsAndForwardsCaptureControls) {
    enterWorld();
    testing::ScopedTempDir dir;
    // The archive writer resolves its temporary directory through the active context.
    struct RestoreStorage {
        game::StoragePaths previous;
        ~RestoreStorage() { fake::setStoragePaths(game::activeContext(), previous); }
    } restore{std::get<game::StoragePaths>(game::system::storagePaths(game::activeContext()))};
    auto const root = util::pathToUtf8(dir.path());
    fake::setStoragePaths(game::activeContext(), {.root = root, .replays = root});
    Recorder recorder(ctx,dir.path());
    recorder.onSessionChanged(session);
    auto& cache=recorder.capture();
    EXPECT_EQ(recorder.captureMode(),game::PacketCaptureMode::Passive);
    cache.onPassiveObservedPacket(ids::FullChunkData,"ignored");
    EXPECT_FALSE(cache.hasPassiveCacheData());
    cache.onPassiveObservedPacket(ids::SetTime,"day");
    EXPECT_TRUE(cache.hasPassiveCacheData());
    cache.clearPassiveCache();
    EXPECT_FALSE(cache.hasPassiveCacheData());
    ASSERT_TRUE(recorder.startRecording(&error)) << error;
    EXPECT_EQ(recorder.captureMode(),game::PacketCaptureMode::Recording);
    ASSERT_TRUE(recorder.pause());
    EXPECT_EQ(recorder.captureMode(),game::PacketCaptureMode::Paused);
    recorder.onPacket({.guard=session.guard,.packetId=ids::SetTime,.payload="night"});
    recorder.onTick({1,0.05,50000000,session.guard,{}});
    ASSERT_TRUE(recorder.resume());
    EXPECT_TRUE(cache.hasPassiveCacheData());
    EXPECT_EQ(recorder.captureMode(),game::PacketCaptureMode::Recording);
    recorder.onTick({2, 0.05, 100'000'000, session.guard, {}});
    ASSERT_TRUE(recorder.isRecording());
    auto const baseline = recorder.recordedPacketCount();
    format::ByteBuffer time;
    time.writeVarInt(6000);
    recorder.onPacket({.guard = session.guard, .packetId = ids::SetTime, .payload = time.mBuffer});
    recorder.onPacket({.guard = session.guard, .packetId = ids::SetTime, .payload = time.mBuffer, .synthetic = true});
    recorder.onTick({3, 0.05, 150'000'000, session.guard, {}});
    EXPECT_EQ(recorder.recordedPacketCount(), baseline + 1);

    recorder.onPacket({.guard = session.guard, .packetId = ids::SetTime, .payload = {}});
    recorder.onTick({4, 0.05, 200'000'000, session.guard, {}});
    EXPECT_EQ(recorder.recordedPacketCount(), baseline + 1);
    recorder.onPacket({.guard = session.guard, .packetId = ids::ClientboundCloseScreen, .payload = {}});
    recorder.onTick({5, 0.05, 250'000'000, session.guard, {}});
    EXPECT_EQ(recorder.recordedPacketCount(), baseline + 2);
    recorder.discard();
    EXPECT_EQ(recorder.captureMode(),game::PacketCaptureMode::Passive);
    cache.onWorldSessionChanged({1,43,0});
    EXPECT_FALSE(cache.hasPassiveCacheData());
}

TEST_F(WorldCaptureTest, StepsInitialSnapshotAndCommitsConvertedPackets) {
    start();
    session.gameType = 1;
    fake::setSessionState(ctx, session);
    inputs.world.timeOfDay = 13000;
    inputs.world.daylightCycle = false;
    inputs.world.rainLevel = 0.5f;
    inputs.world.lightningLevel = 0.25f;
    EXPECT_EQ(capture.stepInitialSnapshot(false,true).status,Status::NotReady);
    protocol::MinimalAddPlayerSpec player;
    player.uniqueId=91; player.runtimeId=191; player.uuid[0]=22;
    auto spawn=protocol::encodeMinimalAddPlayer(player);
    inputs.actors.push_back({.uniqueId=91,.runtimeId=191,.isPlayer=true,.spawnPacket=game::Packet{ids::AddPlayer,spawn}});
    addColumn();
    auto bundle=capture.stepInitialSnapshot(true,true);
    ASSERT_EQ(bundle.status,Status::Ready) << bundle.error;
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "captureActorStates"), 1);
    ASSERT_EQ(bundle.configurationPackets.size(),1u);
    EXPECT_EQ(bundle.configurationPackets.front().payload,inputs.itemRegistry);
    auto const& data=inputs.columns.begin()->second.data;
    ASSERT_EQ(bundle.levelChunkPackets.size(),1u);
    EXPECT_EQ(bundle.levelChunkPackets.front().payload,data.level.payload);
    ASSERT_EQ(bundle.subChunkPackets.size(),1u);
    EXPECT_EQ(bundle.subChunkPackets.front().payload,data.subs.front().payload);
    expectWorldState(bundle, 13000, 32767, 16383, 1);
    auto const actor = std::ranges::find(bundle.entityPackets, ids::AddPlayer, &format::SerializedPacket::packetId);
    ASSERT_TRUE(actor != bundle.entityPackets.end());
    EXPECT_EQ(actor->payload, spawn);
    ASSERT_TRUE(bundle.localPlayerPayload);
    auto local=protocol::parseAddPlayerHeader(*bundle.localPlayerPayload);
    ASSERT_TRUE(local);
    EXPECT_EQ(local->runtimeId,protocol::kRecordedPlayerRuntimeId);
    EXPECT_EQ(local->uuid,protocol::kSyntheticRecordedPlayerUuid);
    EXPECT_FLOAT_EQ(bundle.context.x,25.f);
    EXPECT_EQ(bundle.persistentChunks,std::vector<std::string>{data.persistentChunk});
    capture.onChunkSnapshotCommitted(bundle);
    fake::clearTrace(ctx);
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    EXPECT_EQ(capture.stepRotationSnapshot(true).status,Status::Ready);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx),"serializeColumn"),0);
}

TEST_F(WorldCaptureTest, CountsUnresolvedSeedOnlyWhenDimensionTerrainIsReady) {
    start();
    capture.onPassiveObservedPacket(ids::PlayerSkin, "unresolved");
    ASSERT_EQ(capture.stepInitialSnapshot(false, true).status, Status::NotReady);
    EXPECT_EQ(capture.sensitivePacketStats().droppedUnresolvedCount, 0u);
    addColumn();
    auto result = capture.stepInitialSnapshot(false, true);
    for (int i = 0; i < 16 && result.status == Status::Pending; ++i) {
        result = capture.stepInitialSnapshot(false, true);
    }
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(capture.sensitivePacketStats().droppedUnresolvedCount, 1u);
}

TEST_F(WorldCaptureTest, PassiveSeedSkipsCachedTerrainAndRemapsOnlyAtSnapshotCompletion) {
    start();
    addColumn();
    auto const& data = inputs.columns.begin()->second.data;
    PassiveWorldCache cache;
    cache.observePacket(ids::FullChunkData, data.level.payload);
    cache.observePacket(ids::SubChunkPacket, data.subs.front().payload);
    cache.observePacket(ids::SetTime, protocol::encodeSetTime(1200));
    ASSERT_EQ(cache.collectSnapshot().chunkPackets.size(), 2u);
    auto seed = cache.collectSnapshot({}, 0, {}, {}, false);
    EXPECT_TRUE(seed.chunkPackets.empty());
    EXPECT_EQ(seed.fullChunkCount, 0u);
    EXPECT_EQ(seed.subChunkCount, 0u);
    ASSERT_EQ(seed.snapshotGamePackets.size(), 1u);
    EXPECT_EQ(seed.snapshotGamePackets.front().packetId, ids::SetTime);

    session.localPlayerUuid = std::array<uint8_t, 16>{7};
    fake::setSessionState(ctx, session);
    int remaps{};
    inputs.nativeRemap = [&](uint16_t, std::string_view bytes, auto const&, auto) {
        ++remaps;
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Remapped, std::string(bytes) + "!"};
    };
    fake::setRecordingInputs(ctx, inputs);
    capture.onPassiveObservedPacket(ids::FullChunkData, data.level.payload);
    capture.onPassiveObservedPacket(ids::SubChunkPacket, data.subs.front().payload);
    capture.onPassiveObservedPacket(ids::ItemRegistryPacket, inputs.itemRegistry);
    capture.onPassiveObservedPacket(ids::PlayerList, "list");
    capture.onPassiveObservedPacket(ids::PlayerSkin, "skin");
    capture.onPassiveObservedPacket(ids::PlayerSkin, "invalid", 99u);
    ASSERT_TRUE(capture.beginRotationSnapshot(&error)) << error;
    EXPECT_EQ(remaps, 0);
    ASSERT_EQ(capture.stepRotationSnapshot(false).status, Status::Pending);
    EXPECT_EQ(remaps, 0);
    EXPECT_EQ(capture.sensitivePacketStats().droppedFailedCount, 0u);
    capture.onPassiveObservedPacket(ids::SetTime, protocol::encodeSetTime(9000));
    auto result = capture.stepRotationSnapshot(false);
    ASSERT_EQ(result.status, Status::Ready) << result.error;
    EXPECT_EQ(remaps, 2);
    EXPECT_EQ(capture.sensitivePacketStats().droppedFailedCount, 1u);
    EXPECT_EQ(result.levelChunkPackets.size(), 1u);
    EXPECT_EQ(result.subChunkPackets.size(), 1u);
    ASSERT_EQ(result.configurationPackets.size(), 1u);
    EXPECT_EQ(result.configurationPackets.front().payload, inputs.itemRegistry);
    EXPECT_EQ(std::ranges::count(result.entityPackets, "list!", &format::SerializedPacket::payload), 1);
    EXPECT_EQ(std::ranges::count(result.entityPackets, "skin!", &format::SerializedPacket::payload), 1);
    expectWorldState(result, 9000, 0, 0, 0); // Unknown session mode defaults to survival without StartGame.
}

TEST_F(WorldCaptureTest, DiscardsPendingRotationAndCompletesReplacementOnFinalPass) {
    start();
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    EXPECT_EQ(capture.stepRotationSnapshot(false).status,Status::Pending);
    capture.discardRotationSnapshot();
    EXPECT_EQ(capture.stepRotationSnapshot(true).status,Status::Failed);
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    inputs.localActor->displayName="rotated";
    fake::setRecordingInputs(ctx,inputs);
    auto bundle=capture.stepRotationSnapshot(true);
    ASSERT_EQ(bundle.status,Status::Ready) << bundle.error;
    ASSERT_TRUE(bundle.localPlayerPayload);
    auto local=protocol::parseAddPlayerHeader(*bundle.localPlayerPayload);
    ASSERT_TRUE(local);
    EXPECT_EQ(local->name,"rotated");
}

TEST_F(WorldCaptureTest, InheritedModePrefersWorldDefaultOverStartGamePlayerMode) {
    start();
    auto checkMode = [&](int32_t sessionMode, int32_t worldMode, int32_t expected) {
        session.gameType = sessionMode;
        fake::setSessionState(ctx, session);
        format::ByteBuffer packet;
        packet.writeVarInt64(inputs.localActor->uniqueId);
        packet.writeUnsignedVarInt64(inputs.localActor->runtimeId);
        packet.writeVarInt(1); // Player joined in Creative.
        for (int i = 0; i < 5; ++i) packet.writeFloat(0.f);
        packet.writeUnsignedInt64(7);
        packet.writeByte(0);
        packet.writeByte(0);
        packet.writeString("minecraft:plains");
        packet.writeVarInt(0); // Dimension.
        packet.writeVarInt(1); // Generator.
        packet.writeVarInt(worldMode);
        packet.writeBool(false);
        for (int i = 0; i < 4; ++i) packet.writeVarInt(0); // Difficulty and spawn.
        packet.writeBool(false);
        packet.writeVarInt(0);
        for (int i = 0; i < 3; ++i) packet.writeBool(false);
        packet.writeVarInt(-1);
        packet.writeUnsignedVarInt(0);
        packet.writeBool(false);
        packet.writeString("");
        packet.writeFloat(0.f);
        packet.writeFloat(0.f);
        packet.writeUnsignedVarInt(0); // No game rules.
        capture.onPassiveObservedPacket(ids::StartGame, packet.mBuffer);
        ASSERT_TRUE(capture.beginRotationSnapshot(&error)) << error;
        auto const bundle = capture.stepRotationSnapshot(true);
        ASSERT_EQ(bundle.status, Status::Ready) << bundle.error;
        auto const mode = std::ranges::find(
            bundle.entityPackets, ids::UpdatePlayerGameType, &format::SerializedPacket::packetId
        );
        ASSERT_NE(mode, bundle.entityPackets.end());
        EXPECT_EQ(protocol::extractUpdatePlayerGameType(mode->payload), expected);
    };
    checkMode(5, 2, 2); // Inherit Adventure.
    checkMode(5, 5, 1); // Unknown world mode falls back to Creative.
    checkMode(6, 0, 6); // Explicit Spectator overrides Survival.
}

TEST_F(WorldCaptureTest, MinimalLocalSpawnUsesMatchingPlayerListNameBeforeDefault) {
    start();
    auto expectSpawnName = [&](char const* displayName, char const* expected) {
        inputs.localActor->displayName = displayName;
        fake::setRecordingInputs(ctx, inputs);
        ASSERT_TRUE(capture.beginRotationSnapshot(&error)) << error;
        auto const bundle = capture.stepRotationSnapshot(true);
        ASSERT_EQ(bundle.status, Status::Ready) << bundle.error;
        ASSERT_TRUE(bundle.localPlayerPayload);
        auto const spawn = protocol::parseAddPlayerHeader(*bundle.localPlayerPayload);
        ASSERT_TRUE(spawn);
        EXPECT_EQ(spawn->name, expected) << displayName;
    };
    expectSpawnName("", "Player");

    format::ByteBuffer startGame;
    startGame.writeVarInt64(inputs.localActor->uniqueId);
    startGame.writeUnsignedVarInt64(inputs.localActor->runtimeId);
    startGame.writeVarInt(0);
    for (int i = 0; i < 5; ++i) startGame.writeFloat(0.f); // Position and rotation.
    capture.onPassiveObservedPacket(ids::StartGame, startGame.mBuffer);

    std::array<uint8_t, 16> const uuid{7};
    format::ByteBuffer list;
    list.writeUnsignedVarInt(1);
    list.writeByte(1);
    list.writeByte(0); // Add entry.
    list.write(uuid.data(), uuid.size());
    list.writeVarInt64(inputs.localActor->uniqueId);
    list.writeString("Alex");
    capture.onPassiveObservedPacket(ids::PlayerList, list.mBuffer);

    expectSpawnName("", "Alex");
    expectSpawnName("__playback_12345678-1234-5678-9abc-def012345678", "Alex");
}

TEST_F(WorldCaptureTest, SeedsPassiveSnapshotsFromLivePoseAndLatestCachedTime) {
    enterWorld();
    game::CameraPose view{{3,65,7},30,10,0,80,true};
    inputs.camera=game::RenderedCamera{view,view};
    inputs.playerPose = game::PlayerPose{3, 65, 7, 30, 10, 80, true, true, true, true};
    inputs.world.weatherCycle = false;
    fake::setRecordingInputs(ctx,inputs);
    capture.onPassiveObservedPacket(ids::SetTime, protocol::encodeSetTime(6000));
    capture.onRecordingStarted(session,{17,{}});
    auto bundle=capture.stepInitialSnapshot(false,false);
    ASSERT_EQ(bundle.status,Status::Ready) << bundle.error;
    expectWorldState(bundle, 6000, 0, 0, 0);
    EXPECT_TRUE(bundle.context.hasView);
    EXPECT_FLOAT_EQ(bundle.context.y,65.f);
    EXPECT_FLOAT_EQ(bundle.context.fov,80.f);
    ASSERT_TRUE(bundle.localPlayerPayload);
    capture.onPassiveObservedPacket(ids::SetTime, protocol::encodeSetTime(18000));
    ASSERT_TRUE(capture.beginRotationSnapshot(&error));
    bundle=capture.stepRotationSnapshot(true);
    ASSERT_EQ(bundle.status,Status::Ready);
    expectWorldState(bundle, 18000, 0, 0, 0);
}

TEST_F(WorldCaptureTest, AbortsStagingAndPromotesOnlyCommittedDimensionUpdates) {
    start();
    auto observe=[&](int dim,int x){
        session.guard.dimensionId=dim;
        fake::setSessionState(ctx,session);
        inputs.persistentUpdates.blocks={{.x=x}};
        fake::setRecordingInputs(ctx,inputs);
        std::string payload="block";
        ASSERT_TRUE(capture.filterObservedPacket(ids::UpdateBlock,payload));
    };
    capture.beginDimensionTransitionStaging(1);
    observe(1,1);
    capture.abortDimensionTransitionStaging();
    observe(0,2);
    capture.partitionDimensionTransition(0,2,false);
    observe(2,3);
    RecordingTickDelta delta;
    capture.collectPendingPacketsDelta(delta);
    EXPECT_TRUE(delta.persistentBlockUpdates.empty());
    capture.commitDimensionTransition(2);
    capture.onDimensionChanged(0,2);
    capture.collectPendingPacketsDelta(delta);
    EXPECT_EQ(delta.persistentBlockDimension,2);
    EXPECT_EQ(delta.persistentBlockUpdates,inputs.persistentUpdates.blocks);
}

TEST_F(WorldCaptureTest, DrainsTerrainAndPendingPacketsOnceAndSamplesRelativeToPinnedPose) {
    enterWorld();
    auto caps = game::client::capabilities(*ctx);
    caps.persistentChunks.available = false;
    fake::setCapabilities(ctx, caps);
    capture.onRecordingStarted(session, {17, {}});
    inputs.persistentUpdates.blocks={{.x=42}};
    inputs.nativeRemap = [](uint16_t, std::string_view bytes, auto const&, auto) {
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Remapped, std::string(bytes)};
    };
    inputs.actors.push_back({.uniqueId = 91, .runtimeId = 191, .spawnPacket = game::Packet{ids::AddActor, "spawn"}});
    game::CameraPose view{{10,72,12},45,5,0,75,true};
    inputs.camera = game::RenderedCamera{view, {}};
    inputs.playerPose=game::PlayerPose{10,72,12,45,5,75,true};
    addColumn();
    std::string cached(15,'\0');
    cached[4]=cached[5]=1; // Cache flag, one 64-bit hash, empty payload.
    EXPECT_FALSE(capture.filterObservedPacket(ids::FullChunkData,cached));
    EXPECT_EQ(capture.terrainStats().deferredTerrainReconstructions,1u);
    caps.persistentChunks.available = true;
    fake::setCapabilities(ctx, caps);
    capture.drainTerrain();
    RecordingTickDelta delta;
    capture.flushDeferredTerrainBeforeTick(delta.packets,delta.persistentChunks);
    capture.flushDeferredTerrainBeforeTick(delta.packets,delta.persistentChunks);
    ASSERT_EQ(delta.packets.size(),2u);
    EXPECT_EQ(delta.packets.front().payload,inputs.columns.begin()->second.data.level.payload);
    EXPECT_EQ(delta.persistentChunks,std::vector<std::string>{inputs.columns.begin()->second.data.persistentChunk});
    std::string payload="block";
    ASSERT_TRUE(capture.filterObservedPacket(ids::UpdateBlock,payload));
    capture.collectPendingPacketsDelta(delta);
    EXPECT_EQ(delta.persistentBlockUpdates,inputs.persistentUpdates.blocks);
    capture.collectPendingPacketsDelta(delta);
    EXPECT_TRUE(delta.persistentBlockUpdates.empty());
    LivePoseSample const pinned{8,69,12,30,2,70,true};
    capture.collectTickStateDelta(delta,&pinned);
    EXPECT_TRUE(delta.failure.empty());
    auto local=std::ranges::find(delta.entityMoves,protocol::kRecordedPlayerUniqueId,&format::EntityMoveSample::actorUniqueId);
    ASSERT_NE(local,delta.entityMoves.end());
    EXPECT_FLOAT_EQ(local->yaw,pinned.yaw);
    EXPECT_TRUE(std::ranges::any_of(delta.entityMoves,[](auto const& m){return m.actorUniqueId==91;}));
    ASSERT_TRUE(delta.cameraSample);
    EXPECT_FALSE(delta.cameraSample->hasView);
    EXPECT_FLOAT_EQ(delta.cameraSample->offsetX,2.f);
    EXPECT_FLOAT_EQ(delta.cameraSample->offsetY,3.f);

    inputs.camera = game::RenderedCamera{view, view};
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta sleeping;
    capture.collectTickStateDelta(sleeping, &pinned);
    EXPECT_TRUE(sleeping.failure.empty());
    ASSERT_TRUE(sleeping.cameraSample);
    EXPECT_TRUE(sleeping.cameraSample->hasView);
    EXPECT_FLOAT_EQ(sleeping.cameraSample->offsetX, 0.f);
    EXPECT_FLOAT_EQ(sleeping.cameraSample->offsetY, 0.f);
    EXPECT_FLOAT_EQ(sleeping.cameraSample->offsetZ, 0.f);
    EXPECT_FLOAT_EQ(sleeping.cameraSample->viewYaw, 45.f);
}

TEST_F(WorldCaptureTest, TracksMovesWithoutSyntheticSpawnAndRejectsConflictingIdentities) {
    start();
    inputs.nativeRemap = [](uint16_t, std::string_view bytes, auto const&, auto) {
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Remapped, std::string(bytes)};
    };
    inputs.actors = {
        {.uniqueId = 91, .runtimeId = 191},
        {.uniqueId = 91, .runtimeId = 192, .spawnPacket = game::Packet{ids::AddActor, "same unique"}},
        {.uniqueId = 92, .runtimeId = 191, .spawnPacket = game::Packet{ids::AddActor, "same runtime"}},
    };
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta first;
    capture.collectTickStateDelta(first, nullptr);
    ASSERT_TRUE(first.failure.empty()) << first.failure;
    EXPECT_TRUE(first.packets.empty());
    auto const actorId = &format::EntityMoveSample::actorUniqueId;
    EXPECT_EQ(std::ranges::count(first.entityMoves, 91, actorId), 1);
    EXPECT_EQ(std::ranges::count(first.entityMoves, 92, actorId), 0);

    inputs.actors.front().position.x = 12.f;
    inputs.actors.front().spawnPacket = game::Packet{ids::AddActor, "late spawn"};
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta next;
    capture.collectTickStateDelta(next, nullptr);
    ASSERT_TRUE(next.failure.empty()) << next.failure;
    EXPECT_TRUE(next.packets.empty());
    EXPECT_EQ(std::ranges::count(next.entityMoves, 91, actorId), 1);
    EXPECT_EQ(std::ranges::count(next.entityMoves, 92, actorId), 0);

    inputs.actors.erase(inputs.actors.begin());
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta distinct;
    capture.collectTickStateDelta(distinct, nullptr);
    ASSERT_TRUE(distinct.failure.empty()) << distinct.failure;
    EXPECT_EQ(std::ranges::count(distinct.packets, "same unique", &format::SerializedPacket::payload), 1);
    EXPECT_EQ(std::ranges::count(distinct.packets, "same runtime", &format::SerializedPacket::payload), 1);
}

TEST_F(WorldCaptureTest, CapturesOneBatchWithSpawnOnlyForNewActorsAndPoseForLocalAndKnownActors) {
    start();
    std::vector<std::string> remapped;
    inputs.nativeRemap = [&](uint16_t id, std::string_view bytes, auto const&, auto) {
        EXPECT_EQ(id, ids::AddActor);
        remapped.emplace_back(bytes);
        return protocol::LocalPlayerRemapResult{
            protocol::LocalPlayerRemapStatus::Remapped, "mapped-" + std::string(bytes)
        };
    };
    inputs.localActor->spawnPacket = game::Packet{ids::AddActor, "local"};
    inputs.actors.push_back({.uniqueId = 91, .runtimeId = 191, .spawnPacket = game::Packet{ids::AddActor, "first"}});
    fake::setRecordingInputs(ctx, inputs);
    fake::clearTrace(ctx);
    RecordingTickDelta first;
    capture.collectTickStateDelta(first, nullptr);
    ASSERT_TRUE(first.failure.empty()) << first.failure;
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "captureActorStates"), 1);
    ASSERT_EQ(first.packets.size(), 1u);
    EXPECT_EQ(first.packets.front().payload, "mapped-first");
    EXPECT_EQ(remapped, std::vector<std::string>{"first"});
    auto const actorId = &format::EntityMoveSample::actorUniqueId;
    EXPECT_EQ(std::ranges::count(first.entityMoves, protocol::kRecordedPlayerUniqueId, actorId), 1);

    remapped.clear();
    inputs.actors.front().position.x = 12.f;
    inputs.actors.push_back({.uniqueId = 92, .runtimeId = 192, .spawnPacket = game::Packet{ids::AddActor, "second"}});
    fake::setRecordingInputs(ctx, inputs);
    fake::clearTrace(ctx);
    RecordingTickDelta next;
    capture.collectTickStateDelta(next, nullptr);
    ASSERT_TRUE(next.failure.empty()) << next.failure;
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "captureActorStates"), 1);
    ASSERT_EQ(next.packets.size(), 1u);
    EXPECT_EQ(next.packets.front().payload, "mapped-second");
    EXPECT_EQ(remapped, std::vector<std::string>{"second"});
    EXPECT_EQ(std::ranges::count(next.entityMoves, 91, actorId), 1);
}

TEST_F(WorldCaptureTest, SnapshotAndDeltaShareOneActorBatchOnlyForTheCompletionTick) {
    start();
    int remaps = 0;
    inputs.nativeRemap = [&](uint16_t id, std::string_view bytes, auto const&, auto) {
        EXPECT_EQ(id, ids::AddActor);
        ++remaps;
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Remapped, std::string(bytes) + "!"};
    };
    auto addActor = [&](int64_t unique, uint64_t runtime) {
        format::ByteBuffer spawn;
        spawn.writeVarInt64(unique);
        spawn.writeUnsignedVarInt64(runtime);
        inputs.actors.push_back({.uniqueId = unique, .runtimeId = runtime,
                                 .spawnPacket = game::Packet{ids::AddActor, spawn.mBuffer}});
        fake::setRecordingInputs(ctx, inputs);
    };
    auto expectOneBatch = [&] {
        auto const trace = fake::traceSnapshot(ctx);
        EXPECT_EQ(std::ranges::count(trace, "captureActorStates"), 1);
        EXPECT_EQ(std::ranges::count(trace, "enumerateActors"), 1);
    };
    auto const packetId = &format::SerializedPacket::packetId;
    auto const actorId  = &format::EntityMoveSample::actorUniqueId;
    addActor(91, 191);
    fake::clearTrace(ctx);
    auto initial = capture.stepInitialSnapshot(true, false);
    ASSERT_EQ(initial.status, Status::Ready) << initial.error;
    capture.onChunkSnapshotCommitted(initial);
    RecordingTickDelta first;
    capture.collectTickStateDelta(first, nullptr);
    ASSERT_TRUE(first.failure.empty()) << first.failure;
    expectOneBatch();
    EXPECT_EQ(remaps, 1);
    EXPECT_EQ(std::ranges::count(initial.entityPackets, ids::AddActor, packetId), 1);
    EXPECT_EQ(std::ranges::count(first.packets, ids::AddActor, packetId), 0);
    EXPECT_EQ(std::ranges::count(first.entityMoves, 91, actorId), 1);
    EXPECT_EQ(std::ranges::count(first.entityMoves, protocol::kRecordedPlayerUniqueId, actorId), 1);

    addActor(92, 192);
    fake::clearTrace(ctx);
    ASSERT_TRUE(capture.beginRotationSnapshot(&error)) << error;
    auto rotation = capture.stepRotationSnapshot(true);
    ASSERT_EQ(rotation.status, Status::Ready) << rotation.error;
    RecordingTickDelta outgoing;
    capture.collectTickStateDelta(outgoing, nullptr);
    ASSERT_TRUE(outgoing.failure.empty()) << outgoing.failure;
    expectOneBatch();
    EXPECT_EQ(remaps, 3);
    EXPECT_EQ(std::ranges::count(rotation.entityPackets, ids::AddActor, packetId), 2);
    ASSERT_EQ(outgoing.packets.size(), 1u);
    EXPECT_EQ(outgoing.packets.front().payload, inputs.actors.back().spawnPacket->payload + "!");

    inputs.actors.back().position.x = 9.f;
    fake::setRecordingInputs(ctx, inputs);
    fake::clearTrace(ctx);
    RecordingTickDelta next;
    capture.collectTickStateDelta(next, nullptr);
    expectOneBatch();
    EXPECT_EQ(remaps, 3);
    EXPECT_EQ(std::ranges::count(next.entityMoves, 92, actorId), 1);
}

TEST_F(WorldCaptureTest, UnconsumedSnapshotBatchExpiresAtTickEndOrGuardChange) {
    start();
    for (bool changeGuard : {false, true}) {
        auto snapshot = capture.stepInitialSnapshot(true, false);
        ASSERT_EQ(snapshot.status, Status::Ready) << snapshot.error;
        capture.onChunkSnapshotCommitted(snapshot);
        if (changeGuard) {
            ++session.guard.generation;
            fake::setSessionState(ctx, session);
        } else {
            capture.discardTickActorBatch();
        }
        inputs.localActor->position.x += 1.f;
        fake::setRecordingInputs(ctx, inputs);
        fake::clearTrace(ctx);
        RecordingTickDelta delta;
        capture.collectTickStateDelta(delta, nullptr);
        ASSERT_TRUE(delta.failure.empty()) << delta.failure;
        EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "captureActorStates"), 1);
        ASSERT_EQ(delta.entityMoves.size(), 1u);
        EXPECT_FLOAT_EQ(delta.entityMoves.front().x, inputs.localActor->position.x);
    }
}

TEST_F(WorldCaptureTest, ConflictingUniqueOrRuntimeIdsStillNeedSpawnsWhenTheyBecomeDistinct) {
    start();
    inputs.nativeRemap = [](uint16_t, std::string_view bytes, auto const&, auto) {
        return protocol::LocalPlayerRemapResult{protocol::LocalPlayerRemapStatus::Remapped, std::string(bytes)};
    };
    inputs.actors = {
        {.uniqueId = 91, .runtimeId = 191, .spawnPacket = game::Packet{ids::AddActor, "first"}},
        {.uniqueId = 91, .runtimeId = 192, .spawnPacket = game::Packet{ids::AddActor, "same unique"}},
        {.uniqueId = 92, .runtimeId = 191, .spawnPacket = game::Packet{ids::AddActor, "same runtime"}},
    };
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta first;
    capture.collectTickStateDelta(first, nullptr);
    ASSERT_EQ(first.packets.size(), 1u);
    EXPECT_EQ(first.packets.front().payload, "first");

    inputs.actors.erase(inputs.actors.begin());
    fake::setRecordingInputs(ctx, inputs);
    RecordingTickDelta next;
    capture.collectTickStateDelta(next, nullptr);
    EXPECT_EQ(std::ranges::count(next.packets, "same unique", &format::SerializedPacket::payload), 1);
    EXPECT_EQ(std::ranges::count(next.packets, "same runtime", &format::SerializedPacket::payload), 1);
}

TEST_F(WorldCaptureTest, OrdinaryPacketsSkipCapabilitiesAndMissingProvidersRefreshOnDemand) {
    enterWorld();
    auto caps = game::client::capabilities(*ctx);
    caps.frameCapture.available = caps.persistentBlocks.available = false;
    fake::setCapabilities(ctx, caps);
    int reads = 0;
    WorldCapture recording(*ctx, [&](game::Context& context) {
        ++reads;
        return game::client::capabilities(context);
    });
    recording.onRecordingStarted(session, {17, {}});
    ASSERT_EQ(reads, 1);
    fake::clearTrace(ctx);
    auto time = protocol::encodeSetTime(1200);
    ASSERT_TRUE(recording.filterObservedPacket(ids::SetTime, time));
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "readPersistentUpdates"), 0);

    EXPECT_FALSE(recording.hasThumbnailProvider());
    caps.frameCapture.available = true;
    fake::setCapabilities(ctx, caps);
    EXPECT_FALSE(recording.hasThumbnailProvider(false));
    EXPECT_EQ(reads, 2);
    EXPECT_TRUE(recording.hasThumbnailProvider());
    EXPECT_EQ(reads, 3);
    EXPECT_TRUE(recording.hasThumbnailProvider());
    EXPECT_EQ(reads, 3);

    std::string block = "block";
    ASSERT_TRUE(recording.filterObservedPacket(ids::UpdateBlock, block));
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "readPersistentUpdates"), 0);
    caps.persistentBlocks.available = true;
    fake::setCapabilities(ctx, caps);
    ASSERT_TRUE(recording.filterObservedPacket(ids::UpdateBlock, block));
    EXPECT_EQ(reads, 5);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "readPersistentUpdates"), 1);
    ASSERT_TRUE(recording.filterObservedPacket(ids::UpdateBlock, block));
    EXPECT_EQ(reads, 5);
}

TEST_F(WorldCaptureTest, PreservesFirstDeltaFailureAndPropagatesSnapshotErrors) {
    start();
    fake::failNextRecordingCall(ctx,"readPersistentUpdates");
    std::string payload="block";
    ASSERT_TRUE(capture.filterObservedPacket(ids::UpdateBlock,payload));
    RecordingTickDelta delta;
    fake::failNextRecordingCall(ctx,"enumerateActors");
    capture.collectTickStateDelta(delta,nullptr);
    EXPECT_EQ(delta.failure,"readPersistentUpdates: injected failure");
    capture.collectTickStateDelta(delta,nullptr);
    EXPECT_EQ(delta.failure,"enumerateActors: injected failure");
    fake::failNextRecordingCall(ctx,"isWorldReady",game::ErrorCode::Busy);
    EXPECT_EQ(capture.stepInitialSnapshot(false,false).status,Status::NotReady);
    fake::failNextRecordingCall(ctx,"isWorldReady");
    auto bundle=capture.stepInitialSnapshot(true,false);
    EXPECT_EQ(bundle.status,Status::Failed);
    EXPECT_EQ(bundle.error,"isWorldReady: injected failure");
}

TEST_F(WorldCaptureTest, ThumbnailProviderIsIndependentOfScreenPreview) {
    game::CapabilitySnapshot caps;
    caps.screenPreview.available=true;
    fake::setCapabilities(ctx,caps);
    fake::setFrameCaptureAvailable(ctx,false);
    EXPECT_FALSE(capture.hasThumbnailProvider());
    caps.screenPreview.available=false;
    fake::setCapabilities(ctx,caps);
    fake::setFrameCaptureAvailable(ctx,true);
    EXPECT_TRUE(capture.hasThumbnailProvider());
}

TEST_F(WorldCaptureTest, RejectsLateThumbnailReceiptAndEncodesOnlyFreshFrame) {
    enterWorld();
    testing::ScopedTempDir dir;
    auto path=dir.child("thumbnail.png");
    ASSERT_TRUE(capture.requestThumbnailCapture(17));
    capture.cancelThumbnailCapture(17);
    ASSERT_TRUE(fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(17,path));
    ASSERT_TRUE(capture.requestThumbnailCapture(17));
    ASSERT_TRUE(fake::completeNextFrameCapture(ctx));
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(18,path));
    EXPECT_FALSE(std::filesystem::exists(path));
    ASSERT_TRUE(capture.saveCapturedThumbnailPng(17,path));
    EXPECT_FALSE(std::filesystem::exists(dir.child("thumbnail.png.tmp")));
    std::ifstream file(path,std::ios::binary);
    std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
    media::DecodedRgbaImage image;
    ASSERT_TRUE(media::decodePngToRgba(bytes,image));
    EXPECT_EQ(image.width,640u);
    EXPECT_EQ(image.height,360u);
    ASSERT_EQ(image.rgba.size(),640u*360u*4u);
    EXPECT_EQ(image.rgba[0],0);
    EXPECT_EQ(image.rgba[3],255);
    EXPECT_FALSE(capture.saveCapturedThumbnailPng(17,path));
}

TEST_F(WorldCaptureTest, FiltersUnannouncedPacksHonorsOptOutAndCancelsCaptureOnAbort) {
    enterWorld();
    testing::ScopedTempDir dir;
    auto source=dir.child("pack");
    std::filesystem::create_directories(source);
    std::string uuid="11111111-1111-1111-1111-111111111111";
    std::ofstream(source/"manifest.json") << R"({"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})";
    std::ofstream(source/"data",std::ios::binary).write("a\0b",3);
    auto const local = dir.child("local-pack");
    std::filesystem::create_directories(local);
    std::string const localUuid = "22222222-2222-2222-2222-222222222222";
    std::ofstream(local / "manifest.json")
        << R"({"header":{"uuid":"22222222-2222-2222-2222-222222222222","version":[1,0,0]}})";
    std::ofstream(local / "private.txt") << "local only";
    inputs.packs = {{localUuid, "1.0.0", local.string()}, {uuid, "1.0.0", source.string()}};
    fake::setRecordingInputs(ctx,inputs);
    capture.onRecordingStarted(session,{16,{}});
    EXPECT_FALSE(capture.takePackExportJob().writeResourcePacks);
    capture.onRecordingAborted();
    format::ByteBuffer stack;
    stack.writeBool(false);
    stack.writeUnsignedVarInt(1);
    stack.writeString(uuid);
    stack.writeString("1.0.0");
    stack.writeString("");
    capture.onPassiveObservedPacket(ids::ResourcePackStack,stack.mBuffer);
    capture.onRecordingStarted(session,{17,{}});
    capture.onRecordingStopped();
    auto job=capture.takePackExportJob();
    ASSERT_TRUE(job.finalizeStagedPacks);
    ASSERT_TRUE(job.writeResourcePacks);
    auto staging=dir.child("staging");
    std::filesystem::create_directories(staging);
    job.finalizeStagedPacks(staging);
    auto path=dir.child("packs.zip");
    std::unique_ptr<zip_t,decltype(&zip_discard)> archive(zip_open(path.string().c_str(),ZIP_CREATE,nullptr),zip_discard);
    ASSERT_TRUE(archive);
    playback::io::ArchiveEntryWriter writer(archive.get());
    auto stats=job.writeResourcePacks(writer,staging);
    EXPECT_EQ(stats.packs,1u);
    EXPECT_GE(stats.entries,2u);
    EXPECT_GE(stats.bytes,3u);
    ASSERT_TRUE(writer.good()) << writer.error();
    ASSERT_EQ(zip_close(archive.release()),0);
    auto entry="resource_packs/"+io::packs::folderFor(io::packs::packKey(uuid,"1.0.0"))+"/data";
    EXPECT_EQ(playback::io::readEntry(path,entry,3),std::string("a\0b",3));
    auto const localFolder = io::packs::folderFor(io::packs::packKey(localUuid, "1.0.0"));
    EXPECT_FALSE(playback::io::hasEntry(path, "resource_packs/" + localFolder + "/private.txt"));
    capture.onPendingRecordingDiscarded();
    EXPECT_FALSE(capture.takePackExportJob().writeResourcePacks);
    capture.onRecordingStarted(session,{18,{}});
    ASSERT_TRUE(capture.takePackExportJob().writeResourcePacks);
    capture.onRecordingAborted();
    EXPECT_FALSE(capture.takePackExportJob().writeResourcePacks);
    capture.onRecordingStarted(session,{19,{}});
    capture.onRecordingStopped();
    ASSERT_TRUE(capture.takePackExportJob().writeResourcePacks);
    ASSERT_TRUE(game::isOk(game::system::writePreference(ctx,game::PreferenceFile::Config,R"({"record":{"embedServerPacks":false}})")));
    EXPECT_FALSE(capture.takePackExportJob().writeResourcePacks);
    capture.onPendingRecordingDiscarded();
    capture.onRecordingStarted(session,{20,{}});
    ASSERT_TRUE(game::isOk(game::system::writePreference(ctx,game::PreferenceFile::Config,R"({"record":{"embedServerPacks":true}})")));
    EXPECT_FALSE(capture.takePackExportJob().writeResourcePacks);
}

} // namespace
} // namespace playback::core::recording
