#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/Recorder.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/io/ArchiveEntryWriter.h"
#include "playback/io/ReplayPackArchive.h"
#include "playback/io/ZipArchive.h"
#include "playback/media/ImageCodec.h"
#include "playback/utils/PathUtf8.h"
#include "playback/utils/PathUtils.h"

#include "fakes/FakeGame.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace playback {
namespace {

using core::format::ByteBuffer;
using core::format::PersistentBlockUpdateEntry;
using core::format::PersistentItemSlotKind;
using core::format::PersistentItemUpdateEntry;
using core::format::PlaybackArchiveReader;
using core::format::PlaybackSnapshotContext;
using core::format::ReplayPacketEvent;
using core::format::ReplayTickBatch;
namespace PacketIds = core::protocol::PacketIds;
using core::recording::Recorder;
using core::recording::ReplayArchiveExporter;
using testing::ScopedTempDir;

[[nodiscard]] std::string buildSingleEntrySubChunkPacket(
    int32_t          dimension,
    int32_t          cx,
    int32_t          cy,
    int32_t          cz,
    std::string_view serializedBytes
) {
    core::protocol::SubChunkEntryData entry;
    entry.coord              = {dimension, cx, cy, cz};
    entry.result             = 1;
    entry.serializedSubChunk = std::string(serializedBytes);
    return core::protocol::encodeSubChunkPacket(dimension, cx, cy, cz, {&entry, 1});
}

using LivePose = game::PlayerPose;

game::MemorySoundEvent soundEvent(std::string_view name, char const* data = "RIFF", size_t size = 4) {
    return {
        {},
        name,
        {reinterpret_cast<uint8_t const*>(data), size},
        true,
        1.f,
        16.f,
        1.f,
        1.f,
        false,
        false
    };
}

std::string startPacket(float x = 1.f) {
    ByteBuffer bytes;
    bytes.writeVarInt64(42);
    bytes.writeUnsignedVarInt64(7);
    bytes.writeVarInt(1);
    for (float v : {x, 64.f, 2.f, 0.f, 90.f}) bytes.writeFloat(v);
    return std::string(bytes.view());
}

game::SerializedColumn terrain(int dimension, std::string marker = "biomes") {
    core::format::PersistentChunkColumn column;
    column.dimensionId                     = dimension;
    column.biomesAndBorders                = std::move(marker);
    column.subChunks.emplace_back().allAir = true;
    auto packets                           = core::protocol::encodePersistentChunkPackets(column);
    return {
        {PacketIds::FullChunkData, packets.levelChunkPayload},
        {{PacketIds::SubChunkPacket, packets.subChunkPayload}},
        core::format::encodePersistentChunkColumn(column)
    };
}

enum class CaptureMode { Passive, Live };

struct RecordingGame {
    game::fake::ScopedFakeContext ctx;
    game::SessionState            session;
    game::CapabilitySnapshot      caps;
    game::fake::RecordingInputs   inputs;
    LivePose                      pose{10.f, 70.f, -20.f, 45.f, 10.f, 75.f, true};
    std::unique_ptr<Recorder>     owner;
    game::Events                  callbacks;
    game::StoragePaths            previous = std::get<0>(game::system::storagePaths(game::activeContext()));
    bool                          attached{};
    uint64_t                      tickIndex{};

    explicit RecordingGame(std::filesystem::path const& dir, CaptureMode mode = CaptureMode::Live) {
        game::fake::setGameVersion(ctx, "1.26.60");
        game::fake::setStoragePaths(
            game::activeContext(),
            {core::util::pathToUtf8(dir.parent_path()), core::util::pathToUtf8(dir)}
        );
        game::fake::setAllCapabilitiesAvailable(ctx, true);
        caps                       = game::client::capabilities(ctx);
        caps.asyncExport.available = caps.frameCapture.available = false;
        caps.persistentChunks.available                          = mode == CaptureMode::Live;
        game::fake::setCapabilities(ctx, caps);
        session.guard        = {1, 42, 0};
        session.connectionId = 5;
        session.inWorld = session.worldReady = session.networkReady = true;
        session.playerAvailable = session.clientAvailable = session.readyToRender = true;
        session.worldName                                                         = "FakeLiveWorld";
        session.localIdentityTrusted                                              = true;
        session.localActorId                                                      = 42;
        session.localRuntimeId                                                    = 7;
        inputs.protocolVersion                                                    = 944;
        inputs.localViewSampleRate                                                = 40;
        inputs.itemRegistry         = std::string("\x01\x0fminecraft:stone\x01\0\0\0\x0a\0\0", 24);
        inputs.columns[{0, 0}].data = terrain(0);
        apply();
        owner = std::make_unique<Recorder>(*ctx, dir);
        owner->onSessionChanged(session);
        attach();
        owner->onTick({0, 0.05, 0, session.guard, {}});
        if (mode == CaptureMode::Live) packet(PacketIds::StartGame, startPacket());
    }
    ~RecordingGame() {
        detach();
        owner.reset();
        game::fake::setStoragePaths(game::activeContext(), previous);
    }
    void syncMode() { EXPECT_TRUE(game::isOk(game::client::setPacketCaptureMode(ctx, owner->captureMode()))); }
    void attach() {
        callbacks.tick             = [this](auto const& s) { owner->onTick(s); };
        callbacks.sessionChanged   = [this](auto const& s) { owner->onSessionChanged(s); };
        callbacks.packet           = [this](auto const& p) { owner->onPacket(p); };
        callbacks.localViewSample  = [this](float a) { owner->onLocalViewSample(a); };
        callbacks.memorySound      = [this](auto const& s) { owner->onMemorySound(s); };
        callbacks.dimensionPending = [this](int d) { owner->onDimensionPending(d); };
        EXPECT_TRUE(game::isOk(game::client::installEvents(ctx, callbacks)));
        attached = true;
        syncMode();
    }
    void detach() {
        if (attached) EXPECT_TRUE(game::isOk(game::client::uninstallEvents(ctx)));
        attached = false;
    }
    void apply() {
        game::fake::setSessionState(ctx, session);
        auto player        = pose;
        player.hasPosition = player.hasRotation = player.hasFov = pose.valid;
        inputs.playerPose                                       = player;
        inputs.localActor                                       = game::ActorState{
                                                  .uniqueId    = session.localActorId,
                                                  .runtimeId   = session.localRuntimeId,
                                                  .dimensionId = session.guard.dimensionId,
                                                  .typeId      = "minecraft:player",
                                                  .displayName = "Local",
                                                  .position    = {pose.x, pose.y, pose.z},
                                                  .yaw         = pose.yaw,
                                                  .pitch       = pose.pitch,
                                                  .headYaw     = pose.yaw,
                                                  .isPlayer    = true
        };
        game::fake::setLiveCameraPose(
            ctx,
            {
                {pose.x, pose.y, pose.z},
                pose.yaw,
                pose.pitch,
                0.f,
                pose.fov,
                pose.valid
        }
        );
        game::fake::setRecordingInputs(ctx, inputs);
    }
    void dimension(int32_t id) {
        session.guard.dimensionId = id;
        inputs.profiles[id]       = {
            id,
            id == 1 ? "minecraft:nether" : "minecraft:the_end",
            {0, id == 1 ? 128 : 256}
        };
        inputs.columns[{0, 0}].data = terrain(id);
        apply();
        game::fake::emitSessionChanged(ctx, session);
    }
    void tick() { catchUp(1); }
    void catchUp(int delta) {
        apply();
        syncMode();
        tickIndex += delta;
        game::fake::setSteadyNowNs(ctx, static_cast<int64_t>(tickIndex) * 50'000'000);
        game::fake::emitClientTick(ctx, {.tickIndex = tickIndex, .deltaSeconds = 0.05, .guard = session.guard});
    }

    // The snapshot footer is queued on the archive worker. Give it a real client tick
    // before advancing a short rotation scenario, without adding a logical tick.
    void paceSnapshotWriter() const { std::this_thread::sleep_for(std::chrono::milliseconds(50)); }

    void packet(uint16_t id, std::string_view payload, std::optional<uint32_t> mode = {}) {
        syncMode();
        game::fake::emitPacket(ctx, {.packetId = id, .payload = payload, .serializationMode = mode});
    }
    void frame(float alpha) {
        apply();
        game::fake::emitLocalViewFrame(ctx, alpha);
    }
    game::fake::RecordingState state() {
        if (attached) syncMode();
        return game::fake::recordingState(ctx);
    }
    std::filesystem::path staging() const {
        auto it = std::filesystem::directory_iterator(utils::PathUtils::getSharedTempDir());
        if (it == std::filesystem::directory_iterator{})
            throw std::runtime_error("Missing recording staging directory");
        return it->path();
    }

