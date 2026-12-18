#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/core/replay/ReplayEngine.h"
#include "testing/playback_archive_writer.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/ChunkCacheCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/format/ReplayCompatibility.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include "fakes/FakeGame.h"
#include "testing/builders/test_data_builders.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

namespace playback {
namespace {

using core::format::ByteBuffer;
using core::format::PlaybackArchiveReader;
using core::format::PlaybackArchiveWriteOptions;
using core::format::PlaybackArchiveWriter;
using core::format::PlaybackChunkMeta;
using core::format::PlaybackChunkWriter;
using core::format::PlaybackMeta;
using core::format::PlaybackSnapshotContext;
using core::format::ReplayPacketEvent;
using core::format::ReplayTickBatch;
using ports::MinimalAddPlayerSpec;
namespace PacketIds = core::protocol::PacketIds;
using core::recording::RecordingEngine;
using core::recording::ReplayArchiveExporter;
using core::replay::ReplayEngine;
using platform::io::LibzipArchive;
using ports::IZipArchive;
using ports::ReplayPlayerInfo;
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
    buf.writeByte(1u); // Success
    buf.writeByte(1u); // hasSerialized
    buf.writeString(serializedBytes);
    buf.writeByte(0u); // heightMapType
    buf.writeByte(0u); // hasHeightMap
    buf.writeByte(0u); // renderHeightMapType
    buf.writeByte(0u); // hasRenderHeightMap
    buf.writeByte(0u); // hasBlobId
    return std::string(buf.view());
}

[[nodiscard]] std::string buildSubChunkRequestPacket(int32_t dimension, int32_t cx, int32_t cy, int32_t cz) {
    // [dimension i32 LE][count u32 LE][count x (dx,dy,dz) i8][center x,y,z i32 LE]
    ByteBuffer buf;
    buf.writeUnsignedInt(static_cast<uint32_t>(dimension));
    buf.writeUnsignedInt(1u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeByte(0u);
    buf.writeUnsignedInt(static_cast<uint32_t>(cx));
    buf.writeUnsignedInt(static_cast<uint32_t>(cy));
    buf.writeUnsignedInt(static_cast<uint32_t>(cz));
    return std::string(buf.view());
}

void writeFileBytes(std::filesystem::path const& path, std::string_view bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.flush();
}

[[nodiscard]] PlaybackSnapshotContext makeInitialSnapshotContext() {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId        = 0;
    ctx.dimensionMinHeight = -64;
    ctx.dimensionMaxHeight = 320;
    ctx.x                  = 10.0f;
    ctx.y                  = 70.0f;
    ctx.z                  = -20.0f;
    ctx.yaw                = 45.0f;
    ctx.pitch              = 10.0f;
    ctx.cameraOffsetY      = 1.5f;
    ctx.fov                = 75.0f;
    ctx.hasView            = true;
    ctx.viewX              = 10.0f;
    ctx.viewY              = 70.0f;
    ctx.viewZ              = -20.0f;
    ctx.viewYaw            = 45.0f;
    ctx.viewPitch          = 10.0f;
    ctx.dimensionName      = "overworld";
    return ctx;
}

void writeSampleArchiveWithWriter(
    LibzipArchive&               zip,
    std::filesystem::path const& archivePath,
    std::vector<uint8_t> const&  fakePng,
    bool                         verifyCacheCounts
) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "Integration Archive",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 5,
        },
        makeInitialSnapshotContext()
    );
    ASSERT_TRUE(writer.isActive());

    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v1");
    writer.recordPacket(PacketIds::ItemRegistryPacket, "item_registry_v2");
    writer.recordPacket(PacketIds::UpdateSoftEnum, "soft_enum_old");
    writer.recordPacket(PacketIds::AvailableCommands, "available_commands_new");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_1");
    writer.recordPacket(PacketIds::CraftingData, "crafting_seq_2");

    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_alpha");
    writer.recordPacket(PacketIds::FullChunkData, "level_chunk_beta");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_one");
    writer.recordPacket(PacketIds::SubChunkPacket, "sub_chunk_two");
    if (verifyCacheCounts) {
        EXPECT_EQ(writer.levelChunkCacheCount(), 2u);
        EXPECT_EQ(writer.subChunkCacheCount(), 2u);
    }

    writer.recordCreateLocalPlayer("local_player_payload");
    writer.setThumbnailPng(fakePng);

    for (int tick = 0; tick < 12; ++tick) {
        writer.recordPacket(PacketIds::UpdateBlock, "block_tick_" + std::to_string(tick));
        writer.updatePlayerPose(
            10.0f + static_cast<float>(tick),
            70.0f,
            -20.0f,
            45.0f + static_cast<float>(tick),
            10.0f,
            75.0f + static_cast<float>(tick) * 0.5f,
            0.0f,
            1.5f,
            0.0f
        );
        writer.recordTick();
    }

    std::string err;
    ASSERT_TRUE(writer.finishAndSave(zip, archivePath, &err)) << err;
    EXPECT_FALSE(writer.isActive());
}

