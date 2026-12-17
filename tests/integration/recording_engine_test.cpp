#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PlaybackArchiveReader.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/GameRuntimeRecordingBackend.h"
#include "playback/core/recording/MemorySoundRecorder.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/recording/ReplayArchiveExporter.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/IArchiveEntryWriter.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/IRecordingBackend.h"
#include "playback/ports/NativeRecordingPorts.h"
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
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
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

class FakeRecordingBackend : public IRecordingBackend {
public:
    bool isReplayMode() const noexcept override { return false; }
    bool isInWorldForThumbnail() const noexcept override { return isInWorld(); }
    void setCaptureCallbacks(ports::RecordingCaptureCallbacks) override {}
    void onRecordingPaused(bool) override {}
    void onWorldSessionChanged(uint64_t) override {}
    void onIdleObservedPacket(uint16_t, std::string, std::optional<uint32_t>) override {}
    void onPausedObservedPacket(uint16_t, std::string, std::optional<uint32_t>) override {}
    bool filterObservedPacket(uint16_t, std::string&, std::optional<uint32_t>) override { return true; }
    void clearPassiveCache() override {}
    bool hasPassiveCacheData() const noexcept override { return false; }

    bool                          hasThumbnailProvider() const noexcept override { return false; }
    void requestThumbnailCapture(uint64_t) override {}
    void                          cancelThumbnailCapture(uint64_t) override {}
    bool saveCapturedThumbnailPng(uint64_t, std::filesystem::path const&) override { return false; }
    void onSnapshotConfigurationPackets(std::vector<SerializedPacket> const&) override {}
    ports::RecordingPackExportJob takePackExportJob() override { return {}; }
    void                          releaseWorkerPool() override {}
    void                          discardRotationSnapshot() override { rotationPending = false; }

    std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const override { return std::nullopt; }
    void                   beginDimensionTransitionStaging(int32_t) override {}
    void                   abortDimensionTransitionStaging() override {}
    void                   partitionDimensionTransition(int32_t, int32_t, bool) override {}
    void                   commitDimensionTransition(int32_t) override {}
    void                   onDimensionChanged(int32_t, int32_t) override {}
    void flushDeferredTerrainBeforeTick(std::vector<SerializedPacket>&, std::vector<std::string>&) override {}
    void collectPendingPacketsDelta(RecordingTickDelta& out) override {
        flushDeferredTerrainBeforeTick(out.packets, out.persistentChunks);
    }
    void onChunkSnapshotCommitted(RecordingSnapshotBundle const&) override {}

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