    auto calls(std::string_view name) const {
        auto const trace = game::fake::traceSnapshot(ctx);
        return std::count(trace.begin(), trace.end(), name);
    }
    std::string failure() const {
        constexpr std::string_view prefix = "Recorder: recording failed: ";
        for (auto const& line : game::fake::logMessages(ctx))
            if (line.starts_with(prefix)) return line.substr(prefix.size());
        return {};
    }
};

struct RecordingTestWorld {
    ScopedTempDir temp{"recording_world"};
    RecordingGame runtime;
    explicit RecordingTestWorld(CaptureMode mode = CaptureMode::Passive) : runtime(temp.child("replays"), mode) {
        runtime.pose = {1.f, 64.f, 2.f, 90.f, 0.f, 75.f, true};
        runtime.apply();
    }
};

void stageOneTick(RecordingGame& runtime) {
    auto&       engine = *runtime.owner;
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    ASSERT_TRUE(engine.hasPendingRecording());
}

TEST(RecorderTest, WriterFailurePreservesCommittedStagingButDiscardDeletesIt) {
    ScopedTempDir         temp("recording_writer_failure");
    RecordingGame         runtime(temp.child("replays"));
    std::filesystem::path staging;
    std::string           err;
    {
        auto& engine = *runtime.owner;
        engine.setChunkDurationTicks(1);
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        auto const cancelled = runtime.staging();
        ASSERT_TRUE(std::filesystem::is_directory(cancelled));
        engine.discard();
        EXPECT_FALSE(std::filesystem::exists(cancelled));

        ASSERT_TRUE(engine.startRecording(&err)) << err;
        staging = runtime.staging();
        ASSERT_TRUE(std::filesystem::create_directory(runtime.staging() / "chunk_1.bin"));
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (engine.isRecording() && std::chrono::steady_clock::now() < deadline) {
            runtime.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_FALSE(engine.isRecording());
        EXPECT_NE(runtime.failure().find("Failed to open chunk file"), std::string::npos) << runtime.failure();
        runtime.detach();
        runtime.owner.reset();
    }
    auto const meta = ReplayArchiveExporter::tryReadMeta(staging / "metadata.json");
    ASSERT_TRUE(meta.has_value());
    EXPECT_EQ(meta->chunks.size(), 1u);
    EXPECT_TRUE(meta->chunks.contains("chunk_0.bin"));
    ASSERT_TRUE(std::filesystem::is_regular_file(staging / "chunk_0.bin"));
    EXPECT_GT(std::filesystem::file_size(staging / "chunk_0.bin"), 0u);
    auto const shard = staging / "level_chunk_caches" / "0.bin";
    ASSERT_TRUE(std::filesystem::is_regular_file(shard));
    EXPECT_GT(std::filesystem::file_size(shard), 0u);

    // Remove only the injected obstruction; the exporter rejects unlisted chunk entries.
    ASSERT_TRUE(std::filesystem::remove(staging / "chunk_1.bin"));
    auto const output = temp.child("recovered.playback");
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(staging, output, "recovered", {}, &err)) << err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(output, &err)) << err;
    ASSERT_EQ(reader.meta().chunks.size(), 1u);
    std::vector<ReplayPacketEvent> snapshot;
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapshot, nullptr, &err)) << err;
    EXPECT_TRUE(std::any_of(snapshot.begin(), snapshot.end(), [](auto const& packet) {
        return packet.packetId == PacketIds::FullChunkData && packet.payload == terrain(0).level.payload;
    }));
}

TEST(RecorderTest, FirstCacheFlushFailurePreservesStagingWithoutPublishingChunk) {
    ScopedTempDir         temp("recording_cache_flush_failure");
    RecordingGame         runtime(temp.child("replays"));
    std::filesystem::path staging;
    {
        auto&       engine = *runtime.owner;
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        staging            = runtime.staging();
        auto const blocked = runtime.staging() / "level_chunk_caches" / "0.bin";
        ASSERT_TRUE(std::filesystem::create_directories(blocked));
        runtime.tick();
        ASSERT_FALSE(engine.finishToPending(&err)); // Joins the worker before inspecting staging.
        EXPECT_NE(err.find("Failed to open chunk cache file"), std::string::npos) << err;
        EXPECT_FALSE(engine.hasPendingRecording());
        runtime.detach();
        runtime.owner.reset();
    }
    ASSERT_TRUE(std::filesystem::is_directory(staging));
    EXPECT_FALSE(std::filesystem::exists(staging / "metadata.json"));
    EXPECT_FALSE(std::filesystem::exists(staging / "chunk_0.bin"));
}

TEST(RecorderTest, ExportReplayPreservesExistingArchiveAndRetryableStaging) {
    ScopedTempDir temp("recording_export_collision");
    RecordingGame runtime(temp.child("replays"));
    stageOneTick(runtime);
    auto const& staging = runtime.staging();
    auto const  output  = temp.child("existing.playback");
    std::ofstream(output, std::ios::binary) << "existing archive";
    std::string err;
    ASSERT_FALSE(ReplayArchiveExporter::exportReplay(staging, output, "new", {}, &err));
    EXPECT_NE(err.find("already exists"), std::string::npos) << err;
    std::ifstream original(output, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(original), {}), "existing archive");
    ASSERT_TRUE(std::filesystem::is_directory(staging));
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(staging, temp.child("retry.playback"), "new", {}, &err)) << err;
}

TEST(RecorderTest, ExportReplayRejectsMissingChunkAndMissingCachePreservingStaging) {
    ScopedTempDir temp("recording_missing_entries");

    for (auto const* missing : {"chunk_0.bin", "level_chunk_caches/0.bin"}) {
        RecordingGame runtime(temp.child("replays"));
        auto&         engine = *runtime.owner;
        stageOneTick(runtime);
        auto const& staging = runtime.staging();
        auto const  meta    = ReplayArchiveExporter::tryReadMeta(staging / "metadata.json");
        ASSERT_TRUE(meta.has_value());
        ASSERT_TRUE(meta->chunks.contains("chunk_0.bin"));
        ASSERT_TRUE(std::filesystem::remove(staging / missing)) << missing;
        std::string err;
        EXPECT_FALSE(ReplayArchiveExporter::exportReplay(staging, temp.child("bad.mcpr"), "bad", {}, &err)) << missing;
        EXPECT_FALSE(err.empty()) << missing;
        EXPECT_TRUE(std::filesystem::is_directory(staging)) << missing;
        engine.discardPendingRecording();
    }
}

TEST(RecorderTest, ExportStatusTracksSavedAndPreservesPendingOnFailure) {
    ScopedTempDir temp("recording_export_status");
    RecordingGame runtime(temp.child("replays"));
    stageOneTick(runtime);
    auto&      engine  = *runtime.owner;
    auto const staging = runtime.staging();
    ASSERT_TRUE(std::filesystem::remove(staging / "chunk_0.bin"));

    std::filesystem::path savedPath;
    std::string           err;
    ASSERT_FALSE(engine.savePendingRecording("bad", &savedPath, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_TRUE(engine.hasPendingRecording());
    auto const failed = engine.exportStatus();
    EXPECT_EQ(failed.state, core::recording::RecordingExportState::Failed);
    EXPECT_EQ(failed.stagingDir, staging);
    EXPECT_TRUE(std::filesystem::is_directory(failed.stagingDir));
    EXPECT_FALSE(failed.error.empty());
    EXPECT_TRUE(engine.lastSavedPath().empty());

    engine.discardPendingRecording();
    err.clear();
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_TRUE(std::filesystem::is_regular_file(savedPath));
    auto const saved = engine.exportStatus();
    EXPECT_EQ(saved.state, core::recording::RecordingExportState::Saved);
    EXPECT_EQ(saved.outputPath, savedPath);
    EXPECT_EQ(engine.lastSavedPath(), savedPath);
}

TEST(RecorderTest, ExportReplayPackWriterUsesAbstractArchiveEntryWriter) {
    ScopedTempDir temp("recording_pack_writer");
    RecordingGame runtime(temp.child("replays"));
    stageOneTick(runtime);

    std::array<uint8_t, 4> const                      bytes{0x41, 0x00, 0xff, 0x42};
    core::recording::ReplayResourcePackWriterFn const writePacks = [&](io::ArchiveEntryWriter&      writer,
                                                                       std::filesystem::path const& staging) {
        EXPECT_EQ(staging, runtime.staging());
        EXPECT_TRUE(writer.writeBuffer("resource_packs/custom.txt", bytes, io::ArchiveCompression::Store));
        return core::recording::ReplayResourcePackStats{1, 1, bytes.size()};
    };
    auto const  output = temp.child("packs.mcpr");
    std::string err;
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(runtime.staging(), output, "packs", writePacks, &err)) << err;
    auto const entry = io::readEntry(output, "resource_packs/custom.txt", 4096, &err);
    ASSERT_TRUE(entry.has_value()) << err;
    EXPECT_EQ(std::vector<uint8_t>(entry->begin(), entry->end()), std::vector<uint8_t>(bytes.begin(), bytes.end()));
}

TEST(RecorderTest, LiveSnapshotBackendRecordsRotatesAndExportsValidArchive) {
    ScopedTempDir temp("live_snapshot_rotate");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(3);

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.paceSnapshotWriter();
    EXPECT_TRUE(engine.isRecording());

    std::array<uint8_t, 4> const soundBytes{0x52, 0x49, 0x46, 0x46};
    std::array<uint8_t, 3> const modPayload{0x01, 0x02, 0x03};

    for (int tick = 0; tick < 5; ++tick) {
        runtime.pose.x   += 1.5f;
        runtime.pose.yaw += 5.0f;
        runtime.packet(PacketIds::UpdateBlock, "live_block_tick_" + std::to_string(tick));
        runtime.inputs.actors = {
            {.uniqueId  = 5001,
             .runtimeId = 5002,
             .typeId    = "minecraft:zombie",
             .position  = {20.f + tick, 64.f, -5.f},
             .yaw       = 10.f * tick,
             .headYaw   = 10.f * tick,
             .onGround  = true,
             .bodyYaw   = 10.f * tick}
        };

        game::fake::emitMemorySound(
            runtime.ctx,
            soundEvent("custom.sound.hit", reinterpret_cast<char const*>(soundBytes.data()), soundBytes.size())
        );
        EXPECT_TRUE(engine.recordModData("test_mod:state", 0u, 1u, 5001, modPayload));
        runtime.frame(0.5f);
        runtime.tick();
    }

    runtime.apply(); // Closing writes another tick. Do not repeat the last live delta.
    EXPECT_GE(runtime.calls("enumerateLoadedColumns"), 2);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    EXPECT_GE(reader.meta().chunks.size(), 2u);
    EXPECT_EQ(reader.meta().storageVersion, 1);
    EXPECT_GE(reader.totalTicks(), 5);

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err)) << err;

    bool sawConfig     = false;
    bool sawLevelChunk = false;
    bool sawSubChunk   = false;
    bool sawLocal      = false;
    for (auto const& pkt : snapPackets) {
        if (pkt.packetId == PacketIds::StartGame && pkt.payload == startPacket()) {
            sawConfig = true;
        }
        if (pkt.packetId == PacketIds::FullChunkData && pkt.payload == terrain(0).level.payload) {
            sawLevelChunk = true;
        }
        if (pkt.packetId == PacketIds::SubChunkPacket) {
            sawSubChunk = true;
        }
        if (pkt.isLocalPlayer && core::protocol::parseAddPlayerHeader(pkt.payload).has_value()) {
            sawLocal = true;
        }
    }
    EXPECT_TRUE(sawConfig);
    EXPECT_TRUE(sawLevelChunk);
    EXPECT_TRUE(sawSubChunk);
    EXPECT_TRUE(sawLocal);

    int readTicks       = 0;
    int sawUpdateBlocks = 0;
    int sawEntityMoves  = 0;
    while (true) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
        if (reachedEnd) {
            break;
        }
        ++readTicks;
        for (auto const& pkt : batch.packets) {
            if (pkt.packetId == PacketIds::UpdateBlock) {
                ++sawUpdateBlocks;
            }
        }
        sawEntityMoves += static_cast<int>(batch.entityMoves.size());
    }
    EXPECT_EQ(readTicks, reader.totalTicks());
    EXPECT_GE(sawUpdateBlocks, 5);
    EXPECT_GE(sawEntityMoves, 5);
}

