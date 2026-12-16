#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/recording/GameRuntimeRecordingBackend.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/IArchiveEntryWriter.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingBackend.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"
#include "playback/visuals/ReplayThumbnail.h"

#include "testing/fake_packet_codec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback {
namespace {

using core::format::ByteBuffer;
using core::format::EntityMoveSample;
using core::format::PersistentBlockUpdateEntry;
using core::format::PersistentItemSlotKind;
using core::format::PersistentItemUpdateEntry;
using core::format::PlaybackArchiveReader;
using core::format::PlaybackSnapshotContext;
using core::format::ReplayPacketEvent;
using core::format::ReplayTickBatch;
using core::format::SerializedPacket;
namespace PacketIds = core::protocol::PacketIds;
using core::recording::GameRuntimeRecordingBackend;
using core::recording::RecordingEngine;
using core::recording::ReplayArchiveExporter;
using platform::io::LibzipArchive;
using ports::IGameRuntime;
using ports::IRecordingBackend;
using ports::IZipArchive;
using ports::LivePose;
using ports::RecordingBackendCapabilities;
using ports::RecordingDimensionInfo;
using ports::RecordingSnapshotBundle;
using ports::RecordingSnapshotStatus;
using ports::RecordingTickDelta;
using ports::RecordingViewRotation;
using ports::RuntimeCapabilities;
using testing::ScopedTempDir;
using testing::fakes::FakeGameRuntime;
using testing::fakes::FakePlatformHost;
using testing::fakes::ScopedFakePlatformHost;

constexpr RuntimeCapabilities kRecordingCapabilities{
    .packetCapture = true,
    .packetReplay  = true,
    .worldLaunch   = true,
    .nativeUi      = true,
    .packetCodec   = true,
    .clientTick    = true,
};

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

[[nodiscard]] PlaybackSnapshotContext makeSnapshotContext(int32_t dimensionId, std::string dimensionName) {
    PlaybackSnapshotContext ctx{};
    ctx.dimensionId        = dimensionId;
    ctx.dimensionMinHeight = (dimensionId == 1) ? 0 : -64;
    ctx.dimensionMaxHeight = (dimensionId == 1) ? 128 : 320;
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
    ctx.dimensionName      = std::move(dimensionName);
    return ctx;
}

class FakeRecordingBackend final : public IRecordingBackend {
public:
    [[nodiscard]] RecordingBackendCapabilities capabilities() const noexcept override { return caps; }

    [[nodiscard]] bool isInWorld() const noexcept override { return inWorld; }

    [[nodiscard]] std::string currentWorldName() const override { return worldName; }

    [[nodiscard]] RecordingDimensionInfo currentDimension() const override { return dimensionInfo; }

    [[nodiscard]] int64_t currentLocalPlayerRuntimeId() const override { return localPlayerRuntimeId; }

    [[nodiscard]] LivePose readLivePose() const override { return livePose; }

    [[nodiscard]] RecordingViewRotation readLocalViewRotation() const override {
        return RecordingViewRotation{livePose.pitch, livePose.yaw, livePose.valid};
    }

    [[nodiscard]] int localViewSampleRate() const noexcept override { return viewSampleRate; }

    void setInboundPacketObserver(IGameRuntime::InboundPacketObserver observer) override {
        inboundObserver = std::move(observer);
    }

    void setPacketCaptureEnabled(bool enabled) override { packetCaptureEnabled = enabled; }

    void onRecordingStarted(std::filesystem::path const& stagingDir) override {
        lastStagingDir = stagingDir;
        ++recordingStartedCalls;
    }

    void onRecordingStopped() override { ++recordingStoppedCalls; }

    void onRecordingFailed(std::string_view reason) override { lastFailure.assign(reason); }

    void onRecordingAborted() override { ++recordingAbortedCalls; }

    void onPendingRecordingDiscarded() override { ++pendingDiscardedCalls; }

    [[nodiscard]] RecordingSnapshotStatus stepInitialSnapshot(
        RecordingSnapshotBundle& out,
        bool                     finishNow,
        bool                     pendingDimensionSnapshot,
        std::string*             error
    ) override {
        (void)finishNow;
        (void)pendingDimensionSnapshot;
        (void)error;
        out = buildBundleForCurrentDimension();
        ++initialSnapshotCalls;
        return RecordingSnapshotStatus::Ready;
    }