void recordSampleSessionArchive(std::filesystem::path const& replaysDir, std::filesystem::path& outSavedPath) {
    game::fake::ScopedFakeContext context;
    auto&                         ctx = context.get();
    game::fake::setGameVersion(ctx, "1.26.60");
    // Keep world snapshots disabled so the baseline comes from the passive packet cache.
    game::CapabilitySnapshot caps{};
    caps.packetCapture.available = caps.packetCodec.available = caps.clientTick.available = true;
    caps.observerPose.available                                                           = true;
    game::fake::setCapabilities(ctx, caps);
    ASSERT_TRUE(game::isOk(game::client::probeStartup(ctx)));
    game::SessionState session;
    session.guard   = game::fake::advanceWorldGuard(ctx, 0);
    session.inWorld = session.worldReady = session.networkReady = true;
    session.playerAvailable = session.clientAvailable = session.readyToRender = true;
    session.localIdentityTrusted = session.hasDimensionHeightRange = true;
    session.localActorId                                           = -1001;
    session.localRuntimeId                                         = 1001;
    session.localPlayerUuid                                        = game::UuidBytes{
                                               {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x47, 0x08, 0x89, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10}
    };
    session.worldName = "ArchiveWorld";
    game::fake::setSessionState(ctx, session);
    game::CameraPose pose{
        {12.5f, 70.0f, -8.25f},
        45.0f,
        -10.0f,
        0.0f,
        70.0f,
        true
    };
    game::fake::setLiveCameraPose(ctx, pose);
    game::fake::RecordingInputs inputs;
    inputs.protocolVersion = 944;
    game::fake::setRecordingInputs(ctx, inputs);
    RecordingEngine recorder(ctx, replaysDir);
    recorder.openIngress();
    ASSERT_TRUE(game::isOk(game::client::installIngress(ctx, recorder.makeIngressCallbacks())));
    recorder.syncPassiveCapture(session.inWorld, false);
    EXPECT_TRUE(game::fake::recordingState(ctx).packetCaptureEnabled);
    auto const emit = [&ctx](uint16_t id, std::string_view bytes) {
        game::fake::emitPacket(
            ctx,
            {.packetId = id, .data = reinterpret_cast<uint8_t const*>(bytes.data()), .size = bytes.size()}
        );
    };

    // Passive baseline capture before recording begins.
    emit(PacketIds::StartGame, "sg_payload");
    emit(PacketIds::FullChunkData, "chunk_0_payload");
    emit(
        PacketIds::SubChunkPacket,
        buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );

    std::string err;
    ASSERT_TRUE(recorder.startRecording(&err)) << err;

    // Emit a remote player AddPlayer so entity roster contains both Recorder and Alice.
    MinimalAddPlayerSpec aliceSpec{};
    aliceSpec.uuid = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x46, 0x17, 0x88, 0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f};
    aliceSpec.name = "Alice";
    aliceSpec.runtimeId = 7777ULL;
    aliceSpec.uniqueId  = -7777;
    aliceSpec.x         = 18.0f;
    aliceSpec.y         = 64.0f;
    aliceSpec.z         = -4.0f;
    emit(PacketIds::AddPlayer, ports::packetCodec().encodeMinimalAddPlayer(aliceSpec));
    emit(PacketIds::SetTime, "set_time_active");
    emit(PacketIds::UpdateBlock, "block_update_tick_0");

    for (uint64_t tick = 1; tick <= 40; ++tick) {
        if (tick == 21) {
            pose.position.x = 16.0f;
            game::fake::setLiveCameraPose(ctx, pose);
        }
        game::fake::emitClientTick(ctx, {.tickIndex = tick, .guard = session.guard});
    }

    ASSERT_TRUE(recorder.stopAndSave(&outSavedPath, &err)) << err;
    ASSERT_TRUE(game::isOk(game::client::detachIngress(ctx)));
    ASSERT_TRUE(game::isOk(game::client::quiesceCallbacks(ctx)));
    recorder.closeIngress();
    ASSERT_TRUE(std::filesystem::is_regular_file(outSavedPath));
}

