#include "fakes/FakeGame.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/PacketStreamer.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/Replayer.h"
#include "playback/core/replay/WorldDriver.h"
#include "playback/io/ZipArchive.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include "testing/scoped_temp_dir.h"
#include "unit/fakes/fake_world_environment.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "testing/test_framework.h"

namespace playback::testing {
namespace {

std::string encodeSetTimePayload(int32_t ticks) {
    core::format::ByteBuffer buf;
    buf.writeVarInt(ticks);
    return std::string(buf.view());
}

namespace Packets = core::protocol::PacketIds;

TEST(GameRuntimeReplaySupportTest, DimensionStatusAndSessionReflectLoadingAndAckGates) {
    ReplayTestContext h;
    auto const        initial = std::get<0>(game::world::dimensionStatus(h.ctx));
    EXPECT_EQ(initial.progress, game::NativeProgress::Idle);
    EXPECT_FALSE(initial.waitingForAck);
    makeReadyReplayWorld(h.ctx);
    auto session = game::client::sessionState(h.ctx);
    ASSERT_TRUE(session.playerAvailable && session.clientAvailable && session.readyToRender);
    session.guard.dimensionId    = 2;
    session.loadingScreenVisible = true;
    session.readyToRender        = false;
    game::fake::setSessionState(h.ctx, session);
    game::fake::setDimensionChangeStatus(h.ctx, {game::NativeProgress::Pending, session.guard.sessionId, 2, true, {}});
    auto const updated = game::client::sessionState(h.ctx);
    EXPECT_EQ(updated.guard.dimensionId, 2);
    EXPECT_TRUE(updated.waitingForDimensionAck);
    EXPECT_TRUE(updated.loadingScreenVisible);
    EXPECT_FALSE(updated.readyToRender);
}

TEST(GameRuntimeReplaySupportTest, PresentationAppliesEnvironmentAndVisibilityToCurrentSessionOnly) {
    ReplayTestContext h;
    makeReadyReplayWorld(h.ctx);
    fakes::FakeWorldEnvironment environment{h.ctx};
    auto const                  guard = game::client::sessionState(h.ctx).guard;
    core::replay::Replayer      replayer(h.ctx);
    replayer.enterLiveSession();
    game::Presentation view;
    view.environment.timeOfDay           = 18000;
    view.environment.rainLevel           = 0.75f;
    view.environment.lightningLevel      = 1.f;
    view.environment.partialTickOverride = 0.25f;
    view.environment.stopDaylightCycle   = true;
    view.environment.lockWeather         = true;
    view.environment.solidSkyColor       = game::Vec3{0.1f, 0.2f, 0.3f};
    view.visibility.hiddenRuntimeIds     = {42};
    ASSERT_TRUE(game::isOk(replayer.present(guard, view)));
    auto const applied = environment.applied();
    ASSERT_TRUE(applied);
    EXPECT_EQ(applied->timeOfDay, 18000);
    EXPECT_EQ(applied->rainLevel, 0.75f);
    EXPECT_EQ(applied->lightningLevel, 1.f);
    EXPECT_EQ(applied->partialTickOverride, 0.25f);
    EXPECT_TRUE(applied->stopDaylightCycle && applied->lockWeather);
    ASSERT_TRUE(applied->solidSkyColor);
    EXPECT_FLOAT_EQ(applied->solidSkyColor->y, 0.2f);
    EXPECT_EQ(game::fake::replayState(h.ctx).view.visibility.hiddenRuntimeIds, std::vector<uint64_t>{42});
    ASSERT_TRUE(game::isOk(replayer.present(guard, {})));
    EXPECT_TRUE(game::fake::replayState(h.ctx).view.visibility.hiddenRuntimeIds.empty());
    game::fake::advanceWorldGuard(h.ctx, 1);
    EXPECT_FALSE(game::isOk(replayer.present(guard, view)));
}

TEST(GameRuntimeReplaySupportTest, RespawnRefreshesFallbackUuidWithoutOverridingPlayerListOrRecorder) {
    ReplayTestContext h;
    makeReadyReplayWorld(h.ctx);
    core::replay::PacketStreamer streamer(h.ctx);
    streamer.beginExternalStream();
    core::protocol::MinimalAddPlayerSpec player{};
    player.uuid       = {1, 2, 3, 4};
    player.name       = "Alice";
    auto const choice = core::protocol::formatUuidString(player.uuid);
    auto       inject = [&](uint16_t id, std::string_view payload, bool local = false) {
        auto const ticket = streamer.injectGamePacket(id, payload, local);
        ASSERT_TRUE(ticket);
        streamer.pumpOnGameThread();
        EXPECT_TRUE(streamer.isPacketTicketCompleted(*ticket));
    };
    auto spawn = [&](uint64_t runtimeId, bool local = false) {
        player.runtimeId = runtimeId;
        player.uniqueId  = static_cast<int64_t>(runtimeId);
        inject(Packets::AddPlayer, core::protocol::encodeMinimalAddPlayer(player), local);
    };
    spawn(5001);
    ASSERT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{5001});
    inject(Packets::RemoveActor, core::protocol::encodeRemoveActor(5001));
    EXPECT_FALSE(streamer.resolveSubjectRawId(choice).has_value());
    EXPECT_FALSE(streamer.roster().resolveRuntimeId(5001).has_value());
    spawn(5002);
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{5002});
    EXPECT_EQ(streamer.roster().resolveRuntimeId(5002), std::optional<uint64_t>{5002});