    [[nodiscard]] bool beginRotationSnapshot(std::string* error) override {
        (void)error;
        ++beginRotationCalls;
        rotationPending = true;
        return true;
    }

    [[nodiscard]] RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) override {
        (void)finalPass;
        (void)error;
        if (!rotationPending) {
            return RecordingSnapshotStatus::NotReady;
        }
        rotationPending = false;
        out             = buildBundleForCurrentDimension();
        ++rotationSnapshotCalls;
        return RecordingSnapshotStatus::Ready;
    }

    void collectTickStateDelta(RecordingTickDelta& out) override {
        if (!tickStateFailure.empty()) {
            out.failure = tickStateFailure;
            return;
        }
        if (!queuedPackets.empty()) {
            for (auto& pkt : queuedPackets) {
                out.packets.push_back(std::move(pkt));
            }
            queuedPackets.clear();
        }
        if (!queuedEntityMoves.empty()) {
            for (auto const& move : queuedEntityMoves) {
                out.entityMoves.push_back(move);
            }
            queuedEntityMoves.clear();
        }
        if (!queuedPersistentBlockUpdates.empty() && queuedPersistentBlockDimension) {
            if (out.persistentBlockDimension && *out.persistentBlockDimension != *queuedPersistentBlockDimension) {
                out.persistentBlockUpdates.clear();
            }
            out.persistentBlockDimension = *queuedPersistentBlockDimension;
            for (auto& entry : queuedPersistentBlockUpdates) {
                out.persistentBlockUpdates.push_back(std::move(entry));
            }
            queuedPersistentBlockUpdates.clear();
            queuedPersistentBlockDimension.reset();
        }
        if (!queuedPersistentItemUpdates.empty()) {
            for (auto& entry : queuedPersistentItemUpdates) {
                out.persistentItemUpdates.push_back(std::move(entry));
            }
            queuedPersistentItemUpdates.clear();
        }
    }

    void emitPacket(uint16_t packetId, std::string payload) {
        if (inboundObserver) {
            inboundObserver(ports::ObservedInboundPacket{packetId, std::move(payload), std::nullopt});
        }
    }

    RecordingBackendCapabilities caps{
        .packetCapture                  = true,
        .packetCodec                    = true,
        .clientTick                     = true,
        .passivePacketCache             = false,
        .requireInWorldToStart          = true,
        .supportsPersistentCrossVersion = true,
        .supportsResourcePackEmbed      = false,
        .supportsAsyncExport            = false,
    };
    bool                   inWorld{true};
    std::string            worldName{"FakeLiveWorld"};
    RecordingDimensionInfo dimensionInfo{0, -64, 320, "minecraft:overworld", true};
    int64_t                localPlayerRuntimeId{101};
    LivePose               livePose{10.0f, 70.0f, -20.0f, 45.0f, 10.0f, 75.0f, true};
    int                    viewSampleRate{20};

    IGameRuntime::InboundPacketObserver inboundObserver;
    bool                                packetCaptureEnabled{false};
    bool                                rotationPending{false};
    std::filesystem::path               lastStagingDir;
    int                                 recordingStartedCalls{0};
    int                                 recordingStoppedCalls{0};
    int                                 recordingAbortedCalls{0};
    std::string                         lastFailure;
    int                                 pendingDiscardedCalls{0};
    int                                 initialSnapshotCalls{0};
    int                                 beginRotationCalls{0};
    int                                 rotationSnapshotCalls{0};