TEST(RecorderTest, LiveSnapshotBackendPendingSaveAndDiscardLifecycle) {
    ScopedTempDir temp("live_pending_lifecycle");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.savePendingRecording("Custom Clip", &savedPath, &err)) << err;
    EXPECT_FALSE(engine.hasPendingRecording());
    EXPECT_TRUE(std::filesystem::is_regular_file(savedPath));
    EXPECT_EQ(savedPath.filename().string(), "Custom Clip.playback");

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    std::filesystem::path const secondStagingDir = runtime.staging();
    EXPECT_FALSE(secondStagingDir.empty());
    EXPECT_TRUE(std::filesystem::exists(secondStagingDir));

    runtime.tick();
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    engine.discardPendingRecording();
    EXPECT_FALSE(engine.hasPendingRecording());
    EXPECT_FALSE(std::filesystem::exists(secondStagingDir));
    EXPECT_FALSE(engine.capture().takePackExportJob().writeResourcePacks);

    runtime.detach();
}

TEST(RecorderTest, LiveSnapshotBackendDimensionTransitionSplitsChunk) {
    ScopedTempDir temp("live_dimension_split");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    runtime.tick();
    runtime.tick();

    runtime.dimension(1);
    runtime.tick();
    runtime.tick();

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    ASSERT_GE(reader.meta().chunks.size(), 2u);

    std::vector<core::format::PlaybackChunkMeta> chunkMetas;
    for (auto const& [chunkName, chunkMeta] : reader.meta().chunks) {
        (void)chunkName;
        chunkMetas.push_back(chunkMeta);
    }
    ASSERT_GE(chunkMetas.size(), 2u);
    EXPECT_TRUE(chunkMetas[1].forcePlaySnapshot);

    std::vector<ReplayPacketEvent> dim1SnapPackets;
    PlaybackSnapshotContext        dim1Ctx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(1, dim1SnapPackets, &dim1Ctx, &err)) << err;
    EXPECT_EQ(dim1Ctx.dimensionId, 1);
}

TEST(RecorderTest, StartRecordingRejectsMissingPacketCodecAndClientTickCapabilities) {
    ScopedTempDir temp("recording_capabilities");
    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    std::string   err;
    runtime.caps.packetCodec.available = false;
    game::fake::setCapabilities(runtime.ctx, runtime.caps);
    ASSERT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(engine.isRecording());

    runtime.caps.packetCodec.available = true;
    runtime.caps.clientTick.available  = false;
    err.clear();
    game::fake::setCapabilities(runtime.ctx, runtime.caps);
    ASSERT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(engine.isRecording());

    runtime.caps.clientTick.available = true;
    err.clear();
    game::fake::setCapabilities(runtime.ctx, runtime.caps);
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.discard();
}

TEST(RecorderTest, PausedRecordingUpdatesBaselineWithoutWritingTimelinePackets) {
    ScopedTempDir temp("paused_passive_cache");

    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(10);
    runtime.packet(PacketIds::StartGame, startPacket());
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled);
    auto const beforePause = engine.recordedPacketCount();
    runtime.packet(PacketIds::StartGame, startPacket(2.f));
    runtime.packet(PacketIds::UpdateBlock, "paused_update");
    runtime.tick();
    EXPECT_EQ(engine.recordedPacketCount(), beforePause);

    ASSERT_TRUE(engine.resume());
    runtime.paceSnapshotWriter();
    runtime.packet(PacketIds::UpdateBlock, "resumed_update");
    for (int step = 0; step < 3; ++step) {
        runtime.catchUp(5);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    ASSERT_GE(reader.meta().chunks.size(), 2u);
    std::vector<ReplayPacketEvent> snapshot;
    ASSERT_TRUE(reader.loadChunkSnapshot(1, snapshot, nullptr, &err)) << err;
    bool sawPausedConfig = false;
    for (auto const& packet : snapshot) {
        if (packet.packetId == PacketIds::StartGame && packet.payload == startPacket(2.f)) {
            sawPausedConfig = true;
        }
    }
    EXPECT_TRUE(sawPausedConfig);

    // loadChunkSnapshot rewinds the reader onto the requested chunk, so the chunk 1 snapshot check above left
    // the cursor past chunk 0, where resumed_update was written before rotation. Reposition to each chunk and
    // read only that chunk's ticks, so every timeline segment is checked exactly once.
    bool sawResumedUpdate = false;
    int  chunkIdx         = 0;
    int  chunkStartTick   = 0;
    for (auto const& [chunkName, chunkMeta] : reader.meta().chunks) {
        (void)chunkName;
        int const                      chunkEndTick = chunkStartTick + std::max(0, chunkMeta.duration);
        std::vector<ReplayPacketEvent> chunkSnapshot;
        ASSERT_TRUE(reader.loadChunkSnapshot(chunkIdx, chunkSnapshot, nullptr, &err)) << err;
        while (true) {
            ReplayTickBatch batch;
            bool            reachedEnd = false;
            ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
            if (reachedEnd || batch.tickIndex >= chunkEndTick) break;
            for (auto const& packet : batch.packets) {
                EXPECT_NE(packet.payload, startPacket(2.f));
                EXPECT_NE(packet.payload, "paused_update");
                if (packet.packetId == PacketIds::UpdateBlock && packet.payload == "resumed_update") {
                    sawResumedUpdate = true;
                }
            }
        }
        chunkStartTick = chunkEndTick;
        ++chunkIdx;
    }
    EXPECT_TRUE(sawResumedUpdate);
}

TEST(RecorderTest, PassiveCacheBackendSeedsAndSavesAcrossWorldExit) {
    ScopedTempDir temp("passive_cache_save");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    runtime.pose.fov     = 70.f;
    runtime.apply();
    EXPECT_TRUE(runtime.state().packetCaptureEnabled);

    runtime.packet(PacketIds::StartGame, startPacket());
    runtime.packet(PacketIds::FullChunkData, terrain(0).level.payload);
    runtime.packet(
        PacketIds::SubChunkPacket,
        buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    for (int tick = 0; tick < 3; ++tick) {
        runtime.pose.x += 2.0f;
        runtime.packet(PacketIds::UpdateBlock, "passive_block_" + std::to_string(tick));
        runtime.catchUp(20);
    }

    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.savePendingRecording("Passive Clip", &savedPath, &err)) << err;
    EXPECT_FALSE(engine.hasPendingRecording());
    runtime.session.inWorld = runtime.session.worldReady = false;
    runtime.session.guard.sessionId                      = 0;
    runtime.session.connectionId                         = 0;
    game::fake::emitSessionChanged(runtime.ctx, runtime.session);
    EXPECT_FALSE(engine.capture().hasPassiveCacheData());
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    EXPECT_EQ(reader.meta().storageVersion, 0);
    EXPECT_GE(reader.totalTicks(), 3);

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err)) << err;

    bool sawStartGame  = false;
    bool sawLevelChunk = false;
    bool sawSubChunk   = false;
    for (auto const& pkt : snapPackets) {
        if (pkt.packetId == PacketIds::StartGame && pkt.payload == startPacket()) {
            sawStartGame = true;
        }
        if (pkt.packetId == PacketIds::FullChunkData && pkt.payload == terrain(0).level.payload) {
            sawLevelChunk = true;
        }
        if (pkt.packetId == PacketIds::SubChunkPacket) {
            sawSubChunk = true;
        }
    }
    EXPECT_TRUE(sawStartGame);
    EXPECT_TRUE(sawLevelChunk);
    EXPECT_TRUE(sawSubChunk);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(batch.tickIndex, 0);
}