TEST(ArchiveRoundtripTest, WriterAndReaderRoundtripChunksMetadataAndCaches) {
    ScopedTempDir               temp("archive_writer_reader");
    LibzipArchive               zip;
    std::filesystem::path const archivePath = temp.child("writer_roundtrip.playback");
    std::vector<uint8_t> const  fakePng{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x01};

    writeSampleArchiveWithWriter(zip, archivePath, fakePng, true);

    // Simulate mod-data companion entry inside the ZIP alongside replay chunks.
    std::string err;
    ASSERT_TRUE(zip.replaceEntry(archivePath, "mods/custom_mod_data.json", "{\"mod\":\"camera_sync\"}", err)) << err;
    auto const modEntry = zip.readEntry(archivePath, "mods/custom_mod_data.json", 4096, &err);
    ASSERT_TRUE(modEntry.has_value()) << err;
    EXPECT_EQ(*modEntry, "{\"mod\":\"camera_sync\"}");

    auto const thumbEntry = zip.readEntry(archivePath, "icon.png", 4096, &err);
    ASSERT_TRUE(thumbEntry.has_value()) << err;
    EXPECT_EQ(std::vector<uint8_t>(thumbEntry->begin(), thumbEntry->end()), fakePng);

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zip, archivePath, &err)) << err;
    EXPECT_EQ(reader.meta().name, "Integration Archive");
    EXPECT_EQ(reader.meta().gameVersion, "1.26.60");
    EXPECT_EQ(reader.meta().protocolVersion, 944);
    EXPECT_EQ(reader.totalTicks(), 12);
    ASSERT_EQ(reader.meta().chunks.size(), 3u);

    std::vector<ReplayPacketEvent> snapPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapPackets, &snapCtx, &err)) << err;
    EXPECT_EQ(snapCtx.dimensionName, "overworld");

    bool                     sawItemRegV2   = false;
    bool                     sawItemRegV1   = false;
    bool                     sawSoftEnum    = false;
    bool                     sawLocalPlayer = false;
    std::vector<std::string> levelChunks;
    std::vector<std::string> subChunks;
    for (auto const& pkt : snapPackets) {
        if (pkt.isLocalPlayer && pkt.payload == "local_player_payload") sawLocalPlayer = true;
        if (pkt.packetId == PacketIds::ItemRegistryPacket && pkt.payload == "item_registry_v2") sawItemRegV2 = true;
        if (pkt.packetId == PacketIds::ItemRegistryPacket && pkt.payload == "item_registry_v1") sawItemRegV1 = true;
        if (pkt.packetId == PacketIds::UpdateSoftEnum) sawSoftEnum = true;
        if (pkt.packetId == PacketIds::FullChunkData) levelChunks.push_back(pkt.payload);
        if (pkt.packetId == PacketIds::SubChunkPacket) subChunks.push_back(pkt.payload);
    }
    EXPECT_TRUE(sawLocalPlayer);
    EXPECT_TRUE(sawItemRegV2);
    EXPECT_FALSE(sawItemRegV1);
    EXPECT_FALSE(sawSoftEnum);
    EXPECT_EQ(levelChunks, (std::vector<std::string>{"level_chunk_alpha", "level_chunk_beta"}));
    EXPECT_EQ(subChunks, (std::vector<std::string>{"sub_chunk_one", "sub_chunk_two"}));

    for (int expectedTick = 0; expectedTick < 12; ++expectedTick) {
        SCOPED_TRACE(expectedTick);
        ReplayTickBatch batch;
        bool            reachedEnd = false;
        ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
        ASSERT_FALSE(reachedEnd);
        EXPECT_EQ(batch.tickIndex, expectedTick);
        ASSERT_FALSE(batch.packets.empty());
        EXPECT_EQ(batch.packets[0].payload, "block_tick_" + std::to_string(expectedTick));
    }
}

TEST(ArchiveRoundtripTest, ReaderSeeksForwardAndBackwardAcrossChunks) {
    ScopedTempDir               temp("archive_reader_seek");
    LibzipArchive               zip;
    std::filesystem::path const archivePath = temp.child("seek_roundtrip.playback");
    std::vector<uint8_t> const  fakePng{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x01};

    writeSampleArchiveWithWriter(zip, archivePath, fakePng, false);

    std::string           err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zip, archivePath, &err)) << err;

    std::vector<ReplayPacketEvent> seekPackets;
    PlaybackSnapshotContext        snapCtx{};
    ASSERT_TRUE(reader.seekToTick(7, seekPackets, &snapCtx, &err)) << err;
    EXPECT_EQ(reader.currentTick(), 7);
    ReplayTickBatch tick7;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(tick7, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tick7.tickIndex, 7);

    ASSERT_TRUE(reader.seekToTick(2, seekPackets, &snapCtx, &err)) << err;
    EXPECT_EQ(reader.currentTick(), 2);
    ReplayTickBatch tick2;
    ASSERT_TRUE(reader.readNextTick(tick2, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    EXPECT_EQ(tick2.tickIndex, 2);
}

TEST(ArchiveRoundtripTest, ExporterPackagesStagedDirectoryIntoMcprArchive) {
    ScopedTempDir          temp("archive_exporter_mcpr");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const stagedDir = temp.child("staging/recording_01");
    std::filesystem::path const mcprPath  = temp.child("exports/exported_replay.mcpr");

    PlaybackChunkWriter chunkWriter;
    chunkWriter.writeHeader();
    chunkWriter.startSnapshot();
    PlaybackSnapshotContext ctx{};
    ctx.x             = 5.0f;
    ctx.y             = 68.0f;
    ctx.z             = -12.0f;
    ctx.dimensionName = "overworld";
    chunkWriter.writeSnapshotContext(ctx);
    chunkWriter.endSnapshot();
    chunkWriter.writeGamePacket(PacketIds::UpdateBlock, "exported_block_0");
    chunkWriter.writeNextTick();
    std::string const chunkBytes = chunkWriter.popBuffer();

    PlaybackMeta meta;
    meta.schemaVersion   = PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "11111111-2222-4333-8444-555555555555";
    meta.name            = "Initial Staging Name";
    meta.worldName       = "ExportedWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert_or_assign("chunk_0.bin", PlaybackChunkMeta{1, false});

    writeFileBytes(stagedDir / "metadata.json", meta.toJson());
    writeFileBytes(stagedDir / "chunk_0.bin", chunkBytes);
    writeFileBytes(stagedDir / "icon.png", "PNG_STUB");

    auto const readBackMeta = ReplayArchiveExporter::tryReadMeta(stagedDir / "metadata.json");
    ASSERT_TRUE(readBackMeta.has_value());
    EXPECT_EQ(readBackMeta->worldName, "ExportedWorld");

    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(stagedDir, mcprPath, "Exported MCPR Replay"));
    EXPECT_TRUE(std::filesystem::is_regular_file(mcprPath));
    EXPECT_FALSE(std::filesystem::exists(stagedDir));

    std::string           err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), mcprPath, &err)) << err;
    EXPECT_EQ(reader.meta().name, "Exported MCPR Replay");
    EXPECT_EQ(reader.meta().worldName, "ExportedWorld");
    EXPECT_EQ(reader.totalTicks(), 1);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    ASSERT_FALSE(reachedEnd);
    ASSERT_EQ(batch.packets.size(), 1u);
    EXPECT_EQ(batch.packets[0].packetId, PacketIds::UpdateBlock);
    EXPECT_EQ(batch.packets[0].payload, "exported_block_0");
}