    std::string                             tickStateFailure;
    std::vector<SerializedPacket>           queuedPackets;
    std::vector<EntityMoveSample>           queuedEntityMoves;
    std::optional<int32_t>                  queuedPersistentBlockDimension;
    std::vector<PersistentBlockUpdateEntry> queuedPersistentBlockUpdates;
    std::vector<PersistentItemUpdateEntry>  queuedPersistentItemUpdates;

private:
    [[nodiscard]] RecordingSnapshotBundle buildBundleForCurrentDimension() const {
        RecordingSnapshotBundle bundle;
        bundle.dimensionId = dimensionInfo.dimensionId;
        bundle.context     = makeSnapshotContext(dimensionInfo.dimensionId, dimensionInfo.name);
        bundle.configurationPackets.push_back(SerializedPacket{PacketIds::StartGame, "config_start_game"});
        bundle.levelChunkPackets.push_back(
            SerializedPacket{
                PacketIds::FullChunkData,
                "level_chunk_dim_" + std::to_string(dimensionInfo.dimensionId),
            }
        );
        bundle.subChunkPackets.push_back(
            SerializedPacket{
                PacketIds::SubChunkPacket,
                buildSingleEntrySubChunkPacket(
                    dimensionInfo.dimensionId,
                    0,
                    4,
                    0,
                    std::string_view("\x09\x00\x01\x02", 4)
                ),
            }
        );
        bundle.localPlayerPayload = "local_player_snapshot_payload";
        return bundle;
    }
};

void stageOneTick(RecordingEngine& engine) {
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    ASSERT_TRUE(engine.hasPendingRecording());
}