TEST(RecorderIntegrationTest, FlushesPersistentBlockAndItemUpdatesOnNormalTicks) {
    ScopedTempDir temp("live_persistent_updates");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    PersistentBlockUpdateEntry const expectedBlock{
        .x        = 12,
        .y        = 65,
        .z        = -34,
        .layer    = 0u,
        .blockNbt = "fake_block_nbt_payload",
    };
    PersistentItemUpdateEntry const expectedItem{
        .actorUniqueId  = 101,
        .actorRuntimeId = 202u,
        .slot           = PersistentItemSlotKind::MainHand,
        .wasNonEmpty    = true,
        .itemNbt        = "fake_item_nbt_payload",
    };

    auto& delta = runtime.inputs.persistentUpdates;
    delta.blocks.push_back(expectedBlock);
    delta.items.push_back(expectedItem);
    runtime.packet(PacketIds::UpdateBlock, "persistent");

    runtime.tick();
    delta = {};
    runtime.apply();

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    ASSERT_GE(reader.totalTicks(), 1);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(batch.persistentBlockUpdates.size(), 1u);
    EXPECT_EQ(batch.persistentBlockUpdates[0], expectedBlock);
    ASSERT_EQ(batch.persistentItemUpdates.size(), 1u);
    EXPECT_EQ(batch.persistentItemUpdates[0], expectedItem);
}

TEST(RecorderTest, TickStateFailureAbortsTheRecording) {
    ScopedTempDir temp("tick_state_failure");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    EXPECT_TRUE(engine.isRecording());

    game::fake::failNextRecordingCall(
        runtime.ctx,
        "readLocalActor",
        game::ErrorCode::Failed,
        "The local player is not ready while writing replayable player state"
    );
    runtime.packet(PacketIds::UpdateBlock, "must_not_be_written");

    runtime.tick();

    EXPECT_FALSE(engine.isRecording());
    EXPECT_FALSE(engine.hasPendingRecording());
    EXPECT_EQ(engine.captureMode(), game::PacketCaptureMode::Passive);
    EXPECT_EQ(runtime.failure(), "readLocalActor: The local player is not ready while writing replayable player state");

    runtime.detach();
}

TEST(RecorderTest, PassiveBackendRotatesChunksAndTracksPoseMovementAndCamera) {
    ScopedTempDir temp("passive_rotate_pose");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(10);

    // Idle capture seeds the passive cache used by the first unified snapshot.
    runtime.packet(PacketIds::StartGame, startPacket());
    runtime.packet(PacketIds::FullChunkData, terrain(0).level.payload);

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.paceSnapshotWriter();

    for (int step = 0; step < 3; ++step) {
        runtime.pose.x += 4.0f;
        runtime.packet(PacketIds::UpdateBlock, "rotate_block_" + std::to_string(step));
        runtime.catchUp(5);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    ASSERT_GE(reader.meta().chunks.size(), 2u);
    ASSERT_GE(reader.totalTicks(), 15);

    std::vector<ReplayPacketEvent> chunk1Packets;
    PlaybackSnapshotContext        chunk1Ctx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(1, chunk1Packets, &chunk1Ctx, &err)) << err;
}

// An empty payload is what a platform reports when the native packet object is gone. It is dropped before it is
// queued, counted, or assigned a chunk-cache index, so the packets around it keep the indices they would have had.
TEST(RecorderTest, SkipsEmptyObservedPacketWithoutShiftingCacheOrCounts) {
    ScopedTempDir temp("skip_empty_observed");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;

    runtime.packet(PacketIds::StartGame, startPacket());

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    std::string const keptChunk  = terrain(0, "kept_level_chunk").level.payload;
    std::string const keptUpdate = "kept_update_block";
    runtime.packet(PacketIds::FullChunkData, {});
    runtime.packet(PacketIds::FullChunkData, keptChunk);
    runtime.packet(PacketIds::UpdateBlock, {});
    runtime.packet(PacketIds::UpdateBlock, keptUpdate);
    runtime.tick();

    EXPECT_EQ(engine.recordedPacketCount(), 2u);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;

    std::vector<ReplayPacketEvent> snapshotPackets;
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapshotPackets, nullptr, &err)) << err;
    int emptySnapshotChunks = 0;
    for (auto const& packet : snapshotPackets) {
        if (packet.packetId == PacketIds::FullChunkData && packet.payload.empty()) {
            ++emptySnapshotChunks;
        }
    }
    EXPECT_EQ(emptySnapshotChunks, 0);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    int emptyUpdates    = 0;
    int keptUpdates     = 0;
    int emptyFullChunks = 0;
    int keptFullChunks  = 0;
    for (auto const& packet : batch.packets) {
        if (packet.payload.empty()) {
            if (packet.packetId == PacketIds::UpdateBlock) ++emptyUpdates;
            if (packet.packetId == PacketIds::FullChunkData) ++emptyFullChunks;
        }
        if (packet.packetId == PacketIds::UpdateBlock && packet.payload == keptUpdate) ++keptUpdates;
        if (packet.packetId == PacketIds::FullChunkData && packet.payload == keptChunk) ++keptFullChunks;
    }
    EXPECT_EQ(emptyUpdates, 0);
    EXPECT_EQ(keptUpdates, 1);
    EXPECT_EQ(emptyFullChunks, 0);
    EXPECT_EQ(keptFullChunks, 1);
}

struct RecordedChunk {
    core::format::ReplaySnapshotBatch snapshot;
    std::vector<ReplayTickBatch>      ticks;
    bool                              forced{};

    std::vector<std::string> payloads(uint16_t id) const {
        std::vector<std::string> result;
        auto                     append = [&](auto const& packets) {
            for (auto const& p : packets) {
                if (p.packetId == id) result.push_back(p.payload);
            }
        };
        append(snapshot.packets);
        for (auto const& tick : ticks) append(tick.packets);
        return result;
    }
};

bool saveAndReadChunks(
    Recorder&                   engine,
    std::vector<RecordedChunk>& chunks,
    std::string&                err,
    std::filesystem::path*      savedPath = nullptr
) {
    std::filesystem::path path;
    PlaybackArchiveReader reader;
    if (!engine.stopAndSave(&path, &err) || !reader.open(path, &err)) return false;
    if (savedPath) *savedPath = path;
    int index = 0;
    for (auto const& [name, meta] : reader.meta().chunks) {
        (void)name;
        auto& chunk  = chunks.emplace_back();
        chunk.forced = meta.forcePlaySnapshot;
        if (!reader.loadChunkSnapshot(index, chunk.snapshot, &err)) return false;
        for (int i = 0; i < meta.duration; ++i) {
            bool end = false;
            if (!reader.readNextTick(chunk.ticks.emplace_back(), end, &err)) return false;
            if (end || reader.currentChunkIndex() != index) {
                err = "Unexpected chunk boundary in chunk " + std::to_string(index);
                return false;
            }
        }
        ++index;
    }
    return true;
}

void checkThumbnail(std::filesystem::path const& path) {
    std::string error;
    auto        icon = io::readEntry(path, "icon.png", 1024 * 1024, &error);
    ASSERT_TRUE(icon.has_value()) << error;
    media::DecodedRgbaImage image;
    ASSERT_TRUE(media::decodePngToRgba({reinterpret_cast<uint8_t const*>(icon->data()), icon->size()}, image));
    EXPECT_EQ(image.width, 640u);
    EXPECT_EQ(image.height, 360u);
    ASSERT_EQ(image.rgba.size(), 640u * 360u * 4u);
    EXPECT_EQ(image.rgba[3], 255u);
}

void enableThumbnails(RecordingGame& runtime) { game::fake::setFrameCaptureAvailable(runtime.ctx, true); }

enum class ObserverSource { Inbound, LocalView };

void checkObserverDrain(ObserverSource source, bool destroy) {
    std::promise<void> entered, release;
    auto               resume = release.get_future();
    auto               inside = entered.get_future();

    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = runtime.owner;
    enableThumbnails(runtime);
    std::string err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    ASSERT_TRUE(runtime.callbacks.packet && runtime.callbacks.localViewSample);
    for (int i = 1; i < Recorder::THUMBNAIL_CAPTURE_TICKS; ++i) runtime.tick();

    // Hold a nested game callback while the owner attempts to detach.

    game::fake::setMaxPendingCaptures(runtime.ctx, 1);
    auto ticket = game::render::requestFrameCapture(
        runtime.ctx,
        runtime.session.guard,
        {.targetWidth = 1, .targetHeight = 1},
        [&](game::FrameCaptureReceipt receipt) {
            if (receipt.error.code != game::ErrorCode::Evicted) return;
            entered.set_value();
            (void)resume.wait_for(std::chrono::seconds(30));
        }
    );
    ASSERT_TRUE(game::isOk(ticket));
    auto       callbacks = runtime.callbacks;
    auto const tick      = [&] { runtime.tick(); };
    callbacks.packet     = [packet = callbacks.packet, tick](game::PacketView const& view) {
        packet(view);
        tick();
    };
    callbacks.localViewSample = [frame = callbacks.localViewSample, tick](float alpha) {
        frame(alpha);
        tick();
    };
    runtime.detach();
    ASSERT_TRUE(game::isOk(game::client::installEvents(runtime.ctx, std::move(callbacks))));
    runtime.attached = true;
    runtime.syncMode();

    auto       callback = std::async(std::launch::async, [&] {
        if (source == ObserverSource::Inbound) runtime.packet(PacketIds::UpdateBlock, "live");
        else runtime.frame(0.5f);
    });
    bool const admitted = inside.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!admitted) {
        release.set_value();
        callback.get();
        ASSERT_TRUE(admitted);
        return;
    }
    EXPECT_GE(game::fake::inFlightCallbackCount(runtime.ctx), 2u);
    auto status = game::client::uninstallEvents(runtime.ctx);
    EXPECT_FALSE(game::isOk(status));
    if (auto error = game::errorOf(status)) EXPECT_EQ(error->code, game::ErrorCode::Busy);
    EXPECT_EQ(callback.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    release.set_value();
    callback.get();
    EXPECT_EQ(game::fake::inFlightCallbackCount(runtime.ctx), 0u);
    runtime.detach();
    if (destroy) engine.reset();
    else EXPECT_TRUE(game::isOk(engine->shutdown()));

    EXPECT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
}

