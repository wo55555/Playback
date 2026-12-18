#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/core/util/PathUtf8.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/IArchiveEntryWriter.h"
#include "playback/ports/ImageCodec.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include "fakes/FakeGame.h"
#include "testing/fake_packet_codec.h"
#include "testing/fakes/fake_platform_host.h"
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
using core::recording::RecordingEngine;
using core::recording::ReplayArchiveExporter;
using platform::io::LibzipArchive;
using ports::IZipArchive;
using testing::ScopedTempDir;
using testing::fakes::FakePlatformHost;
using testing::fakes::ScopedFakePlatformHost;

class ScopedLibzipPort {
public:
    ScopedLibzipPort() noexcept
    : mHadPrevious(ports::hasZipArchive()),
      mPrevious(mHadPrevious ? &ports::zipArchive() : nullptr) {
        ports::setZipArchive(&mArchive);
    }

    ~ScopedLibzipPort() { ports::setZipArchive(mHadPrevious ? mPrevious : nullptr); }

    ScopedLibzipPort(ScopedLibzipPort const&)            = delete;
    ScopedLibzipPort& operator=(ScopedLibzipPort const&) = delete;

    [[nodiscard]] LibzipArchive& get() noexcept { return mArchive; }

private:
    LibzipArchive mArchive;
    bool          mHadPrevious{false};
    IZipArchive*  mPrevious{nullptr};
};

[[nodiscard]] std::string buildSingleEntrySubChunkPacket(
    int32_t          dimension,
    int32_t          cx,
    int32_t          cy,
    int32_t          cz,
    std::string_view serializedBytes
) {
    ByteBuffer buf;
    buf.writeByte(0u);
    buf.writeVarInt(dimension);
    buf.writeUnsignedInt(static_cast<uint32_t>(cx));
    buf.writeUnsignedInt(static_cast<uint32_t>(cy));
    buf.writeUnsignedInt(static_cast<uint32_t>(cz));
    buf.writeUnsignedVarInt(1u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(1u);
    buf.writeByte(1u);
    buf.writeString(serializedBytes);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    return std::string(buf.view());
}

class ScopedFakePacketCodec {
public:
    ScopedFakePacketCodec() : mPrevious(ports::tryPacketCodec()) { ports::setPacketCodec(&mCodec); }
    ~ScopedFakePacketCodec() { ports::setPacketCodec(mPrevious); }

    ScopedFakePacketCodec(ScopedFakePacketCodec const&)            = delete;
    ScopedFakePacketCodec& operator=(ScopedFakePacketCodec const&) = delete;

private:
    testing::FakePacketCodec mCodec;
    ports::IPacketCodec*     mPrevious;
};


using LivePose = game::ActorPoseSample;

game::PacketView packetView(uint16_t id, std::string_view payload, std::optional<uint32_t> mode = {}) {
    return {
        .packetId          = id,
        .data              = reinterpret_cast<uint8_t const*>(payload.data()),
        .size              = payload.size(),
        .serializationMode = mode
    };
}

game::MemorySoundEvent soundEvent(std::string_view name, char const* data = "RIFF", size_t size = 4) {
    return {name, data, size, true, 1.f, 16.f, 1.f, 1.f, false, false};
}

game::WorldSnapshotStepResult liveSnapshot(int32_t dimension) {
    game::WorldSnapshotStepResult snapshot;
    snapshot.status        = game::WorldSnapshotStatus::Ready;
    snapshot.dimensionId   = dimension;
    auto& ctx              = snapshot.context;
    ctx.dimensionId        = dimension;
    ctx.dimensionName      = dimension == 1 ? "minecraft:nether" : "minecraft:overworld";
    ctx.dimensionMinHeight = dimension == 1 ? 0 : -64;
    ctx.dimensionMaxHeight = dimension == 1 ? 128 : 320;
    ctx.x = ctx.viewX = 10.f;
    ctx.y = ctx.viewY = 70.f;
    ctx.z = ctx.viewZ = -20.f;
    ctx.yaw = ctx.viewYaw = 45.f;
    ctx.pitch = ctx.viewPitch = 10.f;
    ctx.cameraOffsetY         = 1.5f;
    ctx.fov                   = 75.f;
    ctx.hasView               = true;
    snapshot.configurationPackets.push_back({PacketIds::StartGame, "config_start_game"});
    snapshot.levelChunkPackets.push_back({PacketIds::FullChunkData, "level_chunk_dim_" + std::to_string(dimension)});
    snapshot.subChunkPackets.push_back(
        {PacketIds::SubChunkPacket,
         buildSingleEntrySubChunkPacket(dimension, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))}
    );
    snapshot.localPlayerPayload = "local_player_snapshot_payload";
    return snapshot;
}

enum class CaptureMode { Passive, Live };

struct RecordingGame {
    ScopedFakePacketCodec            codec;
    game::fake::ScopedFakeContext    ctx;
    game::SessionState               session;
    game::CapabilitySnapshot         caps;
    game::fake::RecordingInputs      inputs;
    LivePose                         pose{10.f, 70.f, -20.f, 45.f, 10.f, 75.f, true};
    std::unique_ptr<RecordingEngine> owner;
    game::IngressCallbacks           callbacks;
    uint64_t                         tickIndex{};