void checkStaleBackupExport(bool extraCache) {
    ScopedTempDir          temp("archive_stale_backup");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             staging = temp.child("staging");
    auto const             output  = temp.child("exports/existing.mcpr");
    auto const             extra   = staging / (extraCache ? "level_chunk_caches/0.bin" : "chunk_1.bin");

    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeInitialSnapshotContext());
    writer.endSnapshot();
    writer.writeNextTick();
    auto const   chunk = writer.popBuffer();
    PlaybackMeta meta;
    meta.totalTicks = 1;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    auto const backup = meta.toJson();
    writeFileBytes(staging / "metadata.json.old", backup);
    writeFileBytes(staging / "metadata.json", "{broken");
    writeFileBytes(staging / "chunk_0.bin", chunk);
    std::string newer;
    if (extraCache) {
        ASSERT_TRUE(core::format::encodeChunkCache({"newer-cache"}, newer));
    } else {
        newer = chunk;
    }
    writeFileBytes(extra, newer);
    writeFileBytes(output, "previous export");
    ASSERT_TRUE(ReplayArchiveExporter::tryReadMeta(staging / "metadata.json.old").has_value());

    EXPECT_FALSE(ReplayArchiveExporter::exportReplay(staging, output, "Recovered"));
    auto readBytes = [](std::filesystem::path const& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    };
    EXPECT_EQ(readBytes(output), "previous export");
    EXPECT_EQ(readBytes(extra), newer);
    EXPECT_EQ(readBytes(staging / "chunk_0.bin"), chunk);
    EXPECT_EQ(readBytes(staging / "metadata.json.old"), backup);
    EXPECT_EQ(readBytes(staging / "metadata.json"), "{broken");

    // The same backup is sufficient once the unreferenced data is gone.
    ASSERT_TRUE(std::filesystem::remove(extra));
    EXPECT_TRUE(ReplayArchiveExporter::exportReplay(staging, temp.child("recovered.mcpr"), "Recovered"));
}

TEST(ArchiveRoundtripTest, StaleBackupPreservesNewerChunkAndExistingDestination) { checkStaleBackupExport(false); }

TEST(ArchiveRoundtripTest, StaleBackupPreservesUnreferencedCacheAndExistingDestination) {
    checkStaleBackupExport(true);
}

TEST(ArchiveRoundtripTest, RecordingEngineCapturesBaselineAndActivePacketsToArchive) {
    ScopedTempDir    temp("engine_capture");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path savedPath;
    recordSampleSessionArchive(replaysDir, savedPath);

    std::string           err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), savedPath, &err)) << err;
    EXPECT_GT(reader.totalTicks(), 0);
}