TEST(RecorderTest, InFlightInboundObserverBlocksDetachAndDestruction) {
    checkObserverDrain(ObserverSource::Inbound, false);
    checkObserverDrain(ObserverSource::Inbound, true);
}

TEST(RecorderTest, InFlightLocalViewObserverBlocksDetachAndDestruction) {
    checkObserverDrain(ObserverSource::LocalView, false);
    checkObserverDrain(ObserverSource::LocalView, true);
}

TEST(RecorderTest, RestartRejectsInFlightViewAndStaleSoundCommit) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    std::string        err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    auto const first = engine.activeSessionIdentity().sessionId;
    ASSERT_TRUE(runtime.callbacks.memorySound && runtime.callbacks.localViewSample);
    game::fake::emitMemorySound(runtime.ctx, soundEvent("first"));

    // A queued sound and an uncommitted view must not cross the session boundary.
    runtime.pose.yaw = 90.f;
    runtime.frame(0.5f);
    runtime.detach();
    ASSERT_TRUE(engine.stopAndSave(nullptr, &err)) << err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.attach();
    runtime.pose.yaw = 0.f;
    runtime.tick();
    auto stale  = soundEvent("stale");
    stale.guard = runtime.session.guard;
    ++stale.guard.generation;
    engine.onMemorySound(stale);

    auto const second = engine.activeSessionIdentity().sessionId;
    ASSERT_NE(first, second);
    runtime.pose.yaw = 0.f;

    // Exercise the post-hash guard directly, including dedup history for identical audio bytes.
    core::recording::MemorySoundRecorder recorder;
    auto                                 commit = [&](uint64_t session, std::string_view name) {
        recorder.record(name, "RIFF", 4, true, 1.f, 16.f, 1.f, 1.f, false, false, [&] {
            return engine.activeSessionIdentity().sessionId == session;
        });
    };
    commit(first, "stale");
    EXPECT_TRUE(recorder.takePending().empty());
    commit(second, "fresh");
    auto const pending = recorder.takePending();
    ASSERT_EQ(pending.size(), 1u);
    EXPECT_EQ(pending.front().soundName, "fresh");
    EXPECT_EQ(pending.front().blob, "RIFF");

    runtime.tick();
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, chunks, err)) << err;
    ASSERT_FALSE(chunks.empty());
    for (auto const& chunk : chunks) {
        for (auto const& tick : chunk.ticks) {
            EXPECT_TRUE(tick.memorySounds.empty());
            EXPECT_TRUE(tick.localViewSamples.empty());
        }
    }
}

TEST(RecorderTest, StaleObserversStayClosedAcrossReattachAndDestruction) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = runtime.owner;
    std::string        err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    runtime.tick();
    game::fake::clearTrace(runtime.ctx);
    auto emit = [&](std::string_view name) {
        game::fake::emitPacket(runtime.ctx, {.packetId = PacketIds::UpdateBlock, .payload = name});
        game::fake::emitLocalViewFrame(runtime.ctx, 0.5f);
        game::fake::emitMemorySound(runtime.ctx, soundEvent(name));
        game::fake::emitDimensionTransitionPending(runtime.ctx, 1);
    };
    runtime.detach();
    emit("detached");
    runtime.attach();
    auto stale = runtime.session.guard;
    ++stale.generation;
    game::fake::emitPacket(runtime.ctx, {.guard = stale, .packetId = PacketIds::UpdateBlock, .payload = "superseded"});
    EXPECT_EQ(runtime.calls("readPlayerPose"), 0);
    emit("fresh");
    EXPECT_GT(runtime.calls("readPlayerPose"), 0);

    game::fake::emitDimensionTransitionPending(runtime.ctx, 0);
    runtime.tick();
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(*engine, chunks, err)) << err;
    std::vector<std::string> sounds;
    for (auto const& chunk : chunks) {
        for (auto const& tick : chunk.ticks) {
            for (auto const& sound : tick.memorySounds) sounds.emplace_back(sound.soundName);
        }
    }
    EXPECT_EQ(sounds, std::vector<std::string>{"fresh"});
    runtime.detach();
    engine.reset();
    auto const views = runtime.calls("readPlayerPose");
    emit("expired");
    EXPECT_EQ(runtime.calls("readPlayerPose"), views);
    EXPECT_EQ(game::fake::inFlightCallbackCount(runtime.ctx), 0u);
}

using PlayerUuid = std::array<uint8_t, 16>;

void emitLocalIdentity(RecordingGame& runtime, PlayerUuid const& source) {
    ByteBuffer start;
    start.writeVarInt64(42);
    start.writeUnsignedVarInt64(7);
    start.writeVarInt(1);
    for (float value : {1.0f, 64.0f, 2.0f, 0.0f, 90.0f}) start.writeFloat(value);
    runtime.packet(PacketIds::StartGame, std::string(start.view()));
    ByteBuffer list;
    list.writeUnsignedVarInt(1);
    list.writeByte(1);
    list.writeByte(0);
    list.write(source.data(), source.size());
    list.writeVarInt64(42);
    list.writeString("Local");
    runtime.packet(PacketIds::PlayerList, std::string(list.view()));
}

// A1-P1-01
TEST(RecorderTest, UnresolvedIdentityDefersSensitivePacketsAndDropsUnresolvedOnClose) {
    PlayerUuid const source{0x11};
    PlayerUuid const target{0xaa};
    auto             skin = [](PlayerUuid const& uuid, std::string const& label) {
        return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + label;
    };
    for (bool resolve : {true, false}) {
        RecordingTestWorld world;
        auto&              runtime = world.runtime;
        auto&              engine  = *runtime.owner;
        engine.setTargetUuidGenerator([&] { return target; });
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        EXPECT_EQ(engine.activeSessionIdentity().localPlayerTargetUuid, target);
        // Lose the live identity after seeding a valid snapshot, before sensitive traffic arrives.
        runtime.session.localIdentityTrusted = false;
        runtime.apply();
        engine.capture().clearPassiveCache();
        auto const local  = core::protocol::encodeRemoveActor(42);
        auto const remote = core::protocol::encodeRemoveActor(99);
        runtime.packet(PacketIds::PlayerSkin, skin(source, "before"), std::nullopt);
        runtime.packet(PacketIds::RemoveActor, local);
        runtime.packet(PacketIds::RemoveActor, remote);
        runtime.tick();
        EXPECT_EQ(engine.capture().sensitivePacketStats().deferredCount, 3u);
        if (resolve) {
            emitLocalIdentity(runtime, source);
            runtime.packet(PacketIds::PlayerSkin, skin(source, "manual"), 0u);
            runtime.packet(PacketIds::PlayerSkin, skin(source, "cereal"), 5u);
            runtime.packet(PacketIds::PlayerSkin, skin(source, "invalid-6"), 6u);
            runtime.packet(PacketIds::PlayerSkin, skin(source, "invalid-99"), 99u);
            runtime.tick();
            auto const stats = engine.capture().sensitivePacketStats();
            EXPECT_GE(stats.flushedRemappedCount, 2u);
            EXPECT_GE(stats.flushedRemoteCount, 1u);
        }

        std::vector<RecordedChunk> chunks;
        ASSERT_TRUE(saveAndReadChunks(engine, chunks, err)) << err;
        ASSERT_EQ(chunks.size(), 1u);
        auto const& chunk = chunks.front();
        ASSERT_FALSE(chunk.ticks.empty());
        for (auto const& p : chunk.ticks.front().packets) {
            EXPECT_NE(p.packetId, PacketIds::PlayerSkin);
            EXPECT_NE(p.packetId, PacketIds::RemoveActor);
        }
        if (!resolve) {
            EXPECT_GT(engine.capture().sensitivePacketStats().droppedUnresolvedCount, 0u);
            EXPECT_TRUE(chunk.payloads(PacketIds::PlayerSkin).empty());
            EXPECT_TRUE(chunk.payloads(PacketIds::RemoveActor).empty());
            continue;
        }
        ASSERT_GE(chunk.ticks.size(), 2u);
        auto const  remapped = core::protocol::encodeRemoveActor(core::protocol::kRecordedPlayerUniqueId);
        auto const& packets  = chunk.ticks[1].packets;
        auto        count    = [&](uint16_t id, std::string const& payload) {
            return std::count_if(packets.begin(), packets.end(), [&](auto const& p) {
                return p.packetId == id && p.payload == payload;
            });
        };
        EXPECT_EQ(count(PacketIds::PlayerSkin, skin(target, "before")), 1);
        EXPECT_EQ(count(PacketIds::PlayerSkin, skin(target, "manual")), 1);
        EXPECT_EQ(count(PacketIds::PlayerSkin, skin(target, "cereal")), 1);
        EXPECT_EQ(count(PacketIds::RemoveActor, remapped), 1);
        EXPECT_EQ(count(PacketIds::RemoveActor, remote), 1);
        EXPECT_EQ(chunk.payloads(PacketIds::PlayerSkin).size(), 3u);
        EXPECT_EQ(chunk.payloads(PacketIds::RemoveActor).size(), 2u);
    }
}