    explicit RecordingGame(std::filesystem::path const& dir, CaptureMode mode = CaptureMode::Live) {
        game::fake::setGameVersion(ctx, "1.26.60");
        EXPECT_TRUE(game::isOk(game::client::probeStartup(ctx)));
        caps.clientTick.available = caps.packetCapture.available = caps.packetCodec.available = true;
        caps.observerPose.available = caps.packEmbedding.available = true;
        caps.worldSnapshot.available = caps.persistentChunks.available = mode == CaptureMode::Live;
        game::fake::setCapabilities(ctx, caps);
        session.guard   = {1, 42, 0};
        session.inWorld = session.worldReady = session.networkReady = true;
        session.playerAvailable = session.clientAvailable = session.readyToRender = true;
        session.worldName                                                         = "FakeLiveWorld";
        session.hasDimensionHeightRange                                           = true;
        session.localIdentityTrusted                                              = mode == CaptureMode::Live;
        session.localRuntimeId     = session.localIdentityTrusted ? 101u : 0u;
        inputs.protocolVersion     = 944;
        inputs.localViewSampleRate = 40;
        if (mode == CaptureMode::Live) inputs.initialSnapshot = inputs.rotationSnapshot = liveSnapshot(0);
        apply();
        owner = std::make_unique<RecordingEngine>(*ctx, dir);
        attach();
        owner->syncPassiveCapture(true, false);
    }
    ~RecordingGame() { detach(); }
    void attach() {
        owner->openIngress();
        callbacks = owner->makeIngressCallbacks();
        EXPECT_TRUE(game::isOk(game::client::installIngress(ctx, callbacks)));
    }
    void detach() {
        EXPECT_TRUE(game::isOk(game::client::detachIngress(ctx)));
        if (owner) owner->closeIngress();
        EXPECT_TRUE(game::isOk(game::client::quiesceCallbacks(ctx)));
    }
    void apply() {
        game::fake::setSessionState(ctx, session);
        game::fake::setRecordingInputs(ctx, inputs);
        game::CameraPose const camera{
            {pose.x, pose.y, pose.z},
            pose.yaw,
            pose.pitch,
            0.f,
            pose.fov,
            pose.valid
        };
        game::fake::setLiveCameraPose(ctx, camera);
    }
    void dimension(int32_t id) {
        session.guard.dimensionId = session.dimensionId = id;
        session.dimensionName                           = id == 1 ? "minecraft:nether" : "minecraft:the_end";
        session.dimensionMinHeight                      = 0;
        session.dimensionMaxHeight                      = id == 1 ? 128 : 256;
        apply();
    }
    void tick() {
        apply();
        game::fake::emitClientTick(ctx, {.tickIndex = ++tickIndex, .deltaSeconds = 0.05, .guard = session.guard});
    }
    // Client ingress advances one tick per callback. Exercise the batched entry point for catch-up.
    void catchUp(int delta, uint32_t packets) {
        apply();
        owner->onGameTick(delta, packets);
    }
    void packet(uint16_t id, std::string_view payload, std::optional<uint32_t> mode = {}) {
        game::fake::emitPacket(ctx, packetView(id, payload, mode));
    }
    void frame(float alpha) {
        apply();
        game::fake::emitLocalViewFrame(ctx, alpha);
    }
    game::fake::RecordingState state() const { return game::fake::recordingState(ctx); }
    std::filesystem::path      staging() const { return core::util::utf8ToPath(state().stagingDir.value()); }
    auto                       calls(std::string_view name) const {
        auto const trace = game::fake::traceSnapshot(ctx);
        return std::count(trace.begin(), trace.end(), name);
    }
    std::string failure() const {
        constexpr std::string_view prefix = "RecordingEngine: recording failed: ";
        for (auto const& line : game::fake::logMessages(ctx))
            if (line.starts_with(prefix)) return line.substr(prefix.size());
        return {};
    }
};

struct RecordingTestWorld {
    ScopedTempDir          temp{"recording_world"};
    FakePlatformHost       host{temp.path()};
    ScopedFakePlatformHost scopedHost{host};
    ScopedLibzipPort       zip;
    RecordingGame          runtime;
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

TEST(RecordingEngineTest, WriterFailurePreservesCommittedStagingButDiscardDeletesIt) {
    ScopedTempDir          temp("recording_writer_failure");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    RecordingGame          runtime(temp.child("replays"));
    std::filesystem::path  staging;
    std::string            err;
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
    ASSERT_TRUE(reader.open(zipPort.get(), output, &err)) << err;
    ASSERT_EQ(reader.meta().chunks.size(), 1u);
    std::vector<ReplayPacketEvent> snapshot;
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapshot, nullptr, &err)) << err;
    EXPECT_TRUE(std::any_of(snapshot.begin(), snapshot.end(), [](auto const& packet) {
        return packet.packetId == PacketIds::FullChunkData && packet.payload == "level_chunk_dim_0";
    }));
}