TEST(ArchiveRoundtripTest, ReplayEnginePlaysBackRecordedEntitiesAndChunks) {
    ScopedTempDir    temp("engine_to_session");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path savedPath;
    recordSampleSessionArchive(replaysDir, savedPath);

    namespace fake = game::fake;
    fake::ScopedFakeContext ctx;
    fake::setGameVersion(ctx, "1.26.60");
    fake::RecordingInputs inputs;
    inputs.protocolVersion = 944;
    fake::setRecordingInputs(ctx, inputs);
    fake::setAllCapabilitiesAvailable(ctx, true);
    auto caps                     = game::client::capabilitySnapshot(ctx);
    caps.chunkInjection.available = false;
    fake::setCapabilities(ctx, caps);
    game::StoragePaths paths;
    paths.worldsRoot = temp.child("worlds").string();
    fake::setStoragePaths(ctx, paths);
    auto state            = game::client::sessionState(ctx);
    state.guard           = fake::advanceWorldGuard(ctx, 0);
    state.clientAvailable = state.inWorld = true;
    fake::setSessionState(ctx, state);
    ReplayEngine session(*ctx);
    ASSERT_TRUE(session.start(savedPath));
    EXPECT_TRUE(session.isActive());
    EXPECT_TRUE(session.isReplayWorldTransitioning());
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(ctx), "leaveReplayWorld"), 1);
    state.inWorld   = false;
    state.leaveDone = true;
    fake::setSessionState(ctx, state);
    session.driver().tickWorldLifecycle(0.25f);
    session.driver().tickWorldLifecycle(0.25f);
    auto const launch = fake::replayState(ctx).launchRequest;
    ASSERT_TRUE(launch);
    ++state.guard.sessionId;
    state.leaveDone = false;
    state.inWorld = state.worldReady = state.networkReady = state.playerAvailable = state.readyToRender = true;
    state.levelId   = launch->levelId;
    state.worldName = launch->worldName;
    fake::setSessionState(ctx, state);
    fake::setLaunchWorldStatus(ctx, {game::world::LaunchWorldOutcome::Ready, {}, state.levelId});
    session.driver().tickWorldLifecycle(0.25f);
    session.driver().tickWorldLifecycle(0.25f);
    session.onClientUpdate({});
    session.onClientTick({});
    session.onClientUpdate({});
    ASSERT_TRUE(session.hasJoinedReplayWorld());
    auto const isolation = fake::replayState(ctx).isolation;
    EXPECT_TRUE(isolation.active);
    EXPECT_TRUE(isolation.joined);
    EXPECT_TRUE(isolation.suppressServerSubTick);

    auto const& stream = session.driver().streamer();
    ASSERT_EQ(stream.indexedSubChunkCount(), 1u);
    ASSERT_TRUE(stream.isSettled());
    auto const request  = buildSubChunkRequestPacket(0, 0, 4, 0);
    auto const failures = stream.injectedFailCount();
    fake::failNextReplayCall(ctx, "sendPacketToClient");
    fake::pushSubChunkRequest(ctx, request);
    session.onClientUpdate({});
    EXPECT_EQ(stream.injectedFailCount(), failures + 1);
    EXPECT_EQ(stream.pendingSubChunkCount(), 0u);
    EXPECT_EQ(
        std::ranges::count(fake::traceSentPackets(ctx), PacketIds::SubChunkPacket, &fake::SentPacket::packetId),
        0
    );
    fake::pushSubChunkRequest(ctx, request);
    session.onClientUpdate({});
    EXPECT_EQ(
        std::ranges::count(fake::traceSentPackets(ctx), PacketIds::SubChunkPacket, &fake::SentPacket::packetId),
        1
    );
    fake::pushSubChunkRequest(ctx, request);
    session.onClientUpdate({});
    auto const packets = fake::traceSentPackets(ctx);
    ASSERT_EQ(std::ranges::count(packets, PacketIds::SubChunkPacket, &fake::SentPacket::packetId), 1);
    auto const response = std::ranges::find(packets, PacketIds::SubChunkPacket, &fake::SentPacket::packetId);
    std::vector<ports::SubChunkEntryData> entries;
    ASSERT_TRUE(ports::packetCodec().parseSubChunkPacketEntries(response->payload, entries));
    ASSERT_EQ(entries.size(), 1u);
    EXPECT_EQ(entries.front().coord, (ports::SubChunkCoord{0, 0, 4, 0}));
    EXPECT_EQ(entries.front().serializedSubChunk, std::string("\x09\x00\x01\x02", 4));
    ASSERT_TRUE(session.setPaused(false));
    for (int i = 0; i < 5; ++i) {
        session.onClientTick({});
        session.onClientUpdate({});
    }

    auto const players = session.replayPlayers();
    EXPECT_TRUE(std::any_of(players.begin(), players.end(), [](ReplayPlayerInfo const& p) { return p.recorder; }));
    EXPECT_TRUE(std::any_of(players.begin(), players.end(), [](ReplayPlayerInfo const& p) {
        return p.name == "Alice";
    }));
    auto const entities = session.replayEntities();
    EXPECT_GE(entities.size(), 2u);

    auto const sent = fake::traceSentPackets(ctx);
    EXPECT_GT(std::ranges::count(sent, PacketIds::FullChunkData, &fake::SentPacket::packetId), 0);
    EXPECT_GT(std::ranges::count(sent, PacketIds::SetTime, &fake::SentPacket::packetId), 0);
    EXPECT_TRUE(fake::replayState(ctx).view.observer);
    session.requestSeek(15);
    ASSERT_TRUE(session.isSeekPending());
    for (int i = 0; i < 32 && session.isSeekPending(); ++i) {
        session.onClientTick({});
        session.onClientUpdate({});
    }
    EXPECT_FALSE(session.isSeekPending());
    EXPECT_EQ(session.getAppliedReplayTick(), 15);
    session.requestStop();
    state.inWorld = state.playerAvailable = state.worldReady = state.networkReady = false;
    state.leaveDone                                                               = true;
    fake::setSessionState(ctx, state);
    for (int i = 0; i < 6; ++i) session.driver().tickWorldLifecycle(0.25f);
    session.onClientUpdate({});
    EXPECT_FALSE(session.hasJoinedReplayWorld());
    EXPECT_FALSE(session.isActive());
    EXPECT_EQ(fake::replayState(ctx).deletedLevels, (std::vector<std::string>{launch->levelId}));
}