    core::format::ByteBuffer list;
    list.writeUnsignedVarInt(1);
    list.writeByte(1);
    list.writeByte(0);
    list.write(player.uuid.data(), player.uuid.size());
    list.writeVarInt64(2001);
    list.writeString(player.name);
    inject(Packets::PlayerList, list.view());
    ASSERT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{2001});
    inject(Packets::RemoveActor, core::protocol::encodeRemoveActor(2001));
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{2001});
    spawn(5003);
    EXPECT_EQ(streamer.roster().resolveRuntimeId(2001), std::optional<uint64_t>{5003});
    spawn(core::protocol::kRecordedPlayerRuntimeId, true);
    inject(Packets::PlayerList, list.view());
    spawn(5004);
    EXPECT_EQ(streamer.resolveSubjectRawId(choice), std::optional<int64_t>{core::protocol::kRecordedPlayerUniqueId});
    EXPECT_EQ(
        streamer.roster().resolveRuntimeId(core::protocol::kRecordedPlayerUniqueId),
        std::optional<uint64_t>{core::protocol::kRecordedPlayerRuntimeId}
    );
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
    makeReadyReplayWorld(driver);
    ASSERT_TRUE(driver.worldState().ready);
}

TEST(GameRuntimeReplaySupportTest, ClientTickRetriesInitialSnapshotAndPendingSeekAfterScreenClose) {
    ReplayTestContext                   h;
    ScopedTempDir                       dir;
    auto const                          path = dir.path() / "gate.playback";
    core::format::PlaybackArchiveWriter writer;
    writer.begin({.displayName = "Gate", .gameVersion = "1.26.60", .protocolVersion = 944, .ticksPerChunk = 20}, {});
    writer.recordPacket(Packets::SetTime, encodeSetTimePayload(100));
    for (int i = 0; i < 8; ++i) writer.recordTick();
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(path, &error)) << error;
    core::replay::Replayer engine(h.ctx);
    ASSERT_TRUE(engine.start(path));
    auto screen = [&](std::string name) {
        auto session       = game::client::sessionState(h.ctx);
        session.screenOpen = !name.empty();
        session.screenName = std::move(name);
        game::fake::setSessionState(h.ctx, session);
    };
    // Launch settles on real elapsed time; only client ticks retry mutations and advance a budgeted seek.
    auto driveUntil = [&](auto done) {
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        do {
            driveUpdate(engine);
            if (engine.isReplayWorldReady()) driveTick(engine);
            if (!engine.isActive()) return false;
            if (done()) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < deadline);
        return false;
    };
    screen("inventory_screen");
    makeReadyReplayWorld(h.ctx);
    engine.onSessionChanged(game::client::sessionState(h.ctx));
    ASSERT_TRUE(driveUntil([&] { return engine.isWaitingForScreenClose(); })) << "Initial snapshot did not wait";
    EXPECT_TRUE(game::fake::traceSentPackets(h.ctx).empty());
    screen({});
    ASSERT_TRUE(driveUntil([&] { return !engine.isWaitingForScreenClose(); })) << "Initial snapshot did not resume";
    screen("trade_screen");
    auto const applied = engine.appliedTick();
    engine.requestSeek(5);
    ASSERT_TRUE(driveUntil([&] { return engine.isWaitingForScreenClose() || !engine.isSeekPending(); }));
    ASSERT_TRUE(engine.isWaitingForScreenClose());
    ASSERT_TRUE(engine.isSeekPending());
    EXPECT_EQ(engine.seekFinishCount(), 0u);
    EXPECT_EQ(engine.appliedTick(), applied);
    screen({});
    ASSERT_TRUE(driveUntil([&] { return !engine.isSeekPending(); })) << "Seek did not resume after screen close";
    EXPECT_FALSE(engine.isWaitingForScreenClose());
    EXPECT_FALSE(engine.isSeekPending());
    EXPECT_EQ(engine.appliedTick(), 5);
    EXPECT_EQ(engine.seekFinishCount(), 1u);
}