TEST(RecordingEngineTest, ExportReplayRejectsMissingChunkAndMissingCachePreservingStaging) {
    ScopedTempDir          temp("recording_missing_entries");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    for (auto const* missing : {"chunk_0.bin", "level_chunk_caches/0.bin"}) {
        FakeRecordingBackend backend;
        RecordingEngine      engine(backend, temp.child("replays"));
        stageOneTick(engine);
        auto const& staging = backend.lastStagingDir;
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
    FakeRecordingBackend   backend;
    RecordingEngine        engine(backend, temp.child("replays"));
    stageOneTick(engine);
    ASSERT_TRUE(std::filesystem::remove(backend.lastStagingDir / "chunk_0.bin"));

    std::filesystem::path savedPath;
    std::string           err;
    ASSERT_FALSE(engine.savePendingRecording("bad", &savedPath, &err));
    EXPECT_FALSE(err.empty());
    EXPECT_TRUE(engine.hasPendingRecording());
    auto const failed = engine.exportStatus();
    EXPECT_EQ(failed.state, ports::RecordingExportState::Failed);
    EXPECT_EQ(failed.stagingDir, backend.lastStagingDir);
    EXPECT_TRUE(std::filesystem::is_directory(failed.stagingDir));
    EXPECT_FALSE(failed.error.empty());
    EXPECT_TRUE(engine.lastSavedPath().empty());

    engine.discardPendingRecording();
    err.clear();
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_TRUE(std::filesystem::is_regular_file(savedPath));
    auto const saved = engine.exportStatus();
    EXPECT_EQ(saved.state, ports::RecordingExportState::Saved);
    EXPECT_EQ(saved.outputPath, savedPath);
    EXPECT_EQ(engine.lastSavedPath(), savedPath);
}

TEST(RecordingEngineTest, ExportReplayPackWriterUsesAbstractArchiveEntryWriter) {
    ScopedTempDir          temp("recording_pack_writer");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    FakeRecordingBackend   backend;
    RecordingEngine        engine(backend, temp.child("replays"));
    stageOneTick(engine);

    std::array<uint8_t, 4> const                      bytes{0x41, 0x00, 0xff, 0x42};
    core::recording::ReplayResourcePackWriterFn const writePacks = [&](ports::IArchiveEntryWriter&  writer,
                                                                       std::filesystem::path const& staging) {
        EXPECT_EQ(staging, backend.lastStagingDir);
        EXPECT_TRUE(writer.writeBuffer("resource_packs/custom.txt", bytes, ports::ArchiveCompression::Store));
        return core::recording::ReplayResourcePackStats{1, 1, bytes.size()};
    };
    auto const  output = temp.child("packs.mcpr");
    std::string err;
    ASSERT_TRUE(ReplayArchiveExporter::exportReplay(backend.lastStagingDir, output, "packs", writePacks, &err)) << err;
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

    FakeRecordingBackend backend;
    RecordingEngine      engine(backend, replaysDir);
    engine.setChunkDurationTicks(3);
    engine.attachPacketObserver();

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    EXPECT_TRUE(engine.isRecording());

    std::array<uint8_t, 4> const soundBytes{0x52, 0x49, 0x46, 0x46};
    std::array<uint8_t, 3> const modPayload{0x01, 0x02, 0x03};

    for (int tick = 0; tick < 5; ++tick) {
        backend.livePose.x   += 1.5f;
        backend.livePose.yaw += 5.0f;
        backend.queuedPackets.push_back(
            SerializedPacket{PacketIds::UpdateBlock, "live_block_tick_" + std::to_string(tick)}
        );
        backend.queuedEntityMoves.push_back(
            EntityMoveSample{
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

        engine.recordMemorySound(
            "custom.sound.hit",
            reinterpret_cast<char const*>(soundBytes.data()),
            soundBytes.size(),
            true,
            1.0f,
            16.0f,
            1.0f,
            1.0f,
            false,
            false
        );
        EXPECT_TRUE(engine.recordModData("test_mod:state", 0u, 1u, 5001, modPayload));
        engine.recordLocalViewFrame(0.5f);
        engine.onGameTick(1, 1);
    }

    EXPECT_GE(backend.beginRotationCalls, 1);
    EXPECT_GE(backend.rotationSnapshotCalls, 1);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();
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

    FakeRecordingBackend backend;
    RecordingEngine      engine(backend, replaysDir);
    engine.attachPacketObserver();

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.savePendingRecording("Custom Clip", &savedPath, &err)) << err;
    EXPECT_FALSE(engine.hasPendingRecording());
    EXPECT_TRUE(std::filesystem::is_regular_file(savedPath));
    EXPECT_EQ(savedPath.filename().string(), "Custom Clip.playback");

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    std::filesystem::path const secondStagingDir = backend.lastStagingDir;
    EXPECT_FALSE(secondStagingDir.empty());
    EXPECT_TRUE(std::filesystem::exists(secondStagingDir));

    engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    engine.discardPendingRecording();
    EXPECT_FALSE(engine.hasPendingRecording());
    EXPECT_FALSE(std::filesystem::exists(secondStagingDir));
    EXPECT_EQ(backend.pendingDiscardedCalls, 1);

    engine.detachPacketObserver();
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

    FakeRecordingBackend backend;
    RecordingEngine      engine(backend, replaysDir);
    engine.attachPacketObserver();

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    engine.onGameTick(1, 0);
    engine.onGameTick(1, 0);

    backend.dimensionInfo = RecordingDimensionInfo{1, 0, 128, "minecraft:nether", true};
    engine.onGameTick(1, 0);
    engine.onGameTick(1, 0);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();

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
    FakeGameRuntime        runtime;
    runtime.inWorld = true;
    runtime.caps    = kRecordingCapabilities;

    GameRuntimeRecordingBackend backend(runtime);
    RecordingEngine             engine(backend, temp.child("replays"));
    std::string                 err;
    runtime.caps.packetCodec = false;
    ASSERT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(engine.isRecording());

    runtime.caps.packetCodec = true;
    runtime.caps.clientTick  = false;
    err.clear();
    ASSERT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(engine.isRecording());

    runtime.caps.clientTick = true;
    err.clear();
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

    FakeGameRuntime runtime;
    runtime.caps       = kRecordingCapabilities;
    runtime.inWorld    = true;
    runtime.worldsRoot = temp.child("worlds");
    runtime.livePose   = LivePose{10.0f, 70.0f, -20.0f, 45.0f, 10.0f, 75.0f, true};

    RecordingEngine engine(std::make_unique<GameRuntimeRecordingBackend>(runtime), temp.child("replays"));
    engine.setChunkDurationTicks(10);
    engine.attachPacketObserver();
    runtime.emitInboundPacket(PacketIds::StartGame, "initial_start_game");
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(runtime.packetCaptureEnabled);
    auto const beforePause = engine.recordedPacketCount();
    runtime.emitInboundPacket(PacketIds::StartGame, "paused_start_game");
    runtime.emitInboundPacket(PacketIds::UpdateBlock, "paused_update");
    engine.onGameTick(1, 0);
    EXPECT_EQ(engine.recordedPacketCount(), beforePause);

    ASSERT_TRUE(engine.resume());
    runtime.emitInboundPacket(PacketIds::UpdateBlock, "resumed_update");
    for (int step = 0; step < 3; ++step) {
        engine.onGameTick(5, 1);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();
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

    FakeGameRuntime runtime;
    runtime.caps       = kRecordingCapabilities;
    runtime.worldsRoot = temp.child("worlds");
    runtime.inWorld    = true;
    runtime.livePose   = LivePose{10.0f, 70.0f, -20.0f, 45.0f, 10.0f, 70.0f, true};

    RecordingEngine engine(std::make_unique<GameRuntimeRecordingBackend>(runtime), replaysDir);
    engine.attachPacketObserver();
    EXPECT_TRUE(runtime.packetCaptureEnabled);

    runtime.emitInboundPacket(PacketIds::StartGame, "passive_start_game");
    runtime.emitInboundPacket(PacketIds::FullChunkData, "passive_level_chunk_0");
    runtime.emitInboundPacket(
        PacketIds::SubChunkPacket,
        buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))
    );

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    for (int tick = 0; tick < 3; ++tick) {
        runtime.livePose.x += 2.0f;
        runtime.emitInboundPacket(PacketIds::UpdateBlock, "passive_block_" + std::to_string(tick));
        engine.onGameTick(20, 1);
    }

    ASSERT_TRUE(engine.finishToPending(&err)) << err;
    EXPECT_TRUE(engine.hasPendingRecording());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.savePendingRecording("Passive Clip", &savedPath, &err)) << err;
    EXPECT_FALSE(engine.hasPendingRecording());
    engine.detachPacketObserver();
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

    FakeRecordingBackend backend;
    RecordingEngine      engine(backend, replaysDir);
    engine.attachPacketObserver();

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

    backend.queuedPersistentBlockDimension = 0;
    backend.queuedPersistentBlockUpdates.push_back(expectedBlock);
    backend.queuedPersistentItemUpdates.push_back(expectedItem);
    engine.onGameTick(1, 1);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();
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

    FakeRecordingBackend backend;
    RecordingEngine      engine(backend, replaysDir);
    engine.attachPacketObserver();

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    EXPECT_TRUE(engine.isRecording());

    backend.tickStateFailure = "The local player is not ready while writing replayable player state";
    backend.queuedPackets.push_back(SerializedPacket{PacketIds::UpdateBlock, "must_not_be_written"});
    engine.onGameTick(1, 0);

    EXPECT_FALSE(engine.isRecording());
    EXPECT_EQ(backend.recordingAbortedCalls, 1);
    EXPECT_EQ(backend.lastFailure, "The local player is not ready while writing replayable player state");
    engine.detachPacketObserver();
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

    FakeGameRuntime runtime;
    runtime.caps       = kRecordingCapabilities;
    runtime.worldsRoot = temp.child("worlds");
    runtime.inWorld    = true;
    runtime.livePose   = LivePose{10.0f, 70.0f, -20.0f, 45.0f, 10.0f, 75.0f, true};

    RecordingEngine engine(std::make_unique<GameRuntimeRecordingBackend>(runtime), replaysDir);
    engine.setChunkDurationTicks(10);
    engine.attachPacketObserver();

    // Idle capture seeds the passive cache used by the first unified snapshot.
    runtime.emitInboundPacket(PacketIds::StartGame, "rotate_start_game");
    runtime.emitInboundPacket(PacketIds::FullChunkData, "rotate_level_chunk_0");

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    for (int step = 0; step < 3; ++step) {
        runtime.livePose.x += 4.0f;
        runtime.emitInboundPacket(PacketIds::UpdateBlock, "rotate_block_" + std::to_string(step));
        engine.onGameTick(5, 1);
    }

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();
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

    FakeGameRuntime runtime;
    runtime.caps       = kRecordingCapabilities;
    runtime.worldsRoot = temp.child("worlds");
    runtime.inWorld    = true;
    runtime.livePose   = LivePose{10.0f, 70.0f, -20.0f, 45.0f, 10.0f, 75.0f, true};

    RecordingEngine engine(std::make_unique<GameRuntimeRecordingBackend>(runtime), replaysDir);
    engine.attachPacketObserver();

    runtime.emitInboundPacket(PacketIds::StartGame, "skip_start_game");

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;

    std::string const keptChunk  = "kept_level_chunk";
    std::string const keptUpdate = "kept_update_block";
    runtime.emitInboundPacket(PacketIds::FullChunkData, {});
    runtime.emitInboundPacket(PacketIds::FullChunkData, keptChunk);
    runtime.emitInboundPacket(PacketIds::UpdateBlock, {});
    runtime.emitInboundPacket(PacketIds::UpdateBlock, keptUpdate);
    engine.onGameTick(1, 0);

    EXPECT_EQ(engine.recordedPacketCount(), 2u);

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    engine.detachPacketObserver();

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

TEST(RecordingEngineTest, SessionTargetUuidIsConsistentAcrossSnapshotsAndTimelineAndChangesPerSession) {
    ScopedTempDir          temp("recording_session_uuid");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    ScopedFakePacketCodec  codec;

    using Uuid = std::array<uint8_t, 16>;
    Uuid const      source{0x11};
    Uuid const      uuidA{0xaa};
    Uuid const      uuidB{0xbb};
    int             generated = 0;
    FakeGameRuntime runtime;
    runtime.caps          = kRecordingCapabilities;
    runtime.inWorld       = true;
    runtime.localIdentity = {runtime.sessionId, 42, 7, source, "Local", true};
    runtime.livePose      = LivePose{1.0f, 64.0f, 2.0f, 90.0f, 0.0f, 75.0f, true};
    GameRuntimeRecordingBackend backend(runtime);
    RecordingEngine             engine(backend, temp.child("replays"));
    engine.setTargetUuidGenerator([&] { return generated++ == 0 ? uuidA : uuidB; });
    engine.setChunkDurationTicks(10);
    engine.attachPacketObserver();

    ByteBuffer start;
    start.writeVarInt64(42);
    start.writeUnsignedVarInt64(7);
    start.writeVarInt(1);
    for (float value : {1.0f, 64.0f, 2.0f, 0.0f, 90.0f}) start.writeFloat(value);
    runtime.emitInboundPacket(PacketIds::StartGame, std::string(start.view()));
    ByteBuffer list;
    list.writeUnsignedVarInt(1);
    list.writeByte(1);
    list.writeByte(0);
    list.write(source.data(), source.size());
    list.writeVarInt64(42);
    list.writeString("Local");
    runtime.emitInboundPacket(PacketIds::PlayerList, std::string(list.view()));

    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    auto const first = engine.activeSessionIdentity();
    EXPECT_EQ(first.localPlayerTargetUuid, uuidA);
    engine.onGameTick(1, 0);
    auto const skin = [](Uuid const& uuid) {
        return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + "skin";
    };
    runtime.emitInboundPacket(PacketIds::PlayerSkin, skin(source));
    for (int tick = 1; tick < 15; ++tick) engine.onGameTick(1, 0);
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
    engine.detachPacketObserver();
}

class SessionThumbnailProvider final : public visuals::ReplayThumbnailCaptureProvider {
public:
    void requestReplayThumbnailCapture() override { requestReplayThumbnailCapture(0); }
    bool saveReplayThumbnail(std::filesystem::path const& output) override { return saveReplayThumbnail(0, output); }

    void requestReplayThumbnailCapture(uint64_t sessionId) override {
        requestedSessions.push_back(sessionId);
        frame = sessionId;
    }

    void cancelReplayThumbnailCapture(uint64_t sessionId) override {
        cancelledSessions.push_back(sessionId);
        if (sessionId == 0 || frame == sessionId) frame.reset();
    }

    bool saveReplayThumbnail(uint64_t sessionId, std::filesystem::path const& output) override {
        savedSessions.push_back(sessionId);
        if (sessionId == 0 || frame != sessionId) return false;
        std::ofstream file(output, std::ios::binary);
        file << "PNG";
        file.close();
        return file.good();
    }

    std::vector<uint64_t>   requestedSessions;
    std::vector<uint64_t>   cancelledSessions;
    std::vector<uint64_t>   savedSessions;
    std::optional<uint64_t> frame;
};

TEST(RecordingEngineTest, ThumbnailCaptureIsSessionBoundAndClearsOnDiscardAndRestart) {
    ScopedTempDir          temp("recording_session_thumbnail");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    FakeGameRuntime        runtime;
    runtime.caps    = kRecordingCapabilities;
    runtime.inWorld = true;
    SessionThumbnailProvider    provider;
    GameRuntimeRecordingBackend backend(runtime);
    backend.setThumbnailProvider(&provider);
    RecordingEngine engine(backend, temp.child("replays"));
    constexpr int   capture = RecordingEngine::THUMBNAIL_CAPTURE_TICKS;
    constexpr int   settled = capture + RecordingEngine::THUMBNAIL_SETTLE_TICKS;
    std::string     err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 1; tick < settled; ++tick) {
        engine.onGameTick(1, 0);
        if (tick < capture) {
            EXPECT_TRUE(provider.requestedSessions.empty());
        } else {
            EXPECT_TRUE(engine.isThumbnailPending());
        }
    }
    EXPECT_EQ(provider.requestedSessions, std::vector<uint64_t>{1});
    engine.discard();
    EXPECT_TRUE(
        std::find(provider.cancelledSessions.begin(), provider.cancelledSessions.end(), 1u)
        != provider.cancelledSessions.end()
    );
    EXPECT_FALSE(provider.frame.has_value());
    EXPECT_FALSE(engine.isThumbnailPending());

    std::filesystem::path savedPath;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < 5; ++tick) engine.onGameTick(1, 0);
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_TRUE(provider.savedSessions.empty());
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));
    EXPECT_FALSE(zipPort.get().readEntry(savedPath, "icon.png", 4096, nullptr).has_value());

    ASSERT_TRUE(engine.startRecording(&err)) << err;
    for (int tick = 0; tick < settled; ++tick) engine.onGameTick(1, 0);
    EXPECT_FALSE(engine.isThumbnailPending());
    EXPECT_EQ(provider.requestedSessions, (std::vector<uint64_t>{1, 3}));
    ASSERT_TRUE(engine.stopAndSave(&savedPath, &err)) << err;
    EXPECT_EQ(provider.savedSessions, std::vector<uint64_t>{3});
    auto const icon = zipPort.get().readEntry(savedPath, "icon.png", 4096, &err);
    ASSERT_TRUE(icon.has_value()) << err;
    EXPECT_EQ(*icon, "PNG");
}