TEST(ArchiveRoundtripTest, AsyncWriterExportAndReaderRoundtripMixedPacketsAndProtocol) {
    ScopedTempDir               temp("async_export_roundtrip");
    ScopedLibzipPort            zipPort;
    std::filesystem::path const stagingDir = temp.child("staging");
    std::filesystem::path const archive    = temp.child("async_mixed.playback");

    core::format::AsyncArchiveWriter writer(stagingDir);
    ASSERT_TRUE(writer.isRunning());
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) {
        chunkWriter.startSnapshot();
        chunkWriter.endSnapshot();
    }));

    std::string const configPayloadA = "cfg_start_game_v2225";
    std::string const configPayloadB = "cfg_biome_list_v2225";
    std::string const fullChunkA     = "full_chunk_payload_alpha";
    std::string const fullChunkB     = "full_chunk_payload_beta";
    std::string const subChunkA      = "sub_chunk_payload_alpha";
    std::string const subChunkB      = "sub_chunk_payload_beta";
    std::string const gamePayloadA   = "game_set_time_2225";
    std::string const gamePayloadB   = "game_update_block_2225";

    ASSERT_TRUE(writer.writeConfigurationPackets({
        core::format::SerializedPacket{PacketIds::StartGame,           configPayloadA},
        core::format::SerializedPacket{PacketIds::BiomeDefinitionList, configPayloadB},
    }));
    ASSERT_TRUE(writer.writeGamePackets({
        core::format::SerializedPacket{PacketIds::FullChunkData,  fullChunkA  },
        core::format::SerializedPacket{PacketIds::SubChunkPacket, subChunkA   },
        core::format::SerializedPacket{PacketIds::SetTime,        gamePayloadA},
        core::format::SerializedPacket{PacketIds::FullChunkData,  fullChunkB  },
        core::format::SerializedPacket{PacketIds::SubChunkPacket, subChunkB   },
        core::format::SerializedPacket{PacketIds::UpdateBlock,    gamePayloadB},
    }));
    ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunkWriter) { chunkWriter.writeNextTick(); }));

    PlaybackMeta meta;
    meta.schemaVersion   = PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "cross-format-async-uuid";
    meta.name            = "Cross Format Async";
    meta.worldName       = "UnifiedWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 2225;
    meta.storageVersion  = 1;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    ASSERT_TRUE(writer.writeReplayChunk("chunk_0.bin", meta.toJson()));

    std::filesystem::path const finishedDir = writer.finish();
    ASSERT_EQ(finishedDir, stagingDir);
    ASSERT_FALSE(writer.hasError()) << writer.error().value_or("");

    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(stagingDir, archive, "Cross Format Async"));

    std::string           err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), archive, &err)) << err;
    EXPECT_EQ(
        core::format::classifyReplayCompatibility(
            reader.meta().schemaVersion,
            PlaybackMeta::SchemaVersion,
            reader.meta().protocolVersion,
            2225
        ),
        core::format::ReplayCompatibilityMode::SameProtocol
    );
    EXPECT_EQ(reader.meta().protocolVersion, 2225);
    EXPECT_EQ(reader.meta().storageVersion, 1);
    EXPECT_EQ(reader.totalTicks(), 1);

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(batch.packets.size(), 8u);

    EXPECT_EQ(batch.packets[0].packetId, PacketIds::StartGame);
    EXPECT_EQ(batch.packets[0].payload, configPayloadA);
    EXPECT_EQ(batch.packets[1].packetId, PacketIds::BiomeDefinitionList);
    EXPECT_EQ(batch.packets[1].payload, configPayloadB);
    EXPECT_EQ(batch.packets[2].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch.packets[2].payload, fullChunkA);
    EXPECT_EQ(batch.packets[3].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(batch.packets[3].payload, subChunkA);
    EXPECT_EQ(batch.packets[4].packetId, PacketIds::SetTime);
    EXPECT_EQ(batch.packets[4].payload, gamePayloadA);
    EXPECT_EQ(batch.packets[5].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch.packets[5].payload, fullChunkB);
    EXPECT_EQ(batch.packets[6].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(batch.packets[6].payload, subChunkB);
    EXPECT_EQ(batch.packets[7].packetId, PacketIds::UpdateBlock);
    EXPECT_EQ(batch.packets[7].payload, gamePayloadB);
}

[[nodiscard]] ports::ZipWriteEntry archiveEntry(std::string const& name, std::string_view bytes) {
    return {name, std::vector<uint8_t>(bytes.begin(), bytes.end())};
}

void stageLegacyTick(std::filesystem::path const& staging, bool splitCaches) {
    auto meta           = testing::builders::makeSampleMeta();
    meta.totalTicks     = 1;
    meta.storageVersion = 0;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeInitialSnapshotContext());
    if (splitCaches) {
        writer.writeLevelChunkCached(0);
        writer.writeSubChunkCached(0);
    }
    writer.endSnapshot();
    writer.writeNextTick();
    writeFileBytes(staging / "metadata.json", meta.toJson());
    writeFileBytes(staging / "chunk_0.bin", writer.popBuffer());
}