TEST(GameRuntimeReplaySupportTest, NativeOnlySnapshotKeepsPersistentChunksEnabled) {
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
    ScopedTempDir dir;
    auto const    path = dir.path() / "persistent_fallback.playback";
    auto const    chunk =
        core::protocol::encodePersistentChunkPackets({.chunkX = 3, .chunkZ = 5, .biomesAndBorders = "bio"});
    ASSERT_FALSE(chunk.levelChunkPayload.empty());
    writer.recordSnapshotPacket(Packets::FullChunkData, chunk.levelChunkPayload);
    writer.recordTick();
    std::string error;
    ASSERT_TRUE(writer.finishAndSave(path, &error)) << error;
    core::replay::ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &error)) << error;
    ASSERT_TRUE(dispatch.usingPersistentChunks());
    ReplayTestContext h;
    auto              inputs = game::fake::recordingInputs(h.ctx);
    inputs.columns[{3, 5}]   = {};
    game::fake::setRecordingInputs(h.ctx, std::move(inputs));
    core::replay::WorldDriver driver(h.ctx);
    enterArchive(driver, dispatch);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    EXPECT_TRUE(dispatch.usingPersistentChunks());
    EXPECT_TRUE(driver.chunkInjectionHoldsReplay());
    for (int i = 0; i < 8 && driver.chunkInjectionHoldsReplay(); ++i)
        ASSERT_NE(driver.drainPendingInjection(std::nullopt, false), core::replay::ChunkDrainStatus::Failed);
    EXPECT_FALSE(driver.chunkInjectionHoldsReplay());
    auto const chunks = game::fake::actions(h.ctx).levelChunks;
    ASSERT_EQ(chunks.size(), 1u);
    auto const header = core::protocol::parseLevelChunkHeader(chunks.front());
    ASSERT_TRUE(header);
    EXPECT_EQ(header->chunkX, 3);
    EXPECT_EQ(header->chunkZ, 5);
    driver.onExportTimeline(true);
    EXPECT_TRUE(game::fake::replayState(h.ctx).simulation.exportTimeline);
    driver.onExportTimeline(false);
    EXPECT_FALSE(game::fake::replayState(h.ctx).simulation.exportTimeline);
}