    void onRecordingStarted(std::filesystem::path const& stagingDir, ports::RecordingSessionIdentity const&) override {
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

    void collectTickStateDelta(RecordingTickDelta& out, LivePose const*) override {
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

TEST(RecordingEngineTest, WriterFailurePreservesCommittedStagingButDiscardDeletesIt) {
    ScopedTempDir          temp("recording_writer_failure");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    FakeRecordingBackend   backend;
    std::string            err;
    {
        RecordingEngine engine(backend, temp.child("replays"));
        engine.setChunkDurationTicks(1);
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        auto const cancelled = backend.lastStagingDir;
        ASSERT_TRUE(std::filesystem::is_directory(cancelled));
        engine.discard();
        EXPECT_FALSE(std::filesystem::exists(cancelled));

        ASSERT_TRUE(engine.startRecording(&err)) << err;
        ASSERT_TRUE(std::filesystem::create_directory(backend.lastStagingDir / "chunk_1.bin"));
        auto const deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (engine.isRecording() && std::chrono::steady_clock::now() < deadline) {
            engine.onGameTick(1, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        ASSERT_FALSE(engine.isRecording());
        EXPECT_NE(backend.lastFailure.find("Failed to open chunk file"), std::string::npos) << backend.lastFailure;
    }
    auto const& staging = backend.lastStagingDir;
    auto const  meta    = ReplayArchiveExporter::tryReadMeta(staging / "metadata.json");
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
    FakeRecordingBackend   backend;
    {
        RecordingEngine engine(backend, temp.child("replays"));
        std::string     err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        auto const blocked = backend.lastStagingDir / "level_chunk_caches" / "0.bin";
        ASSERT_TRUE(std::filesystem::create_directories(blocked));
        engine.onGameTick(1, 0);
        ASSERT_FALSE(engine.finishToPending(&err)); // Joins the worker before inspecting staging.
        EXPECT_NE(err.find("Failed to open chunk cache file"), std::string::npos) << err;
        EXPECT_FALSE(engine.hasPendingRecording());
    }

    auto const& staging = backend.lastStagingDir;
    ASSERT_TRUE(std::filesystem::is_directory(staging));
    EXPECT_FALSE(std::filesystem::exists(staging / "metadata.json"));
    EXPECT_FALSE(std::filesystem::exists(staging / "chunk_0.bin"));
}

TEST(RecordingEngineTest, ExportReplayPreservesExistingArchiveAndRetryableStaging) {
    ScopedTempDir          temp("recording_export_collision");
    FakePlatformHost       host(temp.path());
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;
    FakeRecordingBackend   backend;
    RecordingEngine        engine(backend, temp.child("replays"));
    stageOneTick(engine);
    auto const& staging = backend.lastStagingDir;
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

struct RecordingTestWorld {
    ScopedTempDir          temp{"recording_world"};
    FakePlatformHost       host{temp.path()};
    ScopedFakePlatformHost scopedHost{host};
    ScopedLibzipPort       zip;
    ScopedFakePacketCodec  codec;
    FakeGameRuntime        runtime;

    RecordingTestWorld() {
        runtime.caps     = kRecordingCapabilities;
        runtime.inWorld  = true;
        runtime.livePose = LivePose{1.0f, 64.0f, 2.0f, 90.0f, 0.0f, 75.0f, true};
    }
};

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

struct ObserverTestBackend final : FakeRecordingBackend {
    ports::RecordingCaptureCallbacks callbacks;
    std::function<void()>            onPacket, onView, onUnregister;
    int                              transitions{};

    ObserverTestBackend() { viewSampleRate = 40; }

    void setCaptureCallbacks(ports::RecordingCaptureCallbacks value) override {
        callbacks = std::move(value);
        if (!callbacks.onLocalViewFrame && onUnregister) onUnregister();
    }
    bool filterObservedPacket(uint16_t, std::string&, std::optional<uint32_t>) override {
        if (onPacket) onPacket();
        return true;
    }
    RecordingViewRotation readLocalViewRotation() const override {
        if (onView) onView();
        return FakeRecordingBackend::readLocalViewRotation();
    }
    void beginDimensionTransitionStaging(int32_t) override { ++transitions; }
};

enum class ObserverSource { Inbound, LocalView };

void checkObserverDrain(ObserverSource source, bool destroy) {
    std::promise<void>  entered, release, unregistered;
    auto                resume = release.get_future();
    auto                inside = entered.get_future();
    auto                closed = unregistered.get_future();
    RecordingTestWorld  world;
    ObserverTestBackend backend;
    auto                engine = std::make_unique<RecordingEngine>(backend, world.temp.child("replays"));
    engine->attachPacketObserver();
    std::string err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    auto const inbound = backend.inboundObserver;
    auto const view    = backend.callbacks.onLocalViewFrame;
    ASSERT_TRUE(inbound && view);

    auto& hook = source == ObserverSource::Inbound ? backend.onPacket : backend.onView;
    hook       = [&] {
        entered.set_value();
        (void)resume.wait_for(std::chrono::seconds(30));
    };
    backend.onUnregister = [&] { unregistered.set_value(); };
    // Dispatch a copy, just as a runtime may do before unregistering its observer.
    auto       callback = std::async(std::launch::async, [=] {
        if (source == ObserverSource::Inbound) inbound({PacketIds::UpdateBlock, "live", std::nullopt});
        else view(0.5f);
    });
    bool const admitted = inside.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    if (!admitted) {
        release.set_value();
        callback.get();
        backend.onUnregister = {};
        ASSERT_TRUE(admitted);
        return;
    }
    auto teardown = std::async(std::launch::async, [&] {
        if (destroy) engine.reset();
        else engine->detachPacketObserver();
    });
    // Start the negative check only once teardown has actually removed the sinks.
    bool const removed = closed.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    bool const blocked = teardown.wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout;
    release.set_value();
    ASSERT_TRUE(callback.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    callback.get();
    ASSERT_TRUE(teardown.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    teardown.get();
    backend.onUnregister = {};
    hook                 = {};
    EXPECT_TRUE(removed);
    EXPECT_TRUE(blocked);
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
    RecordingTestWorld  world;
    ObserverTestBackend backend;
    RecordingEngine     engine(backend, world.temp.child("replays"));
    engine.attachPacketObserver();
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    auto const first = engine.activeSessionIdentity().sessionId;
    auto const sound = backend.callbacks.onMemorySound;
    ASSERT_TRUE(sound && backend.callbacks.onLocalViewFrame);
    sound("first", "RIFF", 4, true, 1.f, 16.f, 1.f, 1.f, false, false);

    // Restart between callback admission and commit. Prime the new tick before returning the old rotation.
    bool restarted = false;
    backend.onView = [&] {
        if (std::exchange(restarted, true)) return;
        ASSERT_TRUE(engine.stopAndSave(nullptr, &err)) << err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        backend.livePose.yaw = 0.f;
        engine.onGameTick(1, 0);
        backend.livePose.yaw = 90.f;
    };
    backend.callbacks.onLocalViewFrame(0.5f);
    backend.onView = {};
    ASSERT_TRUE(restarted);
    auto const second = engine.activeSessionIdentity().sessionId;
    ASSERT_NE(first, second);
    backend.livePose.yaw = 0.f;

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

    engine.onGameTick(1, 1);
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
    RecordingTestWorld  world;
    ObserverTestBackend backend;
    auto                engine = std::make_unique<RecordingEngine>(backend, world.temp.child("replays"));
    engine->attachPacketObserver();
    std::string err;
    ASSERT_TRUE(engine->startRecording(&err)) << err;
    engine->onGameTick(1, 0);
    int packets{}, views{};
    backend.onPacket = [&] { ++packets; };
    backend.onView   = [&] { ++views; };
    auto capture     = [&] {
        return [packet = backend.inboundObserver, native = backend.callbacks](std::string_view name) {
            packet({PacketIds::UpdateBlock, std::string(name), std::nullopt});
            native.onLocalViewFrame(0.5f);
            native.onMemorySound(name, "RIFF", 4, true, 1.f, 16.f, 1.f, 1.f, false, false);
            native.onDimensionTransitionPending(1);
        };
    };
    auto const stale = capture();
    engine->detachPacketObserver();
    stale("detached");
    engine->attachPacketObserver();
    stale("superseded");
    EXPECT_EQ(packets, 0);
    EXPECT_EQ(views, 0);
    EXPECT_EQ(backend.transitions, 0);

    auto const fresh = capture();
    fresh("fresh");
    EXPECT_EQ(packets, 1);
    EXPECT_EQ(views, 1);
    EXPECT_EQ(backend.transitions, 1);
    backend.callbacks.onDimensionTransitionPending(0); // Return to the original dimension before flushing.
    engine->onGameTick(1, 1);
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
    auto const finalViews = views;
    stale("expired");
    fresh("closed");
    EXPECT_EQ(packets, 1);
    EXPECT_EQ(views, finalViews);
    EXPECT_EQ(backend.transitions, 1);
}

using PlayerUuid = std::array<uint8_t, 16>;

void emitLocalIdentity(FakeGameRuntime& runtime, PlayerUuid const& source) {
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
}

// A1-P1-01
TEST(RecordingEngineTest, UnresolvedIdentityDefersSensitivePacketsAndDropsUnresolvedOnClose) {
    PlayerUuid const source{0x11};
    PlayerUuid const target{0xaa};
    auto             skin = [](PlayerUuid const& uuid, std::string const& label) {
        return std::string(reinterpret_cast<char const*>(uuid.data()), uuid.size()) + label;
    };
    for (bool resolve : {true, false}) {
        RecordingTestWorld          world;
        auto&                       runtime = world.runtime;
        GameRuntimeRecordingBackend backend(runtime);
        RecordingEngine             engine(backend, world.temp.child("replays"));
        engine.setTargetUuidGenerator([&] { return target; });
        engine.attachPacketObserver();
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        EXPECT_EQ(engine.activeSessionIdentity().localPlayerTargetUuid, target);
        auto const local  = ports::packetCodec().encodeRemoveActor(42);
        auto const remote = ports::packetCodec().encodeRemoveActor(99);
        runtime.emitInboundPacket(PacketIds::PlayerSkin, skin(source, "before"));
        runtime.emitInboundPacket(PacketIds::RemoveActor, local);
        runtime.emitInboundPacket(PacketIds::RemoveActor, remote);
        engine.onGameTick(1, 3);
        EXPECT_EQ(backend.sensitivePacketStats().deferredCount, 3u);
        if (resolve) {
            emitLocalIdentity(runtime, source);
            runtime.emitInboundPacket(PacketIds::PlayerSkin, skin(source, "after"));
            engine.onGameTick(1, 3);
            auto const stats = backend.sensitivePacketStats();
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
            EXPECT_GT(backend.sensitivePacketStats().droppedUnresolvedCount, 0u);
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
        RecordingTestWorld          world;
        auto&                       runtime = world.runtime;
        GameRuntimeRecordingBackend backend(runtime);
        RecordingEngine             engine(backend, world.temp.child("replays"));
        engine.attachPacketObserver();
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        engine.onGameTick(1, 0);
        if (scenario == Case::Timeout) engine.setDimensionTransitionTimeoutTicks(3);
        auto change = [&](int id) {
            ByteBuffer buf;
            buf.writeVarInt(id);
            runtime.emitInboundPacket(PacketIds::ChangeDimension, std::string(buf.view()));
            runtime.emitInboundPacket(PacketIds::UpdateBlock, "marker_" + std::to_string(id));
        };
        change(1);
        auto const late = buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4));
        if (scenario == Case::Commit) {
            engine.onGameTick(1, 2);
            runtime.emitInboundPacket(PacketIds::SubChunkPacket, late);
            engine.onGameTick(1, 1);
        } else if (scenario == Case::Timeout) {
            for (int i = 0; i < 4; ++i) engine.onGameTick(1, 0);
            EXPECT_EQ(engine.dimensionTransitionStats().discardedOnTimeout, 1u);
        } else if (scenario == Case::Consecutive) {
            change(2);
            EXPECT_GE(engine.dimensionTransitionStats().supersededTransitions, 1u);
        }
        bool const commit = scenario == Case::Commit || scenario == Case::Consecutive;
        int const  target = scenario == Case::Consecutive ? 2 : 1;
        if (commit) {
            runtime.dimensionSnapshot.localDimensionId = target;
            engine.onGameTick(1, 0); // Close the old dimension.
            engine.onGameTick(1, 0); // Commit the new snapshot and flush staged packets.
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
        auto&              dim   = world.runtime.dimensionSnapshot;
        dim.localDimensionId     = 7;
        dim.readyToRender        = false;
        dim.loadingScreenVisible = bounds; // Exercise both startup statuses.
        if (bounds) {
            dim.dimensionMinHeight = -128;
            dim.dimensionMaxHeight = 512;
            dim.dimensionName      = "custom:sky";
        }
        GameRuntimeRecordingBackend backend(world.runtime);
        RecordingEngine             engine(backend, world.temp.child("replays"));
        std::string                 err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        engine.onGameTick(1, 0);
        EXPECT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.recordedTicks(), 0);
        dim.loadingScreenVisible = true;
        dim.readyToRender        = true;
        engine.onGameTick(1, 0);
        EXPECT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.recordedTicks(), 0);
        dim.loadingScreenVisible = false;
        engine.onGameTick(1, 0);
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

class PoseChangingBackend final : public IRecordingBackend {
public:
    explicit PoseChangingBackend(FakeGameRuntime& runtime) : mRuntime(runtime), mBackend(runtime) {}

    bool                  isReplayMode() const noexcept override { return false; }
    bool                  isInWorldForThumbnail() const noexcept override { return isInWorld(); }
    std::string           currentWorldName() const override { return {}; }
    int64_t               currentLocalPlayerRuntimeId() const override { return 0; }
    RecordingViewRotation readLocalViewRotation() const override {
        auto const pose = readLivePose();
        return {pose.pitch, pose.yaw, pose.valid};
    }
    int  localViewSampleRate() const noexcept override { return 20; }
    void setInboundPacketObserver(IGameRuntime::InboundPacketObserver) override {}
    void setCaptureCallbacks(ports::RecordingCaptureCallbacks) override {}
    void onRecordingPaused(bool) override {}
    void onWorldSessionChanged(uint64_t) override {}
    void onIdleObservedPacket(uint16_t, std::string, std::optional<uint32_t>) override {}
    void onPausedObservedPacket(uint16_t, std::string, std::optional<uint32_t>) override {}
    bool filterObservedPacket(uint16_t, std::string&, std::optional<uint32_t>) override { return true; }
    void clearPassiveCache() override {}
    bool hasPassiveCacheData() const noexcept override { return false; }

    bool hasThumbnailProvider() const noexcept override { return false; }
    void requestThumbnailCapture(uint64_t) override {}
    void cancelThumbnailCapture(uint64_t) override {}
    bool saveCapturedThumbnailPng(uint64_t, std::filesystem::path const&) override { return false; }
    void onRecordingFailed(std::string_view) override {}
    void onPendingRecordingDiscarded() override { onRecordingAborted(); }
    void onSnapshotConfigurationPackets(std::vector<SerializedPacket> const&) override {}
    ports::RecordingPackExportJob takePackExportJob() override { return {}; }
    void                          releaseWorkerPool() override {}
    void                          discardRotationSnapshot() override { mBackend.discardRotationSnapshot(); }

    std::optional<int32_t> extractPacketDimension(uint16_t, std::string_view) const override { return std::nullopt; }
    void                   beginDimensionTransitionStaging(int32_t) override {}
    void                   abortDimensionTransitionStaging() override {}
    void                   partitionDimensionTransition(int32_t, int32_t, bool) override {}
    void                   commitDimensionTransition(int32_t) override {}
    void                   onDimensionChanged(int32_t, int32_t) override {}
    void flushDeferredTerrainBeforeTick(std::vector<SerializedPacket>&, std::vector<std::string>&) override {}
    void collectPendingPacketsDelta(RecordingTickDelta&) override {}

    RecordingBackendCapabilities capabilities() const noexcept override { return mBackend.capabilities(); }
    bool                         isInWorld() const noexcept override { return mBackend.isInWorld(); }
    RecordingDimensionInfo       currentDimension() const override { return mBackend.currentDimension(); }
    LivePose                     readLivePose() const override { return mBackend.readLivePose(); }
    void setPacketCaptureEnabled(bool enabled) override { mBackend.setPacketCaptureEnabled(enabled); }
    void
    onRecordingStarted(std::filesystem::path const& path, ports::RecordingSessionIdentity const& session) override {
        mBackend.onRecordingStarted(path, session);
    }
    void onRecordingStopped() override { mBackend.onRecordingStopped(); }
    void onRecordingAborted() override { mBackend.onRecordingAborted(); }
    RecordingSnapshotStatus
    stepInitialSnapshot(RecordingSnapshotBundle& out, bool finishNow, bool pending, std::string* error) override {
        return mBackend.stepInitialSnapshot(out, finishNow, pending, error);
    }
    bool beginRotationSnapshot(std::string* error) override { return mBackend.beginRotationSnapshot(error); }
    RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) override {
        auto const status = mBackend.stepRotationSnapshot(out, finalPass, error);
        if (status == RecordingSnapshotStatus::Ready) {
            mRuntime.livePose = LivePose{99.0f, 101.0f, 103.0f, -60.0f, 30.0f, 80.0f, true};
        }
        return status;
    }
    void collectTickStateDelta(RecordingTickDelta& out, LivePose const* pinned) override {
        mBackend.collectTickStateDelta(out, pinned);
    }
    void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle) override {
        mBackend.onChunkSnapshotCommitted(bundle);
    }

private:
    FakeGameRuntime&            mRuntime;
    GameRuntimeRecordingBackend mBackend;
};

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
    RecordingTestWorld  world;
    PoseChangingBackend backend(world.runtime);
    RecordingEngine     engine(backend, world.temp.child("replays"));
    engine.setChunkDurationTicks(3);
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    engine.onGameTick(1, 0);
    engine.onGameTick(1, 0);
    LivePose const boundary{12.0f, 72.0f, -8.0f, 45.0f, 15.0f, 75.0f, true};
    world.runtime.livePose = boundary;
    engine.onGameTick(1, 0);
    ASSERT_NE(world.runtime.livePose.x, boundary.x);
    world.runtime.livePose = boundary;
    engine.onGameTick(1, 0);
    LivePose const next{15.0f, 74.0f, -9.0f, 70.0f, -10.0f, 78.0f, true};
    world.runtime.livePose = next;
    engine.onGameTick(1, 0);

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

class CatchupBackend final : public FakeRecordingBackend {
public:
    int  pendingSteps{};
    bool fail{};

    RecordingSnapshotStatus
    stepRotationSnapshot(RecordingSnapshotBundle& out, bool finalPass, std::string* error) override {
        if (fail) {
            if (error) *error = "catch-up rotation failed";
            return RecordingSnapshotStatus::Failed;
        }
        if (pendingSteps > 0) {
            --pendingSteps;
            return RecordingSnapshotStatus::Pending;
        }
        return FakeRecordingBackend::stepRotationSnapshot(out, finalPass, error);
    }
};

// A1-P2-18
TEST(RecordingEngineTest, MultiTickCatchupFollowsUnifiedRotationStateMachineAndPreservesDuration) {
    enum class Case { Immediate, Pending, Failed };
    for (auto scenario : {Case::Immediate, Case::Pending, Case::Failed}) {
        RecordingTestWorld world;
        CatchupBackend     backend;
        backend.pendingSteps = scenario == Case::Pending ? 2 : 0;
        backend.fail         = scenario == Case::Failed;
        RecordingEngine engine(backend, world.temp.child("replays"));
        engine.setChunkDurationTicks(3);
        std::string err;
        ASSERT_TRUE(engine.startRecording(&err)) << err;
        int totalInputTicks = scenario == Case::Immediate ? 7 : 5;
        engine.onGameTick(totalInputTicks, 0);
        if (scenario == Case::Failed) {
            EXPECT_FALSE(engine.isRecording());
            EXPECT_FALSE(engine.hasPendingRecording());
            EXPECT_EQ(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(backend.lastFailure, "catch-up rotation failed");
            EXPECT_EQ(backend.recordingAbortedCalls, 1);
            continue;
        }
        if (scenario == Case::Pending) {
            EXPECT_EQ(engine.pendingCatchupTicks(), 3);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            engine.onGameTick(1, 0);
            ++totalInputTicks;
            EXPECT_GT(engine.pendingCatchupTicks(), 0);
            EXPECT_EQ(engine.recordedTicks() + engine.pendingCatchupTicks(), totalInputTicks);
            EXPECT_EQ(backend.beginRotationCalls, 1);
            EXPECT_EQ(backend.rotationSnapshotCalls, 0);
            engine.onGameTick(1, 0);
            ++totalInputTicks;
        }
        ASSERT_TRUE(engine.isRecording());
        EXPECT_EQ(engine.pendingCatchupTicks(), 0);
        EXPECT_EQ(engine.recordedTicks(), totalInputTicks);
        EXPECT_GE(backend.rotationSnapshotCalls, 1);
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
            EXPECT_EQ(backend.rotationSnapshotCalls, 2);
            EXPECT_EQ(durations, (std::vector<int>{3, 3, 2}));
        }
    }
}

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

    emitLocalIdentity(runtime, source);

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

struct NativeRecordingHarness final : ports::INativeWorldSnapshotSource,
                                      ports::INativeSnapshotState,
                                      ports::INativeEntitySampler,
                                      ports::INativeViewSampler,
                                      ports::INativeCaptureEvents,
                                      ports::INativeTerrainCapture,
                                      ports::IResourcePackSource {
    ports::NativeRecordingPorts portsForBackend() { return {this, this, this, this, this, this, this}; }

    LocalViewFrameSink      localViewFrameSink;
    SynthesizedPacketSink   synthesizedPacketSink;
    DimensionTransitionSink dimensionTransitionSink;
    MemorySoundSink         memorySoundSink;
    bool                    active{}, paused{};
    void setLocalViewFrameSink(LocalViewFrameSink sink) override { localViewFrameSink = std::move(sink); }
    void setSynthesizedPacketSink(SynthesizedPacketSink sink) override { synthesizedPacketSink = std::move(sink); }
    void setDimensionTransitionSink(DimensionTransitionSink sink) override {
        dimensionTransitionSink = std::move(sink);
    }
    void setMemorySoundSink(MemorySoundSink sink) override { memorySoundSink = std::move(sink); }
    void setCaptureActive(bool enabled, bool suspended) override {
        active = enabled;
        paused = suspended;
    }

    int                             initialSteps{}, rotationStarts{}, rotationSteps{}, commits{};
    LivePose const                  rotationPose{81.f, 70.f, 3.f, 52.f, 14.f, 76.f, true};
    std::vector<float>              committedX, entityX;
    mutable std::vector<float>      cameraX;
    std::string                     currentWorldName() const override { return "Native capture"; }
    bool                            isInWorldForThumbnail() const noexcept override { return true; }
    bool                            supportsPersistentCrossVersion() const noexcept override { return true; }
    bool                            supportsAsyncExport() const noexcept override { return false; }
    std::optional<SerializedPacket> synthesizeItemRegistryPacket() const override {
        return SerializedPacket{PacketIds::ItemRegistryPacket, "native-registry"};
    }
    void onRecordingStarted(ports::RecordingSessionIdentity const&) override {}
    void onRecordingStopped() override {}
    void onRecordingAborted() override {}
    void releaseWorkerPool() override {}
    void discardRotationSnapshot() override {}
    void snapshot(ports::NativeSnapshotRequest const& request, RecordingSnapshotBundle& out) {
        out.dimensionId = request.dimensionId;
        out.context     = makeSnapshotContext(
            request.dimensionId,
            request.dimensionId == 1 ? "minecraft:nether" : "minecraft:overworld"
        );
        out.configurationPackets = request.configurationPackets;
        out.levelChunkPackets.push_back({PacketIds::FullChunkData, "native-snapshot"});
        out.localPlayerPayload = "native-player";
    }
    RecordingSnapshotStatus stepInitialSnapshot(
        ports::NativeSnapshotRequest const& request,
        RecordingSnapshotBundle&            out,
        std::string*
    ) override {
        if (++initialSteps == 1) return RecordingSnapshotStatus::Pending;
        snapshot(request, out);
        return RecordingSnapshotStatus::Ready;
    }
    bool beginRotationSnapshot(ports::NativeSnapshotRequest const&, std::string*) override {
        ++rotationStarts;
        return true;
    }
    RecordingSnapshotStatus stepRotationSnapshot(
        ports::NativeSnapshotRequest const& request,
        RecordingSnapshotBundle&            out,
        bool,
        std::string*
    ) override {
        ++rotationSteps;
        snapshot(request, out);
        out.sampledPose = rotationPose;
        out.context.x   = rotationPose.x;
        return RecordingSnapshotStatus::Ready;
    }
    void onChunkSnapshotCommitted(RecordingSnapshotBundle const& bundle) override {
        ++commits;
        if (bundle.sampledPose) committedX.push_back(bundle.sampledPose->x);
    }

    std::vector<std::string> dirty;
    void                     markColumnsDirtyFromPacket(uint16_t id, std::string_view payload) override {
        if (id == PacketIds::UpdateBlock) dirty.emplace_back(payload);
    }
    void invalidateSnapshotCache() override {}
    void onDimensionChanged(int32_t, int32_t) override {}
    void onWorldSessionChanged(uint64_t) override {}

    struct Update {
        int32_t     dimension;
        std::string marker;
    };
    std::optional<Update>  pending, staged;
    std::optional<int32_t> promoted;
    void                   observePacketForPersistentUpdates(
                          uint16_t         id,
                          std::string_view payload,
                          int32_t          dimension,
                          ports::LocalPlayerRemapSpec const&,
                          std::optional<int32_t> target
                      ) override {
        if (id != PacketIds::UpdateBlock) return;
        (target ? staged : pending) = Update{target.value_or(dimension), std::string(payload)};
    }
    void promoteStagedPersistentUpdates(int32_t dimension) override {
        if (!staged || staged->dimension != dimension) return;
        promoted = dimension;
        pending  = std::exchange(staged, std::nullopt);
    }
    void discardStagedPersistentUpdates(std::optional<int32_t> dimension) override {
        if (staged && (!dimension || staged->dimension == *dimension)) staged.reset();
    }
    void drainPersistentUpdates(RecordingTickDelta& out) override {
        if (!pending) return;
        out.persistentBlockDimension = pending->dimension;
        out.persistentBlockUpdates.push_back({.x = 2, .y = 64, .z = 3, .blockNbt = "block-" + pending->marker});
        out.persistentItemUpdates.push_back(
            {.actorUniqueId  = 501,
             .actorRuntimeId = 502u,
             .slot           = PersistentItemSlotKind::MainHand,
             .wasNonEmpty    = true,
             .itemNbt        = "item-" + pending->marker}
        );
        pending.reset();
    }
    void
    collectLiveEntityDelta(RecordingTickDelta& out, LivePose const* pose, ports::LocalPlayerRemapSpec const&) override {
        if (pose) entityX.push_back(pose->x);
        out.entityMoves.push_back({.actorUniqueId = 501, .x = 22.f, .y = 64.f});
    }
    void clearTickStateCaches() override {}

    float                                       yaw = 10.f;
    RecordingViewRotation                       readLocalViewRotation() const override { return {12.f, yaw, true}; }
    int                                         localViewSampleRate() const noexcept override { return 40; }
    std::optional<ports::RecordingCameraSample> captureCameraSample(LivePose const* pose) const override {
        if (pose) cameraX.push_back(pose->x);
        return ports::RecordingCameraSample{.offsetX = 3.f, .fov = 91.f};
    }
    void resetCameraSampleCache() override {}

    bool reconstruct{};
    ports::TerrainCaptureResult
    handleBlobDependentTerrainPacket(uint16_t id, std::string_view, std::optional<int32_t>) override {
        EXPECT_EQ(id, PacketIds::FullChunkData);
        reconstruct = true;
        return {ports::TerrainCaptureDisposition::DeferredForReconstruction, {}, {}};
    }
    void drainReconstructedTerrain(std::vector<SerializedPacket>& packets, std::vector<std::string>& chunks) override {
        if (!std::exchange(reconstruct, false)) return;
        packets.push_back({PacketIds::FullChunkData, "rebuilt-chunk"});
        chunks.push_back("persistent-chunk");
    }
    void beginDimensionTransitionStaging(int32_t) override {}
    void abortDimensionTransitionStaging() override {}
    void commitDimensionTransition(int32_t) override {}
    void clear() override { reconstruct = false; }

    std::filesystem::path stagingDir;
    bool                  receivedRegistry{};
    void                  onRecordingStarted(std::filesystem::path const& dir) override { stagingDir = dir; }
    void                  onSnapshotConfigurationPackets(std::vector<SerializedPacket> const& packets) override {
        for (auto const& p : packets) {
            if (p.packetId == PacketIds::ItemRegistryPacket && p.payload == "native-registry") receivedRegistry = true;
        }
    }
    void                          onPendingRecordingDiscarded() override {}
    ports::RecordingPackExportJob takePackExportJob() override {
        ports::RecordingPackExportJob job;
        job.writeResourcePacks =
            [expected = stagingDir](ports::IArchiveEntryWriter& writer, std::filesystem::path const& dir) {
                EXPECT_EQ(dir, expected);
                std::array<uint8_t, 4> const data{'p', 'a', 'c', 'k'};
                EXPECT_TRUE(writer.writeBuffer("resource_packs/native.txt", data, ports::ArchiveCompression::Store));
                return core::recording::ReplayResourcePackStats{1, 1, data.size()};
            };
        return job;
    }
};

TEST(RecordingEngineTest, RecordingEngineDrivesAllSevenNativeRecordingPortsEndToEnd) {
    RecordingTestWorld          world;
    NativeRecordingHarness      native;
    GameRuntimeRecordingBackend backend(world.runtime, native.portsForBackend());
    RecordingEngine             engine(backend, world.temp.child("replays"));
    engine.setChunkDurationTicks(3);
    engine.attachPacketObserver();
    ASSERT_TRUE(
        native.localViewFrameSink && native.synthesizedPacketSink && native.dimensionTransitionSink
        && native.memorySoundSink
    );
    std::string err;
    ASSERT_TRUE(engine.startRecording(&err)) << err;
    EXPECT_TRUE(native.active && !native.paused);
    EXPECT_FALSE(native.stagingDir.empty());
    EXPECT_EQ(native.initialSteps, 1);
    EXPECT_EQ(native.commits, 0);
    ASSERT_TRUE(engine.pause());
    EXPECT_TRUE(native.active && native.paused);
    ASSERT_TRUE(engine.resume());
    EXPECT_TRUE(native.active && !native.paused);
    engine.onGameTick(1, 0); // Commit the pending snapshot and prime the local view tracker.
    ASSERT_EQ(native.initialSteps, 2);
    ASSERT_EQ(native.commits, 1);
    EXPECT_TRUE(native.receivedRegistry);

    native.yaw = 75.f;
    native.localViewFrameSink(0.5f);
    native.yaw = 10.f;
    native.synthesizedPacketSink(PacketIds::PlaySound, "native-event", 0u);
    native.memorySoundSink("native.hit", "RIFF", 4, true, 1.f, 16.f, 1.f, 1.f, false, false);
    world.runtime.emitInboundPacket(PacketIds::UpdateBlock, "live");
    ByteBuffer blob;
    blob.writeVarInt(2);
    blob.writeVarInt(3);
    blob.writeVarInt(0);
    blob.writeUnsignedVarInt(1);
    blob.writeBool(false);
    blob.writeBool(true);
    blob.writeString("blob");
    world.runtime.emitInboundPacket(PacketIds::FullChunkData, std::string(blob.view()));
    engine.onGameTick(1, 2);
    EXPECT_EQ(native.dirty, std::vector<std::string>{"live"});
    EXPECT_EQ(backend.terrainStats().reconstructedTerrainPackets, 1u);
    engine.onGameTick(1, 0);
    ASSERT_EQ(native.rotationStarts, 1);
    ASSERT_EQ(native.rotationSteps, 1);
    ASSERT_EQ(native.commits, 2);
    for (auto const* samples : {&native.committedX, &native.entityX, &native.cameraX}) {
        ASSERT_FALSE(samples->empty());
        EXPECT_EQ(samples->back(), native.rotationPose.x);
        EXPECT_EQ(std::count(samples->begin(), samples->end(), native.rotationPose.x), 1);
    }

    engine.onGameTick(1, 0);
    native.dimensionTransitionSink(1);
    world.runtime.emitInboundPacket(PacketIds::UpdateBlock, "staged");
    ASSERT_TRUE(native.staged.has_value());
    EXPECT_EQ(native.staged->dimension, 1);
    EXPECT_FALSE(native.promoted.has_value());
    world.runtime.dimensionSnapshot.localDimensionId = 1;
    engine.onGameTick(1, 0);
    engine.onGameTick(1, 0);
    EXPECT_EQ(native.promoted, 1);
    EXPECT_FALSE(native.staged.has_value());
    EXPECT_EQ(native.commits, 3);

    std::filesystem::path      path;
    std::vector<RecordedChunk> chunks;
    ASSERT_TRUE(saveAndReadChunks(engine, world.zip.get(), chunks, err, &path)) << err;
    engine.detachPacketObserver();
    EXPECT_FALSE(native.active);
    auto const entry = world.zip.get().readEntry(path, "resource_packs/native.txt", 4096, &err);
    ASSERT_TRUE(entry.has_value()) << err;
    EXPECT_EQ(*entry, "pack");
    ASSERT_EQ(chunks.size(), 3u);
    EXPECT_EQ(chunks[1].snapshot.context.x, native.rotationPose.x);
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