TEST(ArchiveRoundtripTest, ExporterRejectsUnindexedPackAndPreservesStaging) {
    ScopedTempDir          temp("unindexed_pack");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             staging = temp.child("staging");
    auto const             output  = temp.child("export.mcpr");
    auto const             pack    = staging / "resource_packs/abcdef012345.zip";
    stageLegacyTick(staging, false);
    std::filesystem::create_directories(pack.parent_path());
    std::vector<ports::ZipWriteEntry> const entries{archiveEntry("manifest.json", "{}")};
    std::string                             err;
    ASSERT_TRUE(zipPort.get().writeArchive(pack, entries, err)) << err;
    EXPECT_FALSE(ReplayArchiveExporter::exportReplay(staging, output, "Unindexed"));
    EXPECT_FALSE(std::filesystem::exists(output));
    EXPECT_TRUE(zipPort.get().hasEntry(pack, "manifest.json"));
    ASSERT_TRUE(std::filesystem::remove(pack));
    EXPECT_TRUE(ReplayArchiveExporter::exportReplay(staging, output, "Recovered"));
}

TEST(ArchiveRoundtripTest, ExporterPreservesDistinctLegacySplitCachesAtIndexZero) {
    ScopedTempDir          temp("export_split_cache");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto const             staging = temp.child("staging");
    auto const             output  = temp.child("split.mcpr");
    stageLegacyTick(staging, true);
    std::string level, sub;
    ASSERT_TRUE(core::format::encodeChunkCache({"level_zero"}, level));
    ASSERT_TRUE(core::format::encodeChunkCache({"sub_zero"}, sub));
    writeFileBytes(staging / "level_chunk_caches/0.bin", level);
    writeFileBytes(staging / "sub_chunk_caches/0.bin", sub);
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(staging, output, "Split"));
    auto& zip = zipPort.get();
    EXPECT_TRUE(zip.hasEntry(output, "level_chunk_caches/0.bin"));
    EXPECT_TRUE(zip.hasEntry(output, "sub_chunk_caches/0.bin"));
    PlaybackArchiveReader          reader;
    std::string                    err;
    std::vector<ReplayPacketEvent> packets;
    PlaybackSnapshotContext        context{};
    ASSERT_TRUE(reader.open(zip, output, &err)) << err;
    ASSERT_TRUE(reader.loadChunkSnapshot(0, packets, &context, &err)) << err;
    ASSERT_EQ(packets.size(), 2u);
    EXPECT_EQ(packets[0].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(packets[0].payload, "level_zero");
    EXPECT_EQ(packets[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(packets[1].payload, "sub_zero");
}

TEST(ArchiveRoundtripTest, ReaderFallsBackToLegacyCacheAndExporterNormalizesIt) {
    ScopedTempDir          temp("legacy_single_cache");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    auto&                  zip  = zipPort.get();
    auto                   meta = testing::builders::makeSampleMeta();
    meta.totalTicks             = 1;
    meta.storageVersion         = 0;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeInitialSnapshotContext());
    writer.endSnapshot();
    writer.writeLevelChunkCached(0);
    writer.writeNextTick();
    auto const  chunk = writer.popBuffer();
    std::string cache;
    ASSERT_TRUE(core::format::encodeChunkCache({"legacy_payload"}, cache));
    auto const                              legacy = temp.child("legacy.mcpr");
    std::vector<ports::ZipWriteEntry> const entries{
        archiveEntry("metadata.json", meta.toJson()),
        archiveEntry("chunk_0.bin", chunk),
        archiveEntry("level_chunk_cache", cache),
    };
    std::string err;
    ASSERT_TRUE(zip.writeArchive(legacy, entries, err)) << err;
    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zip, legacy, &err)) << err;
    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    ASSERT_FALSE(reachedEnd);
    ASSERT_EQ(batch.packets.size(), 1u);
    EXPECT_EQ(batch.packets.front().packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch.packets.front().payload, "legacy_payload");

    auto const staging = temp.child("staging");
    auto const output  = temp.child("normalized.mcpr");
    writeFileBytes(staging / "metadata.json", meta.toJson());
    writeFileBytes(staging / "chunk_0.bin", chunk);
    writeFileBytes(staging / "level_chunk_cache", cache);
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(staging, output, "Normalized"));
    EXPECT_FALSE(zip.hasEntry(output, "level_chunk_cache"));
    auto const shard = zip.readEntry(output, "level_chunk_caches/0.bin", cache.size(), &err);
    ASSERT_TRUE(shard.has_value()) << err;
    EXPECT_EQ(*shard, cache);
}