// A1-P1-03
TEST(RecorderTest, MultiTickDimensionTransitionStagingCommitCloseTimeoutAndConsecutive) {
    enum class Case { Commit, Close, Timeout, Consecutive };
    for (auto scenario : {Case::Commit, Case::Close, Case::Timeout, Case::Consecutive}) {
        RecordingTestWorld world;
        auto&              runtime = world.runtime;
        auto&              engine  = *runtime.owner;
        std::string        err;
        runtime.inputs.columns.clear();
        runtime.apply();
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        runtime.tick();
        if (scenario == Case::Timeout) engine.setDimensionTransitionTimeoutTicks(3);
        auto change = [&](int id) {
            game::fake::emitDimensionTransitionPending(runtime.ctx, id);
            ByteBuffer buf;
            buf.writeVarInt(id);
            runtime.packet(PacketIds::ChangeDimension, std::string(buf.view()));
            runtime.packet(PacketIds::UpdateBlock, "marker_" + std::to_string(id));
        };
        change(1);
        auto const late = buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4));
        if (scenario == Case::Commit) {
            runtime.tick();
            runtime.packet(PacketIds::SubChunkPacket, late);
            runtime.tick();
        } else if (scenario == Case::Timeout) {
            for (int i = 0; i < 4; ++i) runtime.tick();
            EXPECT_EQ(engine.dimensionTransitionStats().discardedOnTimeout, 1u);
        } else if (scenario == Case::Consecutive) {
            change(2);
            runtime.tick();
            EXPECT_GE(engine.dimensionTransitionStats().supersededTransitions, 1u);
        }
        bool const commit = scenario == Case::Commit || scenario == Case::Consecutive;
        int const  target = scenario == Case::Consecutive ? 2 : 1;
        if (commit) {
            runtime.dimension(target);
            runtime.tick(); // Close the old dimension.
            runtime.tick(); // Commit the new snapshot and flush staged packets.
        }
        std::vector<RecordedChunk> chunks;
        ASSERT_TRUE(saveAndReadChunks(engine, chunks, err)) << err;
        if (scenario == Case::Close) EXPECT_EQ(engine.dimensionTransitionStats().discardedOnClose, 1u);
        ASSERT_EQ(chunks.size(), commit ? 2u : 1u);
        EXPECT_EQ(chunks[0].snapshot.context.dimensionId, 0);
        EXPECT_TRUE(chunks[0].payloads(PacketIds::UpdateBlock).empty());
        EXPECT_TRUE(chunks[0].payloads(PacketIds::ChangeDimension).empty());
        if (!commit) continue;
        EXPECT_TRUE(chunks[1].forced);
        EXPECT_EQ(chunks[1].snapshot.context.dimensionId, target);
        auto const markers = chunks[1].payloads(PacketIds::UpdateBlock);
        ASSERT_EQ(markers.size(), 1u);
        EXPECT_EQ(markers.front(), "marker_" + std::to_string(target));
        if (scenario == Case::Commit) {
            auto const oldTerrain = chunks[0].payloads(PacketIds::SubChunkPacket);
            ASSERT_EQ(oldTerrain.size(), 1u);
            EXPECT_EQ(oldTerrain.front(), late);
            auto const newTerrain = chunks[1].payloads(PacketIds::SubChunkPacket);
            EXPECT_EQ(newTerrain, std::vector<std::string>{terrain(target).subs.front().payload});
        }
    }
}

// A1-P1-04
TEST(RecorderTest, InitialSnapshotNotReadyAndPendingDoNotAbortStartupAndUnknownDimensionFlag) {
    for (bool bounds : {false, true}) {
        RecordingTestWorld world;
        auto&              runtime = world.runtime;
        auto&              dim     = runtime.session;
        dim.guard.dimensionId      = 7;
        dim.readyToRender          = false;
        dim.loadingScreenVisible   = bounds;
        if (bounds)
            runtime.inputs.profiles[7] = {
                7,
                "custom:sky",
                {-128, 512, true, false}
            };
        else
            runtime.inputs.profiles[7] = {
                7,
                "",
                {-64, 320, false, true}
            };
        runtime.inputs.columns[{0, 0}].data = terrain(7);

        runtime.apply();
        auto& engine = *runtime.owner;
        engine.onSessionChanged(dim);
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        runtime.tick();
        EXPECT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.recordedTicks(), 0);
        dim.loadingScreenVisible = true;
        dim.readyToRender        = true;
        runtime.tick();
        EXPECT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.recordedTicks(), 0);
        dim.loadingScreenVisible = false;
        runtime.tick();
        EXPECT_EQ(engine.recordedTicks(), 1);
        std::vector<RecordedChunk> chunks;
        ASSERT_TRUE(saveAndReadChunks(engine, chunks, err)) << err;
        ASSERT_EQ(chunks.size(), 1u);
        EXPECT_FALSE(chunks[0].ticks.empty());
        auto const& ctx = chunks[0].snapshot.context;
        EXPECT_EQ(ctx.dimensionId, 7);
        EXPECT_EQ(ctx.degradedDimensionRange, !bounds);
        if (bounds) {
            EXPECT_EQ(ctx.dimensionMinHeight, -128);
            EXPECT_EQ(ctx.dimensionMaxHeight, 512);
            EXPECT_EQ(ctx.dimensionName, "custom:sky");
        }
    }
}

void expectLocalPose(ReplayTickBatch const& tick, LivePose const& pose) {
    ASSERT_EQ(tick.entityMoves.size(), 1u);
    auto const& move = tick.entityMoves.front();
    EXPECT_EQ(move.actorUniqueId, core::protocol::kRecordedPlayerUniqueId);
    EXPECT_FLOAT_EQ(move.x, pose.x);
    EXPECT_FLOAT_EQ(move.y, pose.y);
    EXPECT_FLOAT_EQ(move.z, pose.z);
    EXPECT_FLOAT_EQ(move.yaw, pose.yaw);
    EXPECT_FLOAT_EQ(move.pitch, pose.pitch);
    ASSERT_TRUE(tick.localCamera.has_value());
    EXPECT_TRUE(tick.localCamera->hasView);
    EXPECT_FLOAT_EQ(tick.localCamera->viewX, pose.x);
    EXPECT_FLOAT_EQ(tick.localCamera->viewY, pose.y);
    EXPECT_FLOAT_EQ(tick.localCamera->viewZ, pose.z);
    EXPECT_FLOAT_EQ(tick.localCamera->viewYaw, pose.yaw);
    EXPECT_FLOAT_EQ(tick.localCamera->viewPitch, pose.pitch);
    EXPECT_FLOAT_EQ(tick.localCamera->fov, pose.fov);
}