TEST(RecordingEngineTest, AppliesReplayModeProviderAndThumbnailRequestCallback) {
    testing::ScopedTempDir                       temp("recording_engine_callbacks");
    testing::fakes::FakePlatformHost             host(temp.path());
    testing::fakes::ScopedFakePlatformHost const scopedHost(host);

    testing::fakes::FakeGameRuntime runtime;
    runtime.inWorld = true;
    runtime.caps    = kRecordingCapabilities;

    bool                        inReplayMode      = true;
    int                         thumbnailRequests = 0;
    GameRuntimeRecordingBackend backend(runtime);
    RecordingEngine             engine(backend, temp.child("replays"));
    backend.setReplayModeProvider([&]() { return inReplayMode; });
    EXPECT_TRUE(engine.isReplayMode());
    std::string err;
    EXPECT_FALSE(engine.startRecording(&err));
    EXPECT_FALSE(err.empty());

    inReplayMode = false;
    EXPECT_FALSE(engine.isReplayMode());

    backend.setThumbnailCaptureCallback([]() { return std::vector<uint8_t>{1u, 2u, 3u}; });
    backend.setThumbnailRequestCallback([&]() { ++thumbnailRequests; });

    err.clear();
    ASSERT_TRUE(engine.startRecording(&err));
    for (int tick = 0; tick < RecordingEngine::THUMBNAIL_CAPTURE_TICKS; ++tick) {
        engine.onGameTick(1, 0);
    }
    EXPECT_EQ(thumbnailRequests, 1);
    engine.discard();
}

} // namespace
} // namespace playback