TEST(ArchiveRoundtripTest, RejectsTickAdvanceInZeroDurationChunkAtMaxTick) {
    ScopedTempDir    temp("archive_tick_overflow");
    ScopedLibzipPort zipPort;
    constexpr int    maxTick = (std::numeric_limits<int>::max)();
    auto             meta    = testing::builders::makeSampleMeta();
    meta.totalTicks          = maxTick;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{maxTick, false});
    meta.chunks.insert("chunk_1.bin", PlaybackChunkMeta{0, false});
    PlaybackChunkWriter writer;
    writer.writeHeader();
    writer.startSnapshot();
    writer.writeSnapshotContext(makeInitialSnapshotContext());
    writer.endSnapshot();
    writer.writeNextTick();
    auto const                              chunk = writer.popBuffer();
    auto const                              path  = temp.child("overflow.mcpr");
    std::vector<ports::ZipWriteEntry> const entries{
        archiveEntry("metadata.json", meta.toJson()),
        archiveEntry("chunk_0.bin", chunk),
        archiveEntry("chunk_1.bin", chunk),
    };
    std::string err;
    ASSERT_TRUE(zipPort.get().writeArchive(path, entries, err)) << err;
    PlaybackArchiveReader          reader;
    std::vector<ReplayPacketEvent> snapshot;
    ASSERT_TRUE(reader.open(zipPort.get(), path, &err)) << err;
    ASSERT_TRUE(reader.loadChunkSnapshot(1, snapshot, nullptr, &err)) << err;
    ASSERT_EQ(reader.currentTick(), maxTick);
    ReplayTickBatch batch;
    bool            reachedEnd = false;
    EXPECT_FALSE(reader.readNextTick(batch, reachedEnd, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_EQ(reader.currentTick(), maxTick);
}

TEST(ArchiveRoundtripTest, ReaderResolvesLegacySplitLevelAndSubChunkCaches) {
    ScopedTempDir               temp("legacy_split_cache");
    ScopedLibzipPort            zipPort;
    std::filesystem::path const archivePath = temp.child("legacy_split.playback");

    PlaybackChunkWriter chunkWriter;
    chunkWriter.writeHeader();
    chunkWriter.startSnapshot();
    chunkWriter.writeSnapshotContext(makeInitialSnapshotContext());
    chunkWriter.writeLevelChunkCached(0);
    chunkWriter.writeSubChunkCached(0);
    chunkWriter.endSnapshot();
    chunkWriter.writeLevelChunkCached(1);
    chunkWriter.writeSubChunkCached(1);
    chunkWriter.writeNextTick();
    std::string const chunkBytes = chunkWriter.popBuffer();

    std::string levelCacheCompressed;
    ASSERT_TRUE(core::format::encodeChunkCache({"legacy_level_0", "legacy_level_1"}, levelCacheCompressed));
    std::string subCacheCompressed;
    ASSERT_TRUE(core::format::encodeChunkCache({"legacy_sub_0", "legacy_sub_1"}, subCacheCompressed));

    PlaybackMeta meta;
    meta.schemaVersion   = PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "legacy-split-cache-uuid";
    meta.name            = "Legacy Split Cache";
    meta.worldName       = "LegacyWorld";
    meta.totalTicks      = 1;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 2225;
    meta.storageVersion  = 0;
    meta.chunks.insert("chunk_0.bin", PlaybackChunkMeta{1, false});
    std::string const metaJson = meta.toJson();

    auto toBytes = [](std::string_view sv) {
        return std::vector<uint8_t>(
            reinterpret_cast<uint8_t const*>(sv.data()),
            reinterpret_cast<uint8_t const*>(sv.data()) + sv.size()
        );
    };

    std::vector<ports::ZipWriteEntry> const entries{
        ports::ZipWriteEntry{"metadata.json",            toBytes(metaJson)            },
        ports::ZipWriteEntry{"chunk_0.bin",              toBytes(chunkBytes)          },
        ports::ZipWriteEntry{"level_chunk_caches/0.bin", toBytes(levelCacheCompressed)},
        ports::ZipWriteEntry{"sub_chunk_caches/0.bin",   toBytes(subCacheCompressed)  },
    };

    std::string err;
    ASSERT_TRUE(zipPort.get().writeArchive(archivePath, entries, err)) << err;

    PlaybackArchiveReader reader;
    ASSERT_TRUE(reader.open(zipPort.get(), archivePath, &err)) << err;
    EXPECT_EQ(reader.totalTicks(), 1);

    std::vector<ReplayPacketEvent> snapshotPackets;
    PlaybackSnapshotContext        snapshotCtx{};
    ASSERT_TRUE(reader.loadChunkSnapshot(0, snapshotPackets, &snapshotCtx, &err)) << err;
    ASSERT_EQ(snapshotPackets.size(), 2u);
    EXPECT_EQ(snapshotPackets[0].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(snapshotPackets[0].payload, "legacy_level_0");
    EXPECT_EQ(snapshotPackets[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(snapshotPackets[1].payload, "legacy_sub_0");

    ReplayTickBatch batch;
    bool            reachedEnd = false;
    ASSERT_TRUE(reader.readNextTick(batch, reachedEnd, &err)) << err;
    EXPECT_FALSE(reachedEnd);
    ASSERT_EQ(batch.packets.size(), 2u);
    EXPECT_EQ(batch.packets[0].packetId, PacketIds::FullChunkData);
    EXPECT_EQ(batch.packets[0].payload, "legacy_level_1");
    EXPECT_EQ(batch.packets[1].packetId, PacketIds::SubChunkPacket);
    EXPECT_EQ(batch.packets[1].payload, "legacy_sub_1");
}

} // namespace
} // namespace playback