// A1-P1-05
TEST(RecorderTest, RotationBoundarySharesSingleSampledPoseAndResetsTrackersAfterCommit) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    engine.setChunkDurationTicks(3);
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.paceSnapshotWriter();
    auto setView = [&](LivePose const& pose) {
        runtime.pose = pose;
        game::CameraPose view{{pose.x, pose.y, pose.z}, pose.yaw, pose.pitch, 0.f, pose.fov, true};
        runtime.inputs.camera = game::RenderedCamera{view, view};
    };
    runtime.tick();
    runtime.tick();
    LivePose const boundary{12.0f, 72.0f, -8.0f, 45.0f, 15.0f, 75.0f, true};
    // The first slice starts rotation; the second samples the pose for the boundary and snapshot.
    runtime.tick();
    setView(boundary);
    // One sampled pose closes the old chunk; the remaining logical tick has no new sample.
    runtime.catchUp(2);
    runtime.paceSnapshotWriter();
    LivePose const next{15.f, 74.f, -9.f, 70.f, -10.f, 78.f, true};
    setView(next);
    runtime.tick();
    ASSERT_NE(engine.capture().readLivePose().x, boundary.x);

    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, chunks, err)) << err;
    ASSERT_EQ(chunks.size(), 2u);
    ASSERT_EQ(chunks[0].ticks.size(), 4u);
    expectLocalPose(chunks[0].ticks.back(), boundary);
    auto const& snapshot = chunks[1].snapshot;
    auto const& ctx      = snapshot.context;
    EXPECT_FLOAT_EQ(ctx.x, boundary.x);
    EXPECT_FLOAT_EQ(ctx.y, boundary.y);
    EXPECT_FLOAT_EQ(ctx.z, boundary.z);
    EXPECT_FLOAT_EQ(ctx.yaw, boundary.yaw);
    EXPECT_FLOAT_EQ(ctx.pitch, boundary.pitch);
    EXPECT_TRUE(ctx.hasView);
    EXPECT_FLOAT_EQ(ctx.viewX, ctx.x);
    EXPECT_FLOAT_EQ(ctx.viewY, ctx.y);
    EXPECT_FLOAT_EQ(ctx.viewZ, ctx.z);
    EXPECT_FLOAT_EQ(ctx.viewYaw, ctx.yaw);
    EXPECT_FLOAT_EQ(ctx.viewPitch, ctx.pitch);
    auto const local =
        std::find_if(snapshot.packets.begin(), snapshot.packets.end(), [](auto const& p) { return p.isLocalPlayer; });
    ASSERT_TRUE(local != snapshot.packets.end());
    auto const player = core::protocol::parseAddPlayerHeader(local->payload);
    ASSERT_TRUE(player.has_value());
    EXPECT_EQ(player->runtimeId, core::protocol::kRecordedPlayerRuntimeId);
    EXPECT_FLOAT_EQ(player->x, ctx.x);
    // AddPlayer encodes feet, while the snapshot and timeline use eye coordinates.
    EXPECT_FLOAT_EQ(player->y, ctx.y - core::camera::kPlayerEyeHeight);
    EXPECT_FLOAT_EQ(player->z, ctx.z);
    EXPECT_FLOAT_EQ(player->yaw, ctx.yaw);
    EXPECT_FLOAT_EQ(player->pitch, ctx.pitch);
    ASSERT_GE(chunks[1].ticks.size(), 2u);
    EXPECT_TRUE(chunks[1].ticks[0].entityMoves.empty());
    EXPECT_FALSE(chunks[1].ticks[0].localCamera.has_value());
    expectLocalPose(chunks[1].ticks[1], next);
    // Closing samples the same live pose again, after the snapshot commit has reset the camera cache.
    ASSERT_EQ(chunks[1].ticks.size(), 3u);
    EXPECT_TRUE(chunks[1].ticks.back().entityMoves.empty());
    EXPECT_FALSE(chunks[1].ticks.back().localCamera.has_value());
}

// A1-P2-18
TEST(RecorderTest, MultiTickCatchupFollowsUnifiedRotationStateMachineAndPreservesDuration) {
    enum class Case { Immediate, Pending, Failed };
    for (auto scenario : {Case::Immediate, Case::Pending, Case::Failed}) {
        RecordingTestWorld world(CaptureMode::Live);
        auto&              runtime = world.runtime;
        auto&              engine  = *runtime.owner;

        engine.setChunkDurationTicks(3);
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        runtime.paceSnapshotWriter();
        int totalInputTicks = scenario == Case::Immediate ? 7 : 5;
        if (scenario == Case::Failed)
            game::fake::failNextRecordingCall(
                runtime.ctx,
                "isWorldReady",
                game::ErrorCode::Failed,
                "catch-up rotation failed"
            );
        runtime.catchUp(totalInputTicks);
        for (int attempt = 0; attempt < 10 && engine.isRecording() && runtime.calls("isWorldReady") < 2; ++attempt) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            runtime.tick();
            ++totalInputTicks;
        }

        if (scenario == Case::Failed) {
            EXPECT_FALSE(engine.isRecording());
            EXPECT_FALSE(engine.hasPendingRecording());
            EXPECT_EQ(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(runtime.failure(), "isWorldReady: catch-up rotation failed");
            EXPECT_EQ(engine.captureMode(), game::PacketCaptureMode::Passive);

            continue;
        }
        if (scenario == Case::Pending) {
            EXPECT_GT(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            runtime.session.worldReady = false;
            runtime.tick();
            ++totalInputTicks;
            EXPECT_GT(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            runtime.session.worldReady = true;
        }
        for (int i = 0; i < 12 && engine.pendingCatchupTicks() > 0; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            runtime.tick();
            ++totalInputTicks;
        }

        ASSERT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.pendingCatchupTicks(), 0);
        EXPECT_EQ(engine.recordedTicks(), totalInputTicks);
        EXPECT_GE(runtime.calls("enumerateLoadedColumns"), 3);
        std::filesystem::path path;
        ASSERT_TRUE(engine.stopAndSave(&path, &err)) << err;
        int const             expectedArchiveTicks = totalInputTicks + 1;
        PlaybackArchiveReader reader;
        ASSERT_TRUE(reader.open(path, &err)) << err;
        EXPECT_EQ(reader.totalTicks(), expectedArchiveTicks);
        int              sum = 0;
        std::vector<int> durations;
        for (auto const& [name, meta] : reader.meta().chunks) {
            (void)name;
            sum += meta.duration;
            durations.push_back(meta.duration);
        }
        EXPECT_EQ(sum, expectedArchiveTicks);
        ASSERT_GE(durations.size(), 2u);
        EXPECT_GE(durations.front(), 3);
        EXPECT_TRUE(std::all_of(durations.begin(), durations.end(), [](int n) { return n > 0; }));
    }
}

TEST(RecorderTest, SessionTargetUuidIsConsistentAcrossSnapshotsAndTimelineAndChangesPerSession) {
    ScopedTempDir temp("recording_session_uuid");

    using Uuid = std::array<uint8_t, 16>;
    Uuid const    source{0x11};
    Uuid const    uuidA{0xaa};
    Uuid const    uuidB{0xbb};
    int           generated = 0;
    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    runtime.session.localIdentityTrusted = true;
    runtime.session.localActorId         = 42;
    runtime.session.localRuntimeId       = 7;
    runtime.session.localPlayerUuid      = source;
    runtime.pose                         = {1.f, 64.f, 2.f, 90.f, 0.f, 75.f, true};
    runtime.apply();
    auto& engine = *runtime.owner;
    engine.setTargetUuidGenerator([&] { return generated++ == 0 ? uuidA : uuidB; });
    engine.setChunkDurationTicks(10);

    emitLocalIdentity(runtime, source);

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    auto const first = engine.activeSessionIdentity();
    EXPECT_EQ(first.localPlayerTargetUuid, uuidA);
    runtime.paceSnapshotWriter();
    runtime.tick();
    auto const skin = [](Uuid const& uuid) {
        return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + "skin";
    };
    runtime.packet(PacketIds::PlayerSkin, skin(source));
    for (int tick = 1; tick < 15; ++tick) runtime.tick();
    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(savedPath, &err)) << err;
    // Leave the reader at chunk zero for the live timeline check below.
    for (int chunk : {1, 0}) {
        std::vector<ReplayPacketEvent> packets;
        ASSERT_TRUE(reader.loadChunkSnapshot(chunk, packets, nullptr, &err)) << err;
        auto const local = std::find_if(packets.begin(), packets.end(), [](auto const& p) { return p.isLocalPlayer; });
        ASSERT_TRUE(local != packets.end());
        auto const player = core::protocol::parseAddPlayerHeader(local->payload);
        ASSERT_TRUE(player.has_value());
        EXPECT_EQ(player->uuid, first.localPlayerTargetUuid);
    }
    bool sawSkin = false;
    for (int tick = 0; tick < 10; ++tick) {
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
        if (reachedEnd) break;
        for (auto const& packet : batch.packets) {
            if (packet.packetId != PacketIds::PlayerSkin) continue;
            EXPECT_EQ(packet.payload, skin(uuidA));
            sawSkin = true;
        }
    }
    EXPECT_TRUE(sawSkin);

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    auto const second = engine.activeSessionIdentity();
    EXPECT_EQ(second.sessionId, first.sessionId + 1);
    EXPECT_EQ(second.localPlayerTargetUuid, uuidB);
    EXPECT_NE(second.localPlayerTargetUuid, first.localPlayerTargetUuid);
    EXPECT_EQ(generated, 2);
    engine.discard();
    runtime.detach();
}

TEST(RecorderTest, ThumbnailCaptureIsSessionBoundAndClearsOnDiscardAndRestart) {
    ScopedTempDir temp("recording_session_thumbnail");

    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    enableThumbnails(runtime);
    auto&                 engine = *runtime.owner;
    std::vector<uint64_t> requestedSessions;
    auto                  advance = [&] {
        auto const before = game::fake::actions(runtime.ctx).captures.size();
        runtime.tick();
        auto const after = game::fake::actions(runtime.ctx).captures.size();
        if (after != before) {
            EXPECT_EQ(after, before + 1);
            requestedSessions.push_back(engine.activeSessionIdentity().sessionId);
        }
    };
    constexpr int capture = Recorder::THUMBNAIL_CAPTURE_TICKS;
    constexpr int settled = capture + Recorder::THUMBNAIL_SETTLE_TICKS;
    std::string   err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 1; tick < settled; ++tick) {
        advance();
        if (tick < capture) {
            EXPECT_TRUE(requestedSessions.empty());
        } else {
            EXPECT_TRUE(engine.isThumbnailPending());
        }
    }
    EXPECT_EQ(requestedSessions, std::vector<uint64_t>{1});
    engine.discard();
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_FALSE(engine.capture().saveCapturedThumbnailPng(1, temp.child("discarded.png")));
    EXPECT_FALSE(std::filesystem::exists(temp.child("discarded.png")));
    EXPECT_FALSE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_FALSE(engine.isThumbnailPending());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < 5; ++tick) advance();
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_EQ(requestedSessions.size(), 1u);
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));
    EXPECT_FALSE(io::readEntry(savedPath, "icon.png", 4096, nullptr).has_value());

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < settled; ++tick) advance();
    EXPECT_FALSE(engine.isThumbnailPending());
    EXPECT_EQ(requestedSessions, (std::vector<uint64_t>{1, 3}));
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_FALSE(engine.capture().saveCapturedThumbnailPng(1, temp.child("stale.png")));
    EXPECT_EQ(engine.activeSessionIdentity().sessionId, 3u);
    auto const output = runtime.staging() / "icon.png.tmp";
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_FALSE(std::filesystem::exists(output));
    checkThumbnail(savedPath);
}