TEST(RecordingEngineTest, FirstCacheFlushFailurePreservesStagingWithoutPublishingChunk) {
    ScopedTempDir          temp("recording_cache_flush_failure");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    RecordingGame          runtime(temp.child("replays"));
    std::filesystem::path  staging;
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

TEST(RecordingEngineTest, ExportReplayPreservesExistingArchiveAndRetryableStaging) {
    ScopedTempDir          temp("recording_export_collision");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    RecordingGame          runtime(temp.child("replays"));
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

TEST(RecordingEngineTest, ExportReplayRejectsMissingChunkAndMissingCachePreservingStaging) {
    ScopedTempDir          temp("recording_missing_entries");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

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

TEST(RecordingEngineTest, ExportStatusTracksSavedAndPreservesPendingOnFailure) {
    ScopedTempDir          temp("recording_export_status");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    RecordingGame          runtime(temp.child("replays"));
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

TEST(RecordingEngineTest, ExportReplayPackWriterUsesAbstractArchiveEntryWriter) {
    ScopedTempDir          temp("recording_pack_writer");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    RecordingGame          runtime(temp.child("replays"));
    stageOneTick(runtime);

    std::array<uint8_t, 4> const                      bytes{0x41, 0x00, 0xff, 0x42};
    core::recording::ReplayResourcePackWriterFn const writePacks = [&](ports::IArchiveEntryWriter&  writer,
                                                                       std::filesystem::path const& staging) {
        EXPECT_EQ(staging, runtime.staging());
        EXPECT_TRUE(writer.writeBuffer("resource_packs/custom.txt", bytes, ports::ArchiveCompression::Store));
        return core::recording::ReplayResourcePackStats{1, 1, bytes.size()};
    };
    auto const  output = temp.child("packs.mcpr");
    std::string err;
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(runtime.staging(), output, "packs", writePacks, &err)) << err;
    auto const entry = zipPort.get().readEntry(output, "resource_packs/custom.txt", 4096, &err);
    ASSERT_TRUE(entry.has_value()) << err;
    EXPECT_EQ(std::vector<uint8_t>(entry->begin(), entry->end()), std::vector<uint8_t>(bytes.begin(), bytes.end()));
}

TEST(RecordingEngineTest, LiveSnapshotBackendRecordsRotatesAndExportsValidArchive) {
    ScopedTempDir    temp("live_snapshot_rotate");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(3);

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    EXPECT_TRUE(engine.isRecording());

    std::array<uint8_t, 4> const soundBytes{0x52, 0x49, 0x46, 0x46};
    std::array<uint8_t, 3> const modPayload{0x01, 0x02, 0x03};

    for (int tick = 0; tick < 5; ++tick) {
        runtime.pose.x   += 1.5f;
        runtime.pose.yaw += 5.0f;
        runtime.inputs.liveDelta.packets.push_back(
            game::SerializedPacketData{PacketIds::UpdateBlock, "live_block_tick_" + std::to_string(tick)}
        );
        runtime.inputs.liveDelta.entityMoves.push_back(
            game::EntityMoveSampleData{
                .actorUniqueId = 5001,
                .x             = 20.0f + static_cast<float>(tick),
                .y             = 64.0f,
                .z             = -5.0f,
                .pitch         = 0.0f,
                .yaw           = static_cast<float>(tick) * 10.0f,
                .headYaw       = static_cast<float>(tick) * 10.0f,
                .bodyYaw       = static_cast<float>(tick) * 10.0f,
                .onGround      = true,
                .isPlayer      = false,
            }
        );

        game::fake::emitMemorySound(
            runtime.ctx,
            soundEvent("custom.sound.hit", reinterpret_cast<char const*>(soundBytes.data()), soundBytes.size())
        );
        EXPECT_TRUE(engine.recordModData("test_mod:state", 0u, 1u, 5001, modPayload));
        runtime.frame(0.5f);
        runtime.tick();
        runtime.inputs.liveDelta = {};
    }

    runtime.apply(); // Closing writes another tick. Do not repeat the last live delta.
    EXPECT_GE(runtime.calls("beginRotationWorldSnapshot"), 1);
    EXPECT_GE((runtime.calls("notifySnapshotCommitted") - 1), 1);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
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
        if (pkt.packetId == PacketIds::StartGame && pkt.payload == "config_start_game") {
            sawConfig = true;
        }
        if (pkt.packetId == PacketIds::FullChunkData && pkt.payload == "level_chunk_dim_0") {
            sawLevelChunk = true;
        }
        if (pkt.packetId == PacketIds::SubChunkPacket) {
            sawSubChunk = true;
        }
        if (pkt.isLocalPlayer && pkt.payload == "local_player_snapshot_payload") {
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

TEST(RecordingEngineTest, LiveSnapshotBackendPendingSaveAndDiscardLifecycle) {
    ScopedTempDir    temp("live_pending_lifecycle");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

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
    EXPECT_EQ(runtime.calls("cancelRecordingPackCapture"), 1);

    runtime.detach();
}

TEST(RecordingEngineTest, LiveSnapshotBackendDimensionTransitionSplitsChunk) {
    ScopedTempDir    temp("live_dimension_split");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    runtime.tick();
    runtime.tick();

    runtime.inputs.initialSnapshot = runtime.inputs.rotationSnapshot = liveSnapshot(1);
    runtime.dimension(1);
    runtime.tick();
    runtime.tick();

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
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

TEST(RecordingEngineTest, StartRecordingRejectsMissingPacketCodecAndClientTickCapabilities) {
    ScopedTempDir          temp("recording_capabilities");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    RecordingGame          runtime(temp.child("replays"), CaptureMode::Passive);
    auto&                  engine = *runtime.owner;
    std::string            err;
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

TEST(RecordingEngineTest, PausedRecordingUpdatesBaselineWithoutWritingTimelinePackets) {
    ScopedTempDir    temp("paused_passive_cache");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(10);
    runtime.packet(PacketIds::StartGame, "initial_start_game");
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled);
    auto const beforePause = engine.recordedPacketCount();
    runtime.packet(PacketIds::StartGame, "paused_start_game");
    runtime.packet(PacketIds::UpdateBlock, "paused_update");
    runtime.tick();
    EXPECT_EQ(engine.recordedPacketCount(), beforePause);

    ASSERT_TRUE(engine.resume());
    runtime.packet(PacketIds::UpdateBlock, "resumed_update");
    for (int step = 0; step < 3; ++step) {
        runtime.catchUp(5, 1);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
    ASSERT_GE(reader.meta().chunks.size(), 2u);
    std::vector<ReplayPacketEvent> snapshot;
    ASSERT_TRUE(reader.loadChunkSnapshot(1, snapshot, nullptr, &err)) << err;
    bool sawPausedConfig = false;
    for (auto const& packet : snapshot) {
        if (packet.packetId == PacketIds::StartGame && packet.payload == "paused_start_game") {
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
                EXPECT_NE(packet.payload, "paused_start_game");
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

TEST(RecordingEngineTest, PassiveCacheBackendSeedsAndSavesAcrossWorldExit) {
    ScopedTempDir    temp("passive_cache_save");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    runtime.pose.fov     = 70.f;
    runtime.apply();
    EXPECT_TRUE(runtime.state().packetCaptureEnabled);

    runtime.packet(PacketIds::StartGame, "passive_start_game");
    runtime.packet(PacketIds::FullChunkData, "passive_level_chunk_0");
    runtime.packet(
        PacketIds::SubChunkPacket,
        buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    for (int tick = 0; tick < 3; ++tick) {
        runtime.pose.x += 2.0f;
        runtime.packet(PacketIds::UpdateBlock, "passive_block_" + std::to_string(tick));
        runtime.catchUp(20, 1);
    }

    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.savePendingRecording("Passive Clip", &savedPath, &err)) << err;
    EXPECT_FALSE(engine.hasPendingRecording());
    runtime.session.inWorld = runtime.session.worldReady = false;
    game::fake::emitSessionChanged(runtime.ctx, runtime.session);
    EXPECT_FALSE(engine.capture().hasPassiveCacheData());
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
    EXPECT_EQ(reader.meta().storageVersion, 0);
    EXPECT_GE(reader.totalTicks(), 3);

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err)) << err;

    bool sawStartGame  = false;
    bool sawLevelChunk = false;
    bool sawSubChunk   = false;
    for (auto const& pkt : snapPackets) {
        if (pkt.packetId == PacketIds::StartGame && pkt.payload == "passive_start_game") {
            sawStartGame = true;
        }
        if (pkt.packetId == PacketIds::FullChunkData && pkt.payload == "passive_level_chunk_0") {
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

TEST(RecordingEngineIntegrationTest, FlushesPersistentBlockAndItemUpdatesOnNormalTicks) {
    ScopedTempDir    temp("live_persistent_updates");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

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

    auto& delta                    = runtime.inputs.liveDelta;
    delta.persistentBlockDimension = 0;
    delta.persistentBlockUpdates.push_back(
        {expectedBlock.x, expectedBlock.y, expectedBlock.z, expectedBlock.layer, expectedBlock.blockNbt}
    );
    delta.persistentItemUpdates.push_back(
        {expectedItem.actorUniqueId,
         expectedItem.actorRuntimeId,
         game::PersistentItemSlotKind::MainHand,
         expectedItem.wasNonEmpty,
         expectedItem.itemNbt}
    );
    runtime.tick();
    delta = {};
    runtime.apply();

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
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

TEST(RecordingEngineTest, TickStateFailureAbortsTheRecording) {
    ScopedTempDir    temp("tick_state_failure");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir);
    auto&         engine = *runtime.owner;

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    EXPECT_TRUE(engine.isRecording());

    runtime.inputs.liveDelta.failure = "The local player is not ready while writing replayable player state";
    runtime.inputs.liveDelta.packets.push_back(
        game::SerializedPacketData{PacketIds::UpdateBlock, "must_not_be_written"}
    );
    runtime.tick();

    EXPECT_FALSE(engine.isRecording());
    EXPECT_EQ(runtime.calls("endRecordingSession"), 1);
    EXPECT_EQ(runtime.state().stopKind, game::RecordingStopKind::Aborted);
    EXPECT_EQ(runtime.failure(), "The local player is not ready while writing replayable player state");
    runtime.detach();
}

TEST(RecordingEngineTest, PassiveBackendRotatesChunksAndTracksPoseMovementAndCamera) {
    ScopedTempDir    temp("passive_rotate_pose");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;
    engine.setChunkDurationTicks(10);

    // Idle capture seeds the passive cache used by the first unified snapshot.
    runtime.packet(PacketIds::StartGame, "rotate_start_game");
    runtime.packet(PacketIds::FullChunkData, "rotate_level_chunk_0");

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    for (int step = 0; step < 3; ++step) {
        runtime.pose.x += 4.0f;
        runtime.packet(PacketIds::UpdateBlock, "rotate_block_" + std::to_string(step));
        runtime.catchUp(5, 1);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    runtime.detach();
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
    ASSERT_GE(reader.meta().chunks.size(), 2u);
    ASSERT_GE(reader.totalTicks(), 15);

    std::vector<ReplayPacketEvent> chunk1Packets;
    PlaybackSnapshotContext        chunk1Ctx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(1, chunk1Packets, &chunk1Ctx, &err)) << err;
}

// An empty payload is what a platform reports when the native packet object is gone. It is dropped before it is
// queued, counted, or assigned a chunk-cache index, so the packets around it keep the indices they would have had.
TEST(RecordingEngineTest, SkipsEmptyObservedPacketWithoutShiftingCacheOrCounts) {
    ScopedTempDir    temp("skip_empty_observed");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    RecordingGame runtime(replaysDir, CaptureMode::Passive);
    auto&         engine = *runtime.owner;

    runtime.packet(PacketIds::StartGame, "skip_start_game");

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    std::string const keptChunk  = "kept_level_chunk";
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
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;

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
    RecordingEngine&            engine,
    IZipArchive&                zip,
    std::vector<RecordedChunk>& chunks,
    std::string&                err,
    std::filesystem::path*      savedPath = nullptr
) {
    std::filesystem::path path;
    PlaybackArchiveReader reader;
    if (!engine.stopAndSave(&path, &err) || !reader.open(zip, path, &err)) return false;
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


struct ThumbnailCodec final : ports::IImageCodec {
    ports::IImageCodec* const                  previous = ports::tryImageCodec();
    mutable std::vector<std::filesystem::path> writes;
    ThumbnailCodec() { ports::setImageCodec(this); }
    ~ThumbnailCodec() override { ports::setImageCodec(previous); }
    ThumbnailCodec(ThumbnailCodec const&)            = delete;
    ThumbnailCodec& operator=(ThumbnailCodec const&) = delete;
    bool            encodeRgbaPngToFile(
                   std::filesystem::path const& output,
                   uint32_t                     width,
                   uint32_t                     height,
                   uint8_t const*               rgba,
                   uint32_t                     rowPitch,
                   bool                         keepAlpha
               ) const override {
        EXPECT_EQ(width, 640u);
        EXPECT_EQ(height, 360u);
        EXPECT_NE(rgba, nullptr);
        EXPECT_EQ(rowPitch, width * 4u);
        EXPECT_FALSE(keepAlpha);
        writes.push_back(output);
        std::ofstream file(output, std::ios::binary);
        file << "PNG";
        file.close();
        return file.good();
    }
    bool
    decodePngToRgba(std::span<uint8_t const>, ports::DecodedRgbaImage&, uint32_t, uint32_t, uint32_t) const override {
        return false;
    }
};

void enableThumbnails(RecordingGame& runtime) { game::fake::setFrameCaptureAvailable(runtime.ctx, true); }

enum class ObserverSource { Inbound, LocalView };

void checkObserverDrain(ObserverSource source, bool destroy) {
    std::promise<void> entered, release, unregistered;
    auto               resume = release.get_future();
    auto               inside = entered.get_future();
    auto               closed = unregistered.get_future();
    ThumbnailCodec     codec;
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = runtime.owner;
    enableThumbnails(runtime);
    std::string err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    ASSERT_TRUE(runtime.callbacks.onPacket && runtime.callbacks.onLocalViewFrame);
    for (int i = 1; i < RecordingEngine::THUMBNAIL_CAPTURE_TICKS; ++i) runtime.tick();

    // Eviction runs synchronously inside the nested tick. This holds an engine lease as well as
    // the outer game callback until the test explicitly releases the producer.
    game::fake::setMaxPendingCaptures(runtime.ctx, 1);
    auto ticket = game::render::requestFrameCapture(runtime.ctx, {1, 1}, [&](game::FrameCaptureReceipt receipt) {
        if (receipt.error.code != game::ErrorCode::Evicted) return;
        entered.set_value();
        (void)resume.wait_for(std::chrono::seconds(30));
    });
    ASSERT_TRUE(game::isOk(ticket));
    auto       callbacks = runtime.callbacks;
    auto const tick      = [&] { game::fake::emitClientTick(runtime.ctx, {.guard = runtime.session.guard}); };
    callbacks.onPacket   = [packet = callbacks.onPacket, tick](game::PacketView const& view) {
        packet(view);
        tick();
    };
    callbacks.onLocalViewFrame = [frame = callbacks.onLocalViewFrame, tick](float alpha) {
        frame(alpha);
        tick();
    };
    ASSERT_TRUE(game::isOk(game::client::detachIngress(runtime.ctx)));
    ASSERT_TRUE(game::isOk(game::client::installIngress(runtime.ctx, std::move(callbacks))));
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
    if (source == ObserverSource::Inbound) {
        EXPECT_EQ(runtime.calls("observePacketForEntityUpdates"), 1);
    } else {
        EXPECT_EQ(runtime.calls("readLocalViewRotation"), RecordingEngine::THUMBNAIL_CAPTURE_TICKS + 1);
    }
    auto       teardown = std::async(std::launch::async, [&] {
        EXPECT_TRUE(game::isOk(game::client::detachIngress(runtime.ctx)));
        unregistered.set_value();
        if (destroy) engine.reset();
        else engine->closeIngress();
    });
    bool const removed  = closed.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    auto       drain    = std::async(std::launch::async, [&] { return game::client::quiesceCallbacks(runtime.ctx); });
    bool const blocked  = teardown.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout;
    EXPECT_EQ(drain.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    release.set_value();
    ASSERT_TRUE(callback.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    callback.get();
    ASSERT_TRUE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    EXPECT_TRUE(game::isOk(drain.get()));
    EXPECT_EQ(game::fake::inFlightCallbackCount(runtime.ctx), 0u);
    EXPECT_TRUE(removed);
    EXPECT_TRUE(blocked);
    EXPECT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
}

TEST(RecordingEngineTest, InFlightInboundObserverBlocksDetachAndDestruction) {
    checkObserverDrain(ObserverSource::Inbound, false);
    checkObserverDrain(ObserverSource::Inbound, true);
}

TEST(RecordingEngineTest, InFlightLocalViewObserverBlocksDetachAndDestruction) {
    checkObserverDrain(ObserverSource::LocalView, false);
    checkObserverDrain(ObserverSource::LocalView, true);
}

TEST(RecordingEngineTest, RestartRejectsInFlightViewAndStaleSoundCommit) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    std::string        err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    auto const first = engine.activeSessionIdentity().sessionId;
    ASSERT_TRUE(runtime.callbacks.onMemorySound && runtime.callbacks.onLocalViewFrame);
    game::fake::emitMemorySound(runtime.ctx, soundEvent("first"));

    // Supersede the registration while the game is dispatching the old frame.
    bool restarted             = false;
    auto callbacks             = runtime.callbacks;
    callbacks.onLocalViewFrame = [&, old = runtime.callbacks](float alpha) {
        ASSERT_TRUE(game::isOk(game::client::detachIngress(runtime.ctx)));
        engine.closeIngress();
        ASSERT_TRUE(engine.stopAndSave(nullptr, &err)) << err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        runtime.attach();
        runtime.pose.yaw = 0.f;
        runtime.tick();
        runtime.pose.yaw = 90.f;
        runtime.apply();
        old.onLocalViewFrame(alpha);
        old.onMemorySound(soundEvent("stale"));
        restarted = true;
    };
    ASSERT_TRUE(game::isOk(game::client::detachIngress(runtime.ctx)));
    ASSERT_TRUE(game::isOk(game::client::installIngress(runtime.ctx, std::move(callbacks))));
    runtime.frame(0.5f);
    ASSERT_TRUE(restarted);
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
    ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err)) << err;
    ASSERT_FALSE(chunks.empty());
    for (auto const& chunk : chunks) {
        for (auto const& tick : chunk.ticks) {
            EXPECT_TRUE(tick.memorySounds.empty());
            EXPECT_TRUE(tick.localViewSamples.empty());
        }
    }
}

TEST(RecordingEngineTest, StaleObserversStayClosedAcrossReattachAndDestruction) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = runtime.owner;
    std::string        err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    runtime.tick();
    game::fake::clearTrace(runtime.ctx);
    auto capture = [&] {
        return [callbacks = runtime.callbacks](std::string_view name) {
            callbacks.onPacket(packetView(PacketIds::UpdateBlock, name));
            callbacks.onLocalViewFrame(0.5f);
            callbacks.onMemorySound(soundEvent(name));
            callbacks.onDimensionTransitionPending(1);
        };
    };
    auto const stale = capture();
    runtime.detach();
    stale("detached");
    runtime.attach();
    stale("superseded");
    EXPECT_EQ(runtime.calls("observePacketForEntityUpdates"), 0);
    EXPECT_EQ(runtime.calls("readLocalViewRotation"), 0);
    EXPECT_EQ(runtime.calls("stageTerrainDimensionTransition"), 0);
    auto const fresh = capture();
    fresh("fresh");
    EXPECT_EQ(runtime.calls("observePacketForEntityUpdates"), 1);
    EXPECT_EQ(runtime.calls("readLocalViewRotation"), 1);
    EXPECT_EQ(runtime.calls("stageTerrainDimensionTransition"), 1);
    game::fake::emitDimensionTransitionPending(runtime.ctx, 0);
    runtime.tick();
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(*engine, world.zip.get(), chunks, err)) << err;
    std::vector<std::string> sounds;
    for (auto const& chunk : chunks) {
        for (auto const& tick : chunk.ticks) {
            for (auto const& sound : tick.memorySounds) sounds.emplace_back(sound.soundName);
        }
    }
    EXPECT_EQ(sounds, std::vector<std::string>{"fresh"});
    engine.reset();
    auto const finalViews = runtime.calls("readLocalViewRotation");
    stale("expired");
    fresh("closed");
    EXPECT_EQ(runtime.calls("observePacketForEntityUpdates"), 1);
    EXPECT_EQ(runtime.calls("readLocalViewRotation"), finalViews);
    EXPECT_EQ(runtime.calls("stageTerrainDimensionTransition"), 1);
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
TEST(RecordingEngineTest, UnresolvedIdentityDefersSensitivePacketsAndDropsUnresolvedOnClose) {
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
        auto const local  = ports::packetCodec().encodeRemoveActor(42);
        auto const remote = ports::packetCodec().encodeRemoveActor(99);
        runtime.packet(PacketIds::PlayerSkin, skin(source, "before"));
        runtime.packet(PacketIds::RemoveActor, local);
        runtime.packet(PacketIds::RemoveActor, remote);
        runtime.tick();
        EXPECT_EQ(engine.capture().sensitivePacketStats().deferredCount, 3u);
        if (resolve) {
            emitLocalIdentity(runtime, source);
            runtime.packet(PacketIds::PlayerSkin, skin(source, "after"));
            runtime.tick();
            auto const stats = engine.capture().sensitivePacketStats();
            EXPECT_GE(stats.flushedRemappedCount, 2u);
            EXPECT_GE(stats.flushedRemoteCount, 1u);
        }

        std::vector<RecordedChunk> chunks;
        ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err)) << err;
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
        auto const  remapped = ports::packetCodec().encodeRemoveActor(core::protocol::kRecordedPlayerUniqueId);
        auto const& packets  = chunk.ticks[1].packets;
        auto        count    = [&](uint16_t id, std::string const& payload) {
            return std::count_if(packets.begin(), packets.end(), [&](auto const& p) {
                return p.packetId == id && p.payload == payload;
            });
        };
        EXPECT_EQ(count(PacketIds::PlayerSkin, skin(target, "before")), 1);
        EXPECT_EQ(count(PacketIds::PlayerSkin, skin(target, "after")), 1);
        EXPECT_EQ(count(PacketIds::RemoveActor, remapped), 1);
        EXPECT_EQ(count(PacketIds::RemoveActor, remote), 1);
        EXPECT_EQ(chunk.payloads(PacketIds::PlayerSkin).size(), 2u);
        EXPECT_EQ(chunk.payloads(PacketIds::RemoveActor).size(), 2u);
    }
}

// A1-P1-03
TEST(RecordingEngineTest, MultiTickDimensionTransitionStagingCommitCloseTimeoutAndConsecutive) {
    enum class Case { Commit, Close, Timeout, Consecutive };
    for (auto scenario : {Case::Commit, Case::Close, Case::Timeout, Case::Consecutive}) {
        RecordingTestWorld world;
        auto&              runtime = world.runtime;
        auto&              engine  = *runtime.owner;
        std::string        err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        runtime.tick();
        if (scenario == Case::Timeout) engine.setDimensionTransitionTimeoutTicks(3);
        auto change = [&](int id) {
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
        ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err)) << err;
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
            EXPECT_TRUE(chunks[1].payloads(PacketIds::SubChunkPacket).empty());
        }
    }
}

// A1-P1-04
TEST(RecordingEngineTest, InitialSnapshotNotReadyAndPendingDoNotAbortStartupAndUnknownDimensionFlag) {
    for (bool bounds : {false, true}) {
        RecordingTestWorld world;
        auto&              runtime = world.runtime;
        auto&              dim     = runtime.session;
        dim.guard.dimensionId = dim.dimensionId = 7;
        dim.dimensionName.clear();
        dim.hasDimensionHeightRange = bounds;
        dim.readyToRender           = false;
        dim.loadingScreenVisible    = bounds; // Exercise both startup statuses.
        if (bounds) {
            dim.dimensionMinHeight = -128;
            dim.dimensionMaxHeight = 512;
            dim.dimensionName      = "custom:sky";
        }
        runtime.apply();
        auto&       engine = *runtime.owner;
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
        ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err)) << err;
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
TEST(RecordingEngineTest, RotationBoundarySharesSingleSampledPoseAndResetsTrackersAfterCommit) {
    RecordingTestWorld world;
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    engine.setChunkDurationTicks(3);
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    runtime.tick();
    runtime.tick();
    LivePose const boundary{12.0f, 72.0f, -8.0f, 45.0f, 15.0f, 75.0f, true};
    // Sample the passive snapshot first, then let the live camera move before the engine consumes it.
    runtime.pose = boundary;
    runtime.apply();
    core::recording::RecordingSnapshotBundle sampled;
    ASSERT_TRUE(engine.capture().beginRotationSnapshot(&err)) << err;
    ASSERT_EQ(
        engine.capture().stepRotationSnapshot(sampled, false, &err),
        core::recording::RecordingSnapshotStatus::Ready
    ) << err;
    ASSERT_TRUE(sampled.sampledPose.has_value());
    auto& rotation   = runtime.inputs.rotationSnapshot.emplace();
    rotation.status  = game::WorldSnapshotStatus::Ready;
    auto const& from = sampled.context;
    rotation.context = {
        from.dimensionId,
        from.dimensionMinHeight,
        from.dimensionMaxHeight,
        from.x,
        from.y,
        from.z,
        from.yaw,
        from.pitch,
        from.cameraOffsetX,
        from.cameraOffsetY,
        from.cameraOffsetZ,
        from.fov,
        from.hasView,
        from.viewX,
        from.viewY,
        from.viewZ,
        from.viewYaw,
        from.viewPitch,
        from.dimensionName,
        from.degradedDimensionRange
    };
    rotation.localPlayerPayload = sampled.localPlayerPayload;
    auto const& pose            = *sampled.sampledPose;
    rotation.sampledPose        = LivePose{
        pose.x,
        pose.y,
        pose.z,
        pose.yaw,
        pose.pitch,
        pose.fov,
        pose.valid,
        pose.hasPosition,
        pose.hasRotation,
        pose.hasFov,
        pose.hasGrounded,
        pose.onGround
    };
    runtime.caps.worldSnapshot.available = true;
    game::fake::setCapabilities(runtime.ctx, runtime.caps);
    runtime.pose = {99.f, 101.f, 103.f, -60.f, 30.f, 80.f, true};
    game::fake::failNextRecordingCall(runtime.ctx, "collectLiveEntityDelta", game::ErrorCode::Unavailable);
    game::fake::failNextRecordingCall(runtime.ctx, "captureRecordingCameraSample", game::ErrorCode::Unavailable);
    runtime.tick();
    ASSERT_NE(engine.capture().readLivePose().x, boundary.x);
    runtime.caps.worldSnapshot.available = false;
    game::fake::setCapabilities(runtime.ctx, runtime.caps);
    runtime.pose = boundary;
    game::fake::failNextRecordingCall(runtime.ctx, "captureRecordingCameraSample", game::ErrorCode::Unavailable);
    runtime.tick();
    LivePose const next{15.0f, 74.0f, -9.0f, 70.0f, -10.0f, 78.0f, true};
    runtime.pose = next;
    game::fake::failNextRecordingCall(runtime.ctx, "captureRecordingCameraSample", game::ErrorCode::Unavailable);
    runtime.tick();

    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err)) << err;
    ASSERT_EQ(chunks.size(), 2u);
    ASSERT_EQ(chunks[0].ticks.size(), 3u);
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
    auto const player = ports::packetCodec().parseAddPlayerHeader(local->payload);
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
}

// A1-P2-18
TEST(RecordingEngineTest, MultiTickCatchupFollowsUnifiedRotationStateMachineAndPreservesDuration) {
    enum class Case { Immediate, Pending, Failed };
    for (auto scenario : {Case::Immediate, Case::Pending, Case::Failed}) {
        RecordingTestWorld world(CaptureMode::Live);
        auto&              runtime  = world.runtime;
        auto&              engine   = *runtime.owner;
        auto&              rotation = *runtime.inputs.rotationSnapshot;
        if (scenario == Case::Pending) rotation.status = game::WorldSnapshotStatus::Pending;
        if (scenario == Case::Failed) {
            rotation.status = game::WorldSnapshotStatus::Failed;
            rotation.error  = "catch-up rotation failed";
        }
        engine.setChunkDurationTicks(3);
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        int totalInputTicks = scenario == Case::Immediate ? 7 : 5;
        runtime.catchUp(totalInputTicks, 0);
        if (scenario == Case::Failed) {
            EXPECT_FALSE(engine.isRecording());
            EXPECT_FALSE(engine.hasPendingRecording());
            EXPECT_EQ(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(runtime.failure(), "catch-up rotation failed");
            EXPECT_EQ(runtime.calls("endRecordingSession"), 1);
            EXPECT_EQ(runtime.state().stopKind, game::RecordingStopKind::Aborted);
            continue;
        }
        if (scenario == Case::Pending) {
            EXPECT_EQ(engine.pendingCatchupTicks(), 3);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            runtime.tick();
            ++totalInputTicks;
            EXPECT_GT(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            EXPECT_EQ(runtime.calls("beginRotationWorldSnapshot"), 1);
            EXPECT_EQ((runtime.calls("notifySnapshotCommitted") - 1), 0);
            EXPECT_EQ(runtime.calls("stepRotationWorldSnapshot"), 2);
            rotation.status = game::WorldSnapshotStatus::Ready;
            runtime.tick();
            ++totalInputTicks;
        }
        ASSERT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.pendingCatchupTicks(), 0);
        EXPECT_EQ(engine.recordedTicks(), totalInputTicks);
        EXPECT_GE((runtime.calls("notifySnapshotCommitted") - 1), 1);
        std::filesystem::path path;
        ASSERT_TRUE(engine.stopAndSave(&path, &err)) << err;
        int const             expectedArchiveTicks = totalInputTicks + 1;
        PlaybackArchiveReader reader;
        ASSERT_TRUE(reader.open(world.zip.get(), path, &err)) << err;
        EXPECT_EQ(reader.totalTicks(), expectedArchiveTicks);
        int              sum = 0;
        std::vector<int> durations;
        for (auto const& [name, meta] : reader.meta().chunks) {
            (void)name;
            sum += meta.duration;
            durations.push_back(meta.duration);
        }
        EXPECT_EQ(sum, expectedArchiveTicks);
        if (scenario == Case::Immediate) {
            EXPECT_EQ((runtime.calls("notifySnapshotCommitted") - 1), 2);
            EXPECT_EQ(durations, (std::vector<int>{3, 3, 2}));
        }
    }
}

TEST(RecordingEngineTest, SessionTargetUuidIsConsistentAcrossSnapshotsAndTimelineAndChangesPerSession) {
    ScopedTempDir          temp("recording_session_uuid");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    using Uuid = std::array<uint8_t, 16>;
    Uuid const    source{0x11};
    Uuid const    uuidA{0xaa};
    Uuid const    uuidB{0xbb};
    int           generated = 0;
    RecordingGame runtime(temp.child("replays"), CaptureMode::Passive);
    runtime.session.localIdentityTrusted = true;
    runtime.session.localActorId         = 42;
    runtime.session.localRuntimeId       = 7;
    std::copy(source.begin(), source.end(), runtime.session.localPlayerUuid.emplace().bytes);
    runtime.pose = {1.f, 64.f, 2.f, 90.f, 0.f, 75.f, true};
    runtime.apply();
    auto& engine = *runtime.owner;
    engine.setTargetUuidGenerator([&] { return generated++ == 0 ? uuidA : uuidB; });
    engine.setChunkDurationTicks(10);

    emitLocalIdentity(runtime, source);

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    auto const first = engine.activeSessionIdentity();
    EXPECT_EQ(first.localPlayerTargetUuid, uuidA);
    runtime.tick();
    auto const skin = [](Uuid const& uuid) {
        return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + "skin";
    };
    runtime.packet(PacketIds::PlayerSkin, skin(source));
    for (int tick = 1; tick < 15; ++tick) runtime.tick();
    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
    // Leave the reader at chunk zero for the live timeline check below.
    for (int chunk : {1, 0}) {
        std::vector<ReplayPacketEvent> packets;
        ASSERT_TRUE(reader.loadChunkSnapshot(chunk, packets, nullptr, &err)) << err;
        auto const local = std::find_if(packets.begin(), packets.end(), [](auto const& p) { return p.isLocalPlayer; });
        ASSERT_TRUE(local != packets.end());
        auto const player = ports::packetCodec().parseAddPlayerHeader(local->payload);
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

TEST(RecordingEngineTest, ThumbnailCaptureIsSessionBoundAndClearsOnDiscardAndRestart) {
    ScopedTempDir          temp("recording_session_thumbnail");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    ThumbnailCodec         codec;
    RecordingGame          runtime(temp.child("replays"), CaptureMode::Passive);
    enableThumbnails(runtime);
    auto&                 engine = *runtime.owner;
    std::vector<uint64_t> requestedSessions;
    auto                  advance = [&] {
        auto const before = game::render::pendingCaptureCount(runtime.ctx);
        runtime.tick();
        auto const after = game::render::pendingCaptureCount(runtime.ctx);
        if (after != before) {
            EXPECT_EQ(after, before + 1);
            requestedSessions.push_back(engine.activeSessionIdentity().sessionId);
        }
    };
    constexpr int capture = RecordingEngine::THUMBNAIL_CAPTURE_TICKS;
    constexpr int settled = capture + RecordingEngine::THUMBNAIL_SETTLE_TICKS;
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
    EXPECT_EQ(game::render::pendingCaptureCount(runtime.ctx), 0u);
    EXPECT_FALSE(engine.isThumbnailPending());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < 5; ++tick) advance();
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_TRUE(codec.writes.empty());
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));
    EXPECT_FALSE(zipPort.get().readEntry(savedPath, "icon.png", 4096, nullptr).has_value());

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < settled; ++tick) advance();
    EXPECT_FALSE(engine.isThumbnailPending());
    EXPECT_EQ(requestedSessions, (std::vector<uint64_t>{1, 3}));
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_FALSE(engine.capture().saveCapturedThumbnailPng(1, temp.child("stale.png")));
    EXPECT_EQ(engine.activeSessionIdentity().sessionId, 3u);
    auto const output = runtime.staging() / "icon.png.tmp";
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_EQ(codec.writes, std::vector<std::filesystem::path>{output});
    auto const icon = zipPort.get().readEntry(savedPath, "icon.png", 4096, &err);
    ASSERT_TRUE(icon.has_value()) << err;
    EXPECT_EQ(*icon, "PNG");
}

TEST(RecordingEngineTest, AppliesReplayModeProviderAndThumbnailRequestCallback) {
    testing::ScopedTempDir                       temp("recording_engine_callbacks");
    testing::fakes::FakePlatformHost             host(temp.path());
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);

    bool           inReplayMode = true;
    ThumbnailCodec codec;
    RecordingGame  runtime(temp.child("replays"), CaptureMode::Passive);
    enableThumbnails(runtime);
    auto& engine = *runtime.owner;
    engine.setReplayModeProvider([&] { return inReplayMode; });
    EXPECT_TRUE(engine.isReplayMode());
    std::string err;
    EXPECT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(err.empty());

    inReplayMode = false;
    EXPECT_FALSE(engine.isReplayMode());

    err.clear();
    ASSERT_TRUE(engine.startRecording(&err));
    for (int tick = 0; tick < RecordingEngine::THUMBNAIL_CAPTURE_TICKS; ++tick) {
        runtime.tick();
    }
    EXPECT_EQ(game::render::pendingCaptureCount(runtime.ctx), 1u);
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    engine.discard();
}

TEST(RecordingEngineTest, RecordingEngineDrivesAllSevenNativeRecordingPortsEndToEnd) {
    ThumbnailCodec     codec;
    RecordingTestWorld world(CaptureMode::Live);
    auto&              runtime = world.runtime;
    auto&              engine  = *runtime.owner;
    enableThumbnails(runtime);
    auto& inputs   = runtime.inputs;
    auto  snapshot = [](int32_t id) {
        auto result = liveSnapshot(id);
        result.configurationPackets.clear();
        result.levelChunkPackets.front().payload = "native-snapshot";
        result.subChunkPackets.clear();
        result.localPlayerPayload = "native-player";
        return result;
    };
    LivePose const rotationPose{81.f, 70.f, 3.f, 52.f, 14.f, 76.f, true};
    inputs.initialSnapshot               = snapshot(0);
    inputs.initialSnapshot->status       = game::WorldSnapshotStatus::Pending;
    inputs.rotationSnapshot              = snapshot(0);
    inputs.rotationSnapshot->sampledPose = rotationPose;
    inputs.rotationSnapshot->context.x   = rotationPose.x;
    inputs.itemRegistry                  = game::SerializedPacketData{PacketIds::ItemRegistryPacket, "native-registry"};
    inputs.camera                        = game::RecordingCameraSample{.offsetX = 3.f, .fov = 91.f};
    inputs.liveDelta.entityMoves.push_back({.actorUniqueId = 501, .x = 22.f, .y = 64.f});
    inputs.terrain.disposition = game::TerrainCaptureDisposition::DeferredForReconstruction;
    inputs.terrain.packets.push_back({PacketIds::FullChunkData, "rebuilt-chunk"});
    inputs.terrain.persistentChunks.push_back("persistent-chunk");
    inputs.packEntries.push_back({
        "resource_packs/native.txt",
        {'p', 'a', 'c', 'k'}
    });
    inputs.packCount = 1;
    auto update      = [&](int32_t id, std::string const& marker) {
        auto& delta                    = inputs.persistentUpdates;
        delta.persistentBlockDimension = id;
        delta.persistentBlockUpdates   = {
            {.x = 2, .y = 64, .z = 3, .blockNbt = "block-" + marker}
        };
        delta.persistentItemUpdates = {
            {.actorUniqueId  = 501,
             .actorRuntimeId = 502u,
             .slot           = game::PersistentItemSlotKind::MainHand,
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
    ASSERT_TRUE(cb.onLocalViewFrame && cb.onPacket && cb.onDimensionTransitionPending && cb.onMemorySound);
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && !runtime.state().paused);
    auto const staging = runtime.staging();
    EXPECT_FALSE(staging.empty());
    EXPECT_EQ(runtime.calls("stepInitialWorldSnapshot"), 1);
    EXPECT_EQ(runtime.calls("notifySnapshotCommitted"), 0);
    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && runtime.state().paused);
    ASSERT_TRUE(engine.resume());
    EXPECT_TRUE(runtime.state().packetCaptureEnabled && !runtime.state().paused);
    inputs.initialSnapshot->status = game::WorldSnapshotStatus::Ready;
    runtime.tick();
    ASSERT_EQ(runtime.calls("stepInitialWorldSnapshot"), 2);
    ASSERT_EQ(runtime.calls("notifySnapshotCommitted"), 1);
    auto const config = runtime.state().configPackets;
    EXPECT_TRUE(std::any_of(config.begin(), config.end(), [](auto const& packet) {
        return packet.first == PacketIds::ItemRegistryPacket
            && std::string(packet.second.begin(), packet.second.end()) == "native-registry";
    }));
    runtime.pose.yaw = 75.f;
    runtime.frame(0.5f);
    runtime.pose.yaw = 10.f;
    runtime.packet(PacketIds::PlaySound, "native-event", 0u);
    game::fake::emitMemorySound(runtime.ctx, soundEvent("native.hit"));
    update(0, "live");
    ByteBuffer blob;
    blob.writeVarInt(2);
    blob.writeVarInt(3);
    blob.writeVarInt(0);
    blob.writeUnsignedVarInt(1);
    blob.writeBool(false);
    blob.writeBool(true);
    blob.writeString("blob");
    runtime.packet(PacketIds::FullChunkData, blob.view());
    runtime.tick();
    auto const live = runtime.state();
    ASSERT_TRUE(live.terrainPacket.has_value());
    EXPECT_EQ(live.terrainPacket->packetId, PacketIds::FullChunkData);
    std::vector<std::string> dirty;
    for (auto const& packet : live.dirtyPackets)
        if (packet.packetId == PacketIds::UpdateBlock) dirty.push_back(packet.payload);
    EXPECT_EQ(dirty, std::vector<std::string>{"live"});
    EXPECT_EQ(engine.capture().terrainStats().reconstructedTerrainPackets, 1u);
    EXPECT_FALSE(live.pinnedPose.has_value());
    inputs.camera.reset();
    auto const cameraCalls = runtime.calls("captureRecordingCameraSample");
    auto const entityCalls = runtime.calls("collectLiveEntityDelta");
    runtime.tick();
    ASSERT_EQ(runtime.calls("beginRotationWorldSnapshot"), 1);
    ASSERT_EQ(runtime.calls("stepRotationWorldSnapshot"), 1);
    ASSERT_EQ(runtime.calls("notifySnapshotCommitted"), 2);
    auto const rotated = runtime.state();
    ASSERT_TRUE(rotated.committed && rotated.committed->sampledPose);
    EXPECT_EQ(rotated.committed->sampledPose->x, rotationPose.x);
    ASSERT_TRUE(rotated.pinnedPose.has_value());
    EXPECT_EQ(rotated.pinnedPose->x, rotationPose.x);
    EXPECT_EQ(runtime.calls("collectLiveEntityDelta"), entityCalls + 1);
    EXPECT_EQ(runtime.calls("captureRecordingCameraSample"), cameraCalls + 1);
    runtime.tick();
    game::fake::emitDimensionTransitionPending(runtime.ctx, 1);
    update(1, "staged");
    ASSERT_TRUE(runtime.state().stagedDimension.has_value());
    EXPECT_EQ(runtime.state().stagedDimension, 1);
    EXPECT_EQ(runtime.calls("promoteStagedEntityUpdates"), 0);
    inputs.initialSnapshot = snapshot(1);
    runtime.dimension(1);
    runtime.tick();
    runtime.tick();
    EXPECT_EQ(runtime.calls("promoteStagedEntityUpdates"), 1);
    EXPECT_FALSE(runtime.state().stagedDimension.has_value());
    EXPECT_EQ(runtime.calls("notifySnapshotCommitted"), 3);
    engine.setChunkDurationTicks(RecordingEngine::RECORD_CHUNK_TICKS);
    for (int i = engine.recordedTicks(); i < RecordingEngine::THUMBNAIL_CAPTURE_TICKS; ++i) runtime.tick();
    ASSERT_TRUE(game::fake::completeNextFrameCapture(runtime.ctx));
    EXPECT_EQ(runtime.staging(), staging);
    std::filesystem::path      path;
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err, &path)) << err;
    engine.syncPassiveCapture(false, false);
    runtime.detach();
    EXPECT_FALSE(runtime.state().packetCaptureEnabled);
    EXPECT_FALSE(runtime.state().session.has_value());
    EXPECT_EQ(runtime.calls("takeRecordingPackExport"), 1);
    auto const icon = world.zip.get().readEntry(path, "icon.png", 4096, &err);
    ASSERT_TRUE(icon.has_value()) << err;
    EXPECT_EQ(*icon, "PNG");
    auto const entry = world.zip.get().readEntry(path, "resource_packs/native.txt", 4096, &err);
    ASSERT_TRUE(entry.has_value()) << err;
    EXPECT_EQ(*entry, "pack");
    ASSERT_EQ(chunks.size(), 3u);
    EXPECT_EQ(chunks[1].snapshot.context.x, rotationPose.x);
    ASSERT_EQ(chunks[0].ticks.size(), 3u);
    ASSERT_TRUE(chunks[0].ticks.back().localCamera.has_value());
    EXPECT_EQ(chunks[0].ticks.back().localCamera->offsetX, runtime.pose.x - rotationPose.x);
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
    EXPECT_EQ(tick.persistentChunks, std::vector<std::string>{"persistent-chunk"});
    EXPECT_EQ(
        chunks[0].payloads(PacketIds::FullChunkData),
        (std::vector<std::string>{"native-snapshot", "rebuilt-chunk"})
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