TEST(GameRuntimeReplaySupportTest, PersistentCoverageSuppressesOnlyAcceptedColumnsInCurrentBatch) {
    auto column = [](int x, int z, int dimension) {
        return core::format::PersistentChunkColumn{
            .chunkX           = x,
            .chunkZ           = z,
            .dimensionId      = dimension,
            .biomesAndBorders = "bio",
            .subChunks        = {{.serializedSubChunk = "data"}}
        };
    };
    auto const accepted = core::protocol::encodePersistentChunkPackets(column(4, -7, 0));
    auto       rejected = column(5, -7, 0);
    auto const failed   = core::protocol::encodePersistentChunkPackets(rejected);
    // A truncated height map decodes from the archive but cannot be encoded for injection.
    rejected.subChunks.front().heightMapType  = 1;
    rejected.subChunks.front().heightMapBytes = "short";
    ASSERT_TRUE(core::protocol::encodePersistentChunkPackets(rejected).levelChunkPayload.empty());
    auto const                        uncovered = core::protocol::encodePersistentChunkPackets(column(4, -8, 0));
    auto const                        otherDim  = core::protocol::encodePersistentChunkPackets(column(4, -7, 1));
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
    auto          bytes = [](std::string_view s) { return std::vector<uint8_t>(s.begin(), s.end()); };
    std::string   error;
    ScopedTempDir dir;
    auto const    path = dir.path() / "coverage.playback";
    ASSERT_TRUE(
        io::writeArchive(
            path,
            {
                {"metadata.json",            bytes(meta.toJson())     },
                {"chunk_0.bin",              bytes(writer.popBuffer())},
                {"level_chunk_caches/0.bin", bytes(cache)             }
    },
            error
        )
    ) << error;
    core::replay::ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(path, "1.26.60", 944, &error)) << error;
    ReplayTestContext h;
    // Route all dimensions through the packet stream so their wire coordinates remain observable.
    auto caps                     = game::client::capabilities(h.ctx);
    caps.chunkInjection.available = false;
    game::fake::setCapabilities(h.ctx, caps);
    core::replay::WorldDriver driver(h.ctx);
    enterArchive(driver, dispatch);
    ASSERT_TRUE(dispatch.primeInitialSnapshot(driver, &error)) << error;
    core::format::ReplayCompatibilityReport report;
    driver.mergeCompatibilityStats(report);
    EXPECT_EQ(report.droppedFrames, 1u);
    EXPECT_EQ(driver.streamer().indexedSubChunkCount(), 2u);
    auto columns = [&] {
        driver.streamer().pumpOnGameThread();
        std::vector<std::array<int, 3>> result;
        for (auto const& packet : game::fake::traceSentPackets(h.ctx)) {
            if (packet.packetId != Packets::FullChunkData) continue;
            auto const header = core::protocol::parseLevelChunkHeader(packet.payload);
            EXPECT_TRUE(header);
            if (header) result.push_back({header->dimension, header->chunkX, header->chunkZ});
        }
        return result;
    };
    EXPECT_EQ(
        columns(),
        (std::vector<std::array<int, 3>>{
            {0, 4, -7},
            {0, 5, -7},
            {0, 4, -8},
            {1, 4, -7}
    })
    );
    auto const before = game::fake::sentPacketCount(h.ctx);
    ASSERT_TRUE(dispatch.stepTicks(1, driver, false, &error)) << error;
    driver.streamer().pumpOnGameThread();
    auto const sent = game::fake::traceSentPackets(h.ctx);
    ASSERT_EQ(sent.size(), before + 1);
    ASSERT_EQ(sent.back().packetId, Packets::FullChunkData);
    auto const last = core::protocol::parseLevelChunkHeader(sent.back().payload);
    ASSERT_TRUE(last);
    EXPECT_EQ(last->chunkX, 4);
    EXPECT_EQ(last->chunkZ, -7);
}

} // namespace
} // namespace playback::testing