TEST(RecorderTest, AppliesReplayModeProviderAndThumbnailRequestCallback) {
    testing::ScopedTempDir temp("recording_engine_callbacks");

    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    enableThumbnails(runtime);
    auto& engine                  = *runtime.owner;
    runtime.session.replayPreview = true;
    runtime.apply();
    EXPECT_TRUE(engine.isReplayMode());
    std::string err;
    EXPECT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(err.empty());

    runtime.session.replayPreview = false;
    runtime.apply();
    EXPECT_FALSE(engine.isReplayMode());

    err.clear();
    ASSERT_TRUE(engine.startRecording(&err));
    for (int tick = 0; tick < Recorder::THUMBNAIL_CAPTURE_TICKS; ++tick) {
        runtime.tick();
    }
    EXPECT_EQ(game::fake::actions(runtime.ctx).captures.size(), 1u);
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    engine.discard();
}

TEST(RecorderTest, RecorderDrivesNativeRecordingEndToEnd) {

    RecordingTestWorld world(CaptureMode::Live);
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    enableThumbnails(runtime);
    auto&          inputs = runtime.inputs;
    // Keep the retained rendered eye at (4, 64, 2) inside the sampler's 16-block teleport cutoff.
    LivePose const rotationPose{11.f, 70.f, 3.f, 52.f, 14.f, 76.f, true};
    runtime.session.readyToRender = false;
    auto const pack               = world.temp.child("pack");
    std::filesystem::create_directories(pack);
    std::string const uuid = "11111111-1111-1111-1111-111111111111";
    std::ofstream(pack / "manifest.json")
        << R"({"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})";
    std::ofstream(pack / "native.txt") << "pack";
    inputs.packs = {
        {uuid, "1.0.0", core::util::pathToUtf8(pack)}
    };
    ByteBuffer stack;
    stack.writeBool(false);
    stack.writeUnsignedVarInt(1);
    stack.writeString(uuid);
    stack.writeString("1.0.0");
    stack.writeString("");
    runtime.packet(PacketIds::ResourcePackStack, stack.view());
    auto update = [&](std::string const& marker) {
        auto& delta  = inputs.updatesByPacket[{PacketIds::UpdateBlock, marker}];
        delta.blocks = {
            {.x = 2, .y = 64, .z = 3, .blockNbt = "block-" + marker}
        };
        delta.items = {
            {.actorUniqueId  = 501,
             .actorRuntimeId = 502u,
             .slot           = PersistentItemSlotKind::MainHand,
             .wasNonEmpty    = true,
             .itemNbt        = "item-" + marker}
        };
        runtime.apply();
        runtime.packet(PacketIds::UpdateBlock, marker);
    };
    runtime.pose.yaw   = 10.f;
    runtime.pose.pitch = 12.f;
    runtime.apply();
    engine.setChunkDurationTicks(3);
    auto const& cb = runtime.callbacks;
    ASSERT_TRUE(cb.localViewSample && cb.packet && cb.dimensionPending && cb.memorySound);
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && !runtime.state().paused);
    auto const staging = runtime.staging();
    EXPECT_FALSE(staging.empty());
    EXPECT_EQ(engine.recordedTicks(), 0);

    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && runtime.state().paused);
    ASSERT_TRUE(engine.resume());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && !runtime.state().paused);
    runtime.session.readyToRender = true;
    runtime.tick();
    ASSERT_EQ(engine.recordedTicks(), 1);
    ASSERT_GE(runtime.calls("serializeItemRegistry"), 1);
    runtime.paceSnapshotWriter();
    inputs.camera = game::RenderedCamera{
        {{4.f, 64.f, 2.f}, 10.f, 12.f, 0.f, 91.f, true}
    };
    inputs.actors = {
        {.uniqueId = 501, .runtimeId = 502, .typeId = "minecraft:zombie", .position = {22.f, 64.f, 0.f}}
    };

    runtime.pose.yaw = 75.f;
    runtime.frame(0.5f);
    runtime.pose.yaw = 10.f;
    runtime.packet(PacketIds::PlaySound, "native-event", 0u);
    game::fake::emitMemorySound(runtime.ctx, soundEvent("native.hit"));
    update("live");
    auto const initial                  = inputs.columns.begin()->second.data;
    auto const rebuilt                  = terrain(0, "rebuilt");
    inputs.columns.begin()->second.data = rebuilt;
    std::string cached(15, '\0');
    cached[4] = cached[5] = 1;
    runtime.packet(PacketIds::FullChunkData, cached);
    runtime.tick();
    EXPECT_EQ(engine.capture().terrainStats().deferredTerrainReconstructions, 1u);
    auto const reads = runtime.calls("readLocalActor");
    runtime.tick();
    EXPECT_EQ(engine.capture().terrainStats().reconstructedTerrainPackets, 2u);
    EXPECT_GT(runtime.calls("readLocalActor"), reads);
    runtime.pose = rotationPose;
    runtime.tick();
    inputs.camera.reset();
    runtime.tick();
    game::fake::emitDimensionTransitionPending(runtime.ctx, 1);
    update("staged");
    runtime.dimension(1);
    runtime.tick();
    runtime.tick();

    engine.setChunkDurationTicks(Recorder::RECORD_CHUNK_TICKS);
    for (int i = engine.recordedTicks(); i < Recorder::THUMBNAIL_CAPTURE_TICKS; ++i) runtime.tick();
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_EQ(runtime.staging(), staging);
    std::filesystem::path      path;
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, chunks, err, &path)) << err;

    runtime.detach();
    EXPECT_FALSE(runtime.state().packetCaptureEnabled);
    EXPECT_FALSE(engine.isRecording());
    EXPECT_EQ(runtime.calls("activeResourcePacks"), 1);
    checkThumbnail(path);
    auto const entry = io::readEntry(
        path,
        "resource_packs/" + core::io::packs::folderFor(core::io::packs::packKey(uuid, "1.0.0")) + "/native.txt",
        4096,
        &err
    );

    ASSERT_TRUE(entry.has_value()) << err;
    EXPECT_EQ(*entry, "pack");
    ASSERT_EQ(chunks.size(), 3u);
    EXPECT_EQ(chunks[1].snapshot.context.x, rotationPose.x);
    ASSERT_EQ(chunks[0].ticks.size(), 4u);
    ASSERT_TRUE(chunks[0].ticks.back().localCamera.has_value());
    EXPECT_EQ(chunks[0].ticks.back().localCamera->offsetX, 4.f - rotationPose.x);
    EXPECT_EQ(chunks[0].payloads(PacketIds::ItemRegistryPacket), std::vector<std::string>{inputs.itemRegistry});

    EXPECT_TRUE(chunks[2].forced);
    EXPECT_EQ(chunks[2].snapshot.context.dimensionId, 1);
    EXPECT_EQ(chunks[2].payloads(PacketIds::UpdateBlock), std::vector<std::string>{"staged"});
    EXPECT_EQ(chunks[0].payloads(PacketIds::PlaySound), std::vector<std::string>{"native-event"});
    ASSERT_GE(chunks[0].ticks.size(), 2u);
    auto const& tick = chunks[0].ticks[1];
    ASSERT_EQ(tick.localViewSamples.size(), 1u);
    EXPECT_EQ(tick.localViewSamples.front().yaw, 75.f);
    ASSERT_EQ(tick.memorySounds.size(), 1u);
    EXPECT_EQ(tick.memorySounds.front().soundName, "native.hit");
    ASSERT_TRUE(tick.localCamera.has_value());
    EXPECT_EQ(tick.localCamera->fov, 91.f);
    EXPECT_TRUE(std::any_of(tick.entityMoves.begin(), tick.entityMoves.end(), [](auto const& move) {
        return move.actorUniqueId == 501 && move.x == 22.f;
    }));
    std::vector<std::string> persistent;
    for (auto const& batch : chunks[0].ticks) {
        persistent.insert(persistent.end(), batch.persistentChunks.begin(), batch.persistentChunks.end());
    }
    EXPECT_EQ(persistent, std::vector<std::string>{rebuilt.persistentChunk});
    EXPECT_EQ(
        chunks[0].payloads(PacketIds::FullChunkData),
        (std::vector<std::string>{initial.level.payload, rebuilt.level.payload})
    );
    for (auto const& chunk : chunks) {
        std::vector<std::string> blocks, items;
        for (auto const& batch : chunk.ticks) {
            for (auto const& block : batch.persistentBlockUpdates) blocks.push_back(block.blockNbt);
            for (auto const& item : batch.persistentItemUpdates) items.push_back(item.itemNbt);
        }
        if (&chunk == &chunks[1]) {
            EXPECT_TRUE(blocks.empty());
            EXPECT_TRUE(items.empty());
        } else {
            std::string const marker = chunk.forced ? "staged" : "live";
            EXPECT_EQ(blocks, std::vector<std::string>{"block-" + marker});
            EXPECT_EQ(items, std::vector<std::string>{"item-" + marker});
        }
    }
}

} // namespace
} // namespace playback
