#include "playback/audio/PreviewAudio.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/recording/RecordingEngine.h"
#include "playback/core/replay/ReplayEngine.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/replay/ReplayWorldLifecycle.h"
#include "playback/core/replay/ReplayWorldSpec.h"
#include "playback/platform/io/LibzipArchive.h"
#include "playback/ports/IGameRuntime.h"
#include "playback/ports/PacketCodec.h"
#include "playback/ports/PlatformHost.h"
#include "playback/ports/ZipArchive.h"

#include "fakes/FakeGame.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_platform_host.h"
#include "testing/fakes/fake_replay_backend.h"
#include "testing/scoped_temp_dir.h"
#include "testing/test_framework.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace playback {
namespace {

using core::format::ByteBuffer;
using core::format::EntityMoveSample;
using core::format::PersistentBlockUpdateEntry;
using core::format::PersistentItemUpdateEntry;
using core::format::PlaybackSnapshotContext;
using core::format::SerializedPacket;
namespace PacketIds = core::protocol::PacketIds;
using core::model::SceneVisibility;
using core::recording::RecordingEngine;
using core::replay::isReplayWorldId;
using core::replay::ReplayEngine;
using core::replay::ReplayWeatherMode;
using core::replay::ReplayWorldLifecycle;
using core::replay::ReplayWorldSpec;
using platform::io::LibzipArchive;
using ports::IZipArchive;
using ports::ReplayBackendCapabilities;
using ports::ReplayCameraOffsetEvent;
using ports::ReplayLocalViewSample;
using ports::ReplayMemorySoundEvent;
using ports::ReplayModRecordEvent;
using ports::ReplayWorldState;
using testing::ScopedTempDir;
using testing::fakes::FakeGameRuntime;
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

[[nodiscard]] game::SnapshotContextData makeSnapshotContext(int32_t dimensionId, std::string dimensionName) {
    game::SnapshotContextData ctx{};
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

game::fake::RecordingInputs makeRecordingInputs(game::SessionState const& session, bool includeAllV1Actions) {
    game::WorldSnapshotStepResult snapshot;
    snapshot.status      = game::WorldSnapshotStatus::Ready;
    snapshot.dimensionId = session.dimensionId;
    snapshot.context     = makeSnapshotContext(session.dimensionId, session.dimensionName);
    snapshot.configurationPackets.push_back({PacketIds::StartGame, "config_start_game"});
    snapshot.levelChunkPackets.push_back(
        {PacketIds::FullChunkData, "level_chunk_dim_" + std::to_string(session.dimensionId)}
    );
    snapshot.subChunkPackets.push_back(
        {PacketIds::SubChunkPacket,
         buildSingleEntrySubChunkPacket(session.dimensionId, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))}
    );
    if (includeAllV1Actions) snapshot.persistentChunks.push_back("persistent_chunk_snap_payload");
    ports::MinimalAddPlayerSpec player;
    player.runtimeId            = core::protocol::kRecordedPlayerRuntimeId;
    player.uniqueId             = core::protocol::kRecordedPlayerUniqueId;
    player.x                    = snapshot.context.x;
    player.y                    = snapshot.context.y - core::camera::kPlayerEyeHeight;
    player.z                    = snapshot.context.z;
    snapshot.localPlayerPayload = ports::packetCodec().encodeMinimalAddPlayer(player);

    game::fake::RecordingInputs inputs;
    inputs.protocolVersion     = 944;
    inputs.localViewSampleRate = includeAllV1Actions ? 60 : 20;
    inputs.initialSnapshot     = snapshot;
    inputs.rotationSnapshot    = std::move(snapshot);
    return inputs;
}

game::SessionState prepareRecordingSession(game::Context& ctx) {
    game::fake::setGameVersion(ctx, "1.26.60");
    game::fake::setAllCapabilitiesAvailable(ctx, true);
    auto caps                  = game::client::capabilitySnapshot(ctx);
    caps.asyncExport.available = caps.packEmbedding.available = false;
    game::fake::setCapabilities(ctx, std::move(caps));
    game::fake::setPersistentCodecReady(ctx, true);
    game::SessionState session;
    session.guard   = game::fake::advanceWorldGuard(ctx, 0);
    session.inWorld = session.worldReady = session.networkReady = true;
    session.playerAvailable = session.clientAvailable = session.readyToRender = true;
    session.localIdentityTrusted = session.hasDimensionHeightRange = true;
    session.localActorId                                           = -101;
    session.localRuntimeId                                         = 101;
    session.worldName                                              = "FakeReplayWorld";
    game::fake::setSessionState(ctx, session);
    game::fake::setLiveCameraPose(
        ctx,
        {
            {10.0f, 70.0f, -20.0f},
            45.0f,
            10.0f,
            0.0f,
            75.0f,
            true
    }
    );
    return session;
}

class FakeReplayBackend final : public playback::testing::StubReplayBackend {
public:
    struct RecordedMemorySound {
        std::string          soundName;
        uint64_t             contentHash{};
        bool                 is3D{false};
        float                minDistance{};
        float                maxDistance{};
        float                volume{1.0f};
        float                pitch{1.0f};
        bool                 useLegacyMaxDistance{false};
        bool                 isTTS{false};
        std::vector<uint8_t> blobCopy;
    };

    enum class SeekTraceKind {
        BulkSeekOn,
        BulkSeekOff,
        EntityMoves,
        SeekFinished,
        SyncPreview,
    };

    [[nodiscard]] ReplayBackendCapabilities       capabilities() const noexcept override { return caps; }
    [[nodiscard]] ports::ServerResourcePackStatus serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const& spec, std::string* error) override {
        (void)error;
        lastWorldSpec    = spec;
        worldStateValue  = ReplayWorldState{.active = true, .joined = true, .ready = true, .statusBanner = {}};
        enterWorldCalls += 1;
        return true;
    }

    void leaveReplayWorld() override {
        worldStateValue  = ReplayWorldState{};
        leaveWorldCalls += 1;
    }

    [[nodiscard]] ReplayWorldState worldState() const override { return worldStateValue; }

    void beginSnapshot(int32_t chunkIndex, PlaybackSnapshotContext const& ctx) override {
        (void)ctx;
        beginSnapshotChunks.push_back(chunkIndex);
    }

    void endSnapshot(int32_t chunkIndex) override { endSnapshotChunks.push_back(chunkIndex); }

    void applyConfigurationPacket(uint16_t packetId, std::string_view payload) override {
        configPackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }

    void applyGamePacket(uint16_t packetId, std::string_view payload) override {
        gamePackets.push_back(SerializedPacket{packetId, std::string(payload)});
    }

    void applyLocalPlayerPayload(std::string_view payload) override { localPlayerPayloads.emplace_back(payload); }

    void applyEntityMoves(std::span<EntityMoveSample const> moves) override {
        if (inBulkSeekMode) {
            seekTrace.push_back(SeekTraceKind::EntityMoves);
            coalescedSeekMoves.assign(moves.begin(), moves.end());
        }
        for (auto const& move : moves) {
            entityMoves.push_back(move);
        }
    }

    void applyPersistentChunk(std::string_view payload) override { persistentChunks.emplace_back(payload); }

    void applyPersistentBlockUpdate(PersistentBlockUpdateEntry const& entry) override {
        persistentBlockUpdates.push_back(entry);
    }

    void applyPersistentItemUpdate(PersistentItemUpdateEntry const& entry) override {
        persistentItemUpdates.push_back(entry);
    }

    void setBulkSeekMode(bool active) override {
        inBulkSeekMode = active;
        seekTrace.push_back(active ? SeekTraceKind::BulkSeekOn : SeekTraceKind::BulkSeekOff);
    }

    void clearPendingDispatches() override { ++clearPendingDispatchesCalls; }

    void onLocalCameraOffset(ReplayCameraOffsetEvent const& event) override { cameraOffsets.push_back(event); }

    void onLocalViewSamples(std::span<ReplayLocalViewSample const> samples) override {
        for (auto const& sample : samples) {
            localViewSamples.push_back(sample);
        }
    }

    void onMemorySound(ReplayMemorySoundEvent const& event) override {
        RecordedMemorySound copy;
        copy.soundName            = event.soundName;
        copy.contentHash          = event.contentHash;
        copy.is3D                 = event.is3D;
        copy.minDistance          = event.minDistance;
        copy.maxDistance          = event.maxDistance;
        copy.volume               = event.volume;
        copy.pitch                = event.pitch;
        copy.useLegacyMaxDistance = event.useLegacyMaxDistance;
        copy.isTTS                = event.isTTS;
        if (event.blob != nullptr) {
            copy.blobCopy = *event.blob;
        }
        memorySounds.push_back(std::move(copy));
    }

    void onModData(ReplayModRecordEvent const& event) override { modEvents.push_back(event); }

    void setTimeOfDayOverride(std::optional<double> ticks) override { lastTimeOfDayOverride = ticks; }

    void setWeatherOverride(ReplayWeatherMode mode) override { lastWeatherOverride = mode; }

    void setSolidSky(bool enabled, uint32_t color) override {
        solidSkyEnabled = enabled;
        solidSkyColor   = color;
    }

    void applyEntityVisibility(SceneVisibility const& visibility, uint64_t subjectGeneration) override {
        lastVisibility        = visibility;
        lastSubjectGeneration = subjectGeneration;
        ++applyEntityVisibilityCalls;
    }

    void clearEntityVisibility() override { ++clearEntityVisibilityCalls; }

    void invalidateEntityVisibility() noexcept override { ++invalidateEntityVisibilityCalls; }

    void onSeekFinished(int, bool) override { seekTrace.push_back(SeekTraceKind::SeekFinished); }

    void syncPreviewAfterSeek() override {
        seekTrace.push_back(SeekTraceKind::SyncPreview);
        ++syncPreviewAfterSeekCalls;
    }

    void resetSeekTelemetry() {
        beginSnapshotChunks.clear();
        endSnapshotChunks.clear();
        coalescedSeekMoves.clear();
        seekTrace.clear();
        syncPreviewAfterSeekCalls = 0;
    }

    ReplayBackendCapabilities caps{
        .supportsLiveWorld        = true,
        .supportsSeekFreeze       = true,
        .supportsDimensionChange  = true,
        .supportsPersistentChunks = true,
        .supportsResourcePacks    = false,
        .supportsMemoryAudio      = true,
        .supportsModData          = true,
        .supportsScreenPreview    = false,
        .supportsBlockRaycast     = false,
    };

    ReplayWorldState               worldStateValue{};
    std::optional<ReplayWorldSpec> lastWorldSpec;
    int                            enterWorldCalls{0};
    int                            leaveWorldCalls{0};

    std::vector<int32_t>                    beginSnapshotChunks;
    std::vector<int32_t>                    endSnapshotChunks;
    std::vector<SerializedPacket>           configPackets;
    std::vector<SerializedPacket>           gamePackets;
    std::vector<std::string>                localPlayerPayloads;
    std::vector<EntityMoveSample>           entityMoves;
    std::vector<EntityMoveSample>           coalescedSeekMoves;
    std::vector<std::string>                persistentChunks;
    std::vector<PersistentBlockUpdateEntry> persistentBlockUpdates;
    std::vector<PersistentItemUpdateEntry>  persistentItemUpdates;
    std::vector<ReplayCameraOffsetEvent>    cameraOffsets;
    std::vector<ReplayLocalViewSample>      localViewSamples;
    std::vector<RecordedMemorySound>        memorySounds;
    std::vector<ReplayModRecordEvent>       modEvents;
    std::vector<SeekTraceKind>              seekTrace;

    bool inBulkSeekMode{false};
    int  clearPendingDispatchesCalls{0};
    int  syncPreviewAfterSeekCalls{0};

    std::optional<double> lastTimeOfDayOverride;
    ReplayWeatherMode     lastWeatherOverride{ReplayWeatherMode::Recorded};
    bool                  solidSkyEnabled{false};
    uint32_t              solidSkyColor{0};
    SceneVisibility       lastVisibility;
    uint64_t              lastSubjectGeneration{0};
    int                   applyEntityVisibilityCalls{0};
    int                   clearEntityVisibilityCalls{0};
    int                   invalidateEntityVisibilityCalls{0};
};

[[nodiscard]] std::filesystem::path
recordTwoChunkFullArchive(std::filesystem::path const& replaysDir, bool includeAllV1Actions, int ticksPerChunk = 3) {
    game::fake::ScopedFakeContext context;
    auto&                         ctx = context.get();
    if (!game::isOk(game::client::probeStartup(ctx))) return {};
    auto const session = prepareRecordingSession(ctx);
    auto       inputs  = makeRecordingInputs(session, includeAllV1Actions);
    game::fake::setRecordingInputs(ctx, inputs);
    auto const&      initial = inputs.initialSnapshot->context;
    game::CameraPose pose{
        {initial.x, initial.y, initial.z},
        initial.yaw,
        initial.pitch,
        0.0f,
        initial.fov,
        true
    };
    RecordingEngine recorder(ctx, replaysDir);
    // Reserve the last tick of the second chunk for the closing tick.
    recorder.setChunkDurationTicks(ticksPerChunk);
    recorder.openIngress();
    if (!game::isOk(game::client::installIngress(ctx, recorder.makeIngressCallbacks()))) return {};

    std::string err;
    if (!recorder.startRecording(&err)) return {};

    std::array<uint8_t, 4> const soundBytes{0x52, 0x49, 0x46, 0x46};
    std::array<uint8_t, 3> const statePayload{0x10, 0x20, 0x30};
    std::array<uint8_t, 2> const eventPayload{0xAA, 0xBB};

    for (int tick = 0; tick < 2 * ticksPerChunk - 1; ++tick) {
        pose.position.x += 1.5f;
        pose.yaw        += 5.0f;
        pose.pitch      += 1.0f;

        game::fake::setLiveCameraPose(ctx, pose);
        auto& delta = inputs.liveDelta;
        delta       = {};
        delta.packets.push_back(
            game::SerializedPacketData{PacketIds::UpdateBlock, "live_block_tick_" + std::to_string(tick)}
        );
        delta.entityMoves.push_back(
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

        if (includeAllV1Actions) {
            delta.cameraSample = game::RecordingTickDeltaData::CameraSample{
                .offsetX   = 0.1f * static_cast<float>(tick + 1),
                .offsetY   = 1.62f,
                .offsetZ   = -0.2f * static_cast<float>(tick + 1),
                .fov       = 75.0f + static_cast<float>(tick),
                .hasView   = true,
                .viewX     = pose.position.x,
                .viewY     = pose.position.y,
                .viewZ     = pose.position.z,
                .viewYaw   = pose.yaw,
                .viewPitch = pose.pitch,
            };

            if (tick == 0 || tick == 1) {
                delta.persistentChunks.push_back("persistent_chunk_tick_" + std::to_string(tick));
                delta.persistentBlockDimension = session.dimensionId;
                delta.persistentBlockUpdates.push_back(
                    game::PersistentBlockUpdateData{
                        .x        = 1 + tick,
                        .y        = 65,
                        .z        = -2,
                        .layer    = 0u,
                        .blockNbt = "block_nbt_" + std::to_string(tick),
                    }
                );
                delta.persistentItemUpdates.push_back(
                    game::PersistentItemUpdateData{
                        .actorUniqueId  = 5001,
                        .actorRuntimeId = 5001u,
                        .slot           = game::PersistentItemSlotKind::MainHand,
                        .wasNonEmpty    = true,
                        .itemNbt        = "item_nbt_" + std::to_string(tick),
                    }
                );
            }

            recorder.recordMemorySound(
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
            (void)recorder.recordModData("test_mod:state", 0u, 1u, 5001, statePayload);
            (void)recorder.recordModData("test_mod:event", 1u, 1u, 5001, eventPayload);
            game::fake::emitLocalViewFrame(ctx, 0.5f);
        }

        game::fake::setRecordingInputs(ctx, inputs);
        game::fake::emitClientTick(ctx, {.tickIndex = static_cast<uint64_t>(tick + 1), .guard = session.guard});
    }
    inputs.liveDelta = {};
    game::fake::setRecordingInputs(ctx, std::move(inputs));

    std::filesystem::path savedPath;
    bool const            saved = recorder.stopAndSave(&savedPath, &err);
    EXPECT_TRUE(game::isOk(game::client::detachIngress(ctx)));
    EXPECT_TRUE(game::isOk(game::client::quiesceCallbacks(ctx)));
    recorder.closeIngress();
    return saved ? savedPath : std::filesystem::path{};
}

TEST(ReplayEngineTest, RecordToReplayFullRoundTripDispatchesAllV1Actions) {
    ScopedTempDir    temp("replay_full_roundtrip");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path const savedPath = recordTwoChunkFullArchive(replaysDir, true);
    ASSERT_FALSE(savedPath.empty());
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);

    ASSERT_TRUE(replay.start(savedPath));
    EXPECT_TRUE(replay.isActive());
    EXPECT_TRUE(replay.isReplayWorldReady());
    EXPECT_GE(replay.getTotalTicks(), 5);
    EXPECT_TRUE(replay.isPaused());
    ASSERT_TRUE(replay.setPaused(false));

    int const totalTicks = replay.getTotalTicks();
    for (int i = 0; i < totalTicks - 1; ++i) {
        replay.tickFrame(0.05f);
    }

    EXPECT_FALSE(replayBackend.beginSnapshotChunks.empty());
    EXPECT_EQ(replayBackend.beginSnapshotChunks.front(), 0);
    EXPECT_FALSE(replayBackend.endSnapshotChunks.empty());
    EXPECT_EQ(replayBackend.endSnapshotChunks.front(), 0);

    // Configuration packet deduplicated across chunks: StartGame applied once.
    EXPECT_EQ(replayBackend.configPackets.size(), 1u);
    if (!replayBackend.configPackets.empty()) {
        EXPECT_EQ(replayBackend.configPackets[0].packetId, PacketIds::StartGame);
        EXPECT_EQ(replayBackend.configPackets[0].payload, "config_start_game");
    }

    bool sawFullChunk   = false;
    bool sawSubChunk    = false;
    bool sawUpdateBlock = false;
    for (auto const& pkt : replayBackend.gamePackets) {
        if (pkt.packetId == PacketIds::FullChunkData) {
            sawFullChunk = true;
        } else if (pkt.packetId == PacketIds::SubChunkPacket) {
            sawSubChunk = true;
        } else if (pkt.packetId == PacketIds::UpdateBlock) {
            sawUpdateBlock = true;
        }
    }
    EXPECT_TRUE(sawFullChunk);
    EXPECT_TRUE(sawSubChunk);
    EXPECT_TRUE(sawUpdateBlock);

    EXPECT_FALSE(replayBackend.localPlayerPayloads.empty());
    EXPECT_GE(replayBackend.entityMoves.size(), 4u);
    EXPECT_FALSE(replayBackend.cameraOffsets.empty());
    EXPECT_FALSE(replayBackend.localViewSamples.empty());

    ASSERT_FALSE(replayBackend.memorySounds.empty());
    EXPECT_EQ(replayBackend.memorySounds.front().soundName, "custom.sound.hit");
    EXPECT_EQ(replayBackend.memorySounds.front().blobCopy, (std::vector<uint8_t>{0x52, 0x49, 0x46, 0x46}));

    bool sawStateMod = false;
    bool sawEventMod = false;
    for (auto const& ev : replayBackend.modEvents) {
        if (ev.channelName == "test_mod:state" && ev.kind == 0u) {
            sawStateMod = true;
        } else if (ev.channelName == "test_mod:event" && ev.kind == 1u) {
            sawEventMod = true;
        }
    }
    EXPECT_TRUE(sawStateMod);
    EXPECT_TRUE(sawEventMod);

    EXPECT_TRUE(replayBackend.persistentChunks.empty());
    EXPECT_TRUE(replayBackend.persistentBlockUpdates.empty());
    EXPECT_TRUE(replayBackend.persistentItemUpdates.empty());

    // Seeking into chunk 1 reloads its snapshot without re-applying identical config packets.
    replay.requestSeek(totalTicks - 1);
    replay.tickFrame(0.0f);
    EXPECT_EQ(replayBackend.configPackets.size(), 1u);

    replay.requestStop();

    host.protocolVersion = 945;
    FakeReplayBackend crossVersionBackend;
    ReplayEngine      crossVersionReplay(crossVersionBackend);
    ASSERT_TRUE(crossVersionReplay.start(savedPath));
    ASSERT_TRUE(crossVersionReplay.setPaused(false));
    for (int i = 0; i < totalTicks; ++i) {
        crossVersionReplay.tickFrame(0.05f);
    }
    EXPECT_GE(crossVersionBackend.persistentChunks.size(), 2u);
    EXPECT_FALSE(crossVersionBackend.persistentBlockUpdates.empty());
    EXPECT_FALSE(crossVersionBackend.persistentItemUpdates.empty());
    crossVersionReplay.requestStop();
}

TEST(ReplayEngineTest, SeekForwardAndBackwardAcrossChunksCoalescesEntityMoves) {
    ScopedTempDir    temp("replay_seek_coalesce");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    // Reload chunk 1, coalesce its first five moves, then replay the final 40 individually.
    constexpr int               ticksPerChunk = 48;
    constexpr int               targetTick    = ticksPerChunk + 45;
    std::filesystem::path const savedPath     = recordTwoChunkFullArchive(replaysDir, false, ticksPerChunk);
    ASSERT_FALSE(savedPath.empty());

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);
    ASSERT_TRUE(replay.start(savedPath));
    ASSERT_GT(replay.getTotalTicks(), targetTick);

    replayBackend.resetSeekTelemetry();
    replay.requestSeek(targetTick);
    EXPECT_TRUE(replay.isSeekPending());
    replay.tickFrame(0.0f);
    EXPECT_FALSE(replay.isSeekPending());
    EXPECT_EQ(replay.getCurrentTick(), targetTick);

    // Verify ordering: setBulkSeekMode(true) -> coalesced applyEntityMoves -> setBulkSeekMode(false) ->
    // onSeekFinished -> syncPreviewAfterSeek.
    auto const& trace = replayBackend.seekTrace;
    auto const  onIt  = std::find(trace.begin(), trace.end(), FakeReplayBackend::SeekTraceKind::BulkSeekOn);
    ASSERT_NE(onIt, trace.end());
    auto const movesIt = std::find(onIt, trace.end(), FakeReplayBackend::SeekTraceKind::EntityMoves);
    ASSERT_NE(movesIt, trace.end());
    auto const offIt = std::find(movesIt, trace.end(), FakeReplayBackend::SeekTraceKind::BulkSeekOff);
    ASSERT_NE(offIt, trace.end());
    auto const finishedIt = std::find(offIt, trace.end(), FakeReplayBackend::SeekTraceKind::SeekFinished);
    ASSERT_NE(finishedIt, trace.end());
    auto const syncIt = std::find(finishedIt, trace.end(), FakeReplayBackend::SeekTraceKind::SyncPreview);
    EXPECT_NE(syncIt, trace.end());

    EXPECT_EQ(std::count(trace.begin(), trace.end(), FakeReplayBackend::SeekTraceKind::EntityMoves), 1);
    ASSERT_EQ(replayBackend.coalescedSeekMoves.size(), 1u);
    EXPECT_EQ(replayBackend.coalescedSeekMoves[0].actorUniqueId, 5001);
    // Tick 52 is the last bulk sample; ticks 53..92 are inside the preview window.
    EXPECT_NEAR(replayBackend.coalescedSeekMoves[0].x, 72.0f, 1e-3f);
    EXPECT_EQ(
        std::count_if(
            replayBackend.entityMoves.begin(),
            replayBackend.entityMoves.end(),
            [](auto const& move) { return move.actorUniqueId == 5001 && move.x > 72.0f; }
        ),
        40
    );
    EXPECT_EQ(replayBackend.syncPreviewAfterSeekCalls, 1);

    // Seek backward to tick 1: must reload chunk 0 snapshot.
    replayBackend.resetSeekTelemetry();
    replay.requestSeek(1);
    replay.tickFrame(0.0f);
    EXPECT_EQ(replay.getCurrentTick(), 1);
    EXPECT_FALSE(replayBackend.beginSnapshotChunks.empty());
    EXPECT_EQ(replayBackend.beginSnapshotChunks.front(), 0);
    EXPECT_FALSE(replayBackend.endSnapshotChunks.empty());
    EXPECT_EQ(replayBackend.endSnapshotChunks.front(), 0);

    replay.requestStop();
}

TEST(ReplayEngineTest, DimensionTransitionTicksReportedFromRecordedArchive) {
    ScopedTempDir    temp("replay_dim_transitions");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    game::fake::ScopedFakeContext context;
    auto&                         ctx = context.get();
    ASSERT_TRUE(game::isOk(game::client::probeStartup(ctx)));
    auto session = prepareRecordingSession(ctx);
    game::fake::setRecordingInputs(ctx, makeRecordingInputs(session, false));
    RecordingEngine recorder(ctx, replaysDir);
    recorder.openIngress();
    ASSERT_TRUE(game::isOk(game::client::installIngress(ctx, recorder.makeIngressCallbacks())));

    std::string err;
    ASSERT_TRUE(recorder.startRecording(&err)) << err;
    game::fake::emitClientTick(ctx, {.tickIndex = 1, .guard = session.guard});
    game::fake::emitClientTick(ctx, {.tickIndex = 2, .guard = session.guard});

    session.dimensionId = session.guard.dimensionId = 1;
    session.dimensionMinHeight                      = 0;
    session.dimensionMaxHeight                      = 128;
    session.dimensionName                           = "minecraft:nether";
    game::fake::setRecordingInputs(ctx, makeRecordingInputs(session, false));
    game::fake::emitSessionChanged(ctx, session);
    game::fake::emitClientTick(ctx, {.tickIndex = 3, .guard = session.guard});
    game::fake::emitClientTick(ctx, {.tickIndex = 4, .guard = session.guard});

    std::filesystem::path savedPath;
    ASSERT_TRUE(recorder.stopAndSave(&savedPath, &err)) << err;
    ASSERT_TRUE(game::isOk(game::client::detachIngress(ctx)));
    ASSERT_TRUE(game::isOk(game::client::quiesceCallbacks(ctx)));
    recorder.closeIngress();

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);
    ASSERT_TRUE(replay.start(savedPath));

    EXPECT_FALSE(replay.getDimensionTransitionTicks().empty());

    replay.requestStop();
}

TEST(ReplayEngineTest, RuntimeBackendModePlaysBackAndForwardsEnvAndVisibility) {
    ScopedTempDir    temp("replay_env_visibility");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path const savedPath = recordTwoChunkFullArchive(replaysDir, false);
    ASSERT_FALSE(savedPath.empty());

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);

    ASSERT_TRUE(replay.start(savedPath));
    EXPECT_TRUE(replay.isActive());
    EXPECT_TRUE(replay.hasJoinedReplayWorld());
    EXPECT_TRUE(replay.isReplayWorldReady());

    replay.setTimeOfDayOverride(12000.0);
    ASSERT_TRUE(replayBackend.lastTimeOfDayOverride.has_value());
    EXPECT_DOUBLE_EQ(*replayBackend.lastTimeOfDayOverride, 12000.0);
    replay.setTimeOfDayOverride(std::nullopt);
    EXPECT_FALSE(replayBackend.lastTimeOfDayOverride.has_value());

    replay.setWeatherOverride(ReplayWeatherMode::Rain);
    EXPECT_EQ(replayBackend.lastWeatherOverride, ReplayWeatherMode::Rain);

    replay.setSolidSky(true, 0xFF112233u);
    EXPECT_TRUE(replayBackend.solidSkyEnabled);
    EXPECT_EQ(replayBackend.solidSkyColor, 0xFF112233u);

    SceneVisibility visibility;
    visibility.hidePlayers = true;
    visibility.setHidden("entity:5001", true);
    replay.applyEntityVisibility(visibility, 7u);
    EXPECT_EQ(replayBackend.applyEntityVisibilityCalls, 1);
    EXPECT_EQ(replayBackend.lastSubjectGeneration, 7u);
    EXPECT_EQ(replayBackend.lastVisibility, visibility);

    replay.clearEntityVisibility();
    EXPECT_EQ(replayBackend.clearEntityVisibilityCalls, 1);

    replay.invalidateEntityVisibility();
    EXPECT_EQ(replayBackend.invalidateEntityVisibilityCalls, 1);

    EXPECT_TRUE(replay.setPaused(true));
    EXPECT_TRUE(replay.isPaused());
    int const pausedTick = replay.getCurrentTick();
    replay.tickFrame(0.05f);
    EXPECT_EQ(replay.getCurrentTick(), pausedTick);

    EXPECT_TRUE(replay.setPaused(false));
    EXPECT_FALSE(replay.isPaused());
    replay.tickFrame(0.05f);
    EXPECT_EQ(replay.getCurrentTick(), pausedTick + 1);

    replay.setPlaybackSpeed(2.0f);
    EXPECT_NEAR(replay.getPlaybackSpeed(), 2.0f, 1e-4f);

    replayBackend.resetSeekTelemetry();
    EXPECT_TRUE(replay.requestReloadCurrentReplay(2));
    EXPECT_GE(replayBackend.clearPendingDispatchesCalls, 1);
    EXPECT_EQ(replay.getCurrentTick(), 2);
    EXPECT_EQ(replayBackend.syncPreviewAfterSeekCalls, 1);

    replay.requestStop();
    EXPECT_FALSE(replay.isActive());
    EXPECT_FALSE(replay.hasJoinedReplayWorld());
    EXPECT_GE(replayBackend.leaveWorldCalls, 1);
}

TEST(ReplayEngineTest, PreviewAudioHooksReflectStateAndResetClipMuteOnStop) {
    audio::preview::resetState();

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);

    audio::preview::setVolume(0.35f);
    audio::preview::setMuted(true);
    EXPECT_NEAR(replay.previewAudioVolume(), 0.35f, 1e-5f);
    EXPECT_TRUE(replay.isPreviewAudioMuted());

    replay.setPreviewClipMuted(true);
    EXPECT_TRUE(audio::preview::isClipMuted());

    replay.stopExternalAudioPreview();
    replay.requestStop();
    EXPECT_FALSE(audio::preview::isClipMuted());
    EXPECT_NEAR(replay.previewAudioVolume(), 0.35f, 1e-5f);
    EXPECT_TRUE(replay.isPreviewAudioMuted());

    audio::preview::resetState();
}

[[nodiscard]] std::vector<uint8_t> toZipBytes(std::string_view text) {
    return std::vector<uint8_t>(text.begin(), text.end());
}

void writeSyntheticTwoChunkArchive(
    std::filesystem::path const& archivePath,
    LibzipArchive&               zip,
    bool                         chunk1ForcePlaySnapshot
) {
    namespace ActionNames = core::action::ActionNames;

    auto buildChunk = [](int32_t                     dimensionId,
                         std::string_view            dimensionName,
                         bool                        includeStartGame,
                         std::string_view            channelName,
                         std::vector<uint8_t> const& modPayload,
                         std::string_view            tick0PacketPayload,
                         std::string_view            tick1PacketPayload) {
        core::format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(
            PlaybackSnapshotContext{
                .dimensionId   = dimensionId,
                .dimensionName = std::string(dimensionName),
            }
        );
        if (includeStartGame) {
            writer.writeConfigurationPacket(PacketIds::StartGame, "config_start_game");
        }
        std::array<core::format::ModChannelDictEntry, 1> const dictEntries{
            core::format::ModChannelDictEntry{1u, 0u, 1u, std::string(channelName)},
        };
        writer.startAction(ActionNames::ModChannelDict);
        core::format::writeModChannelDict(writer.stream(), dictEntries);
        writer.finishAction(ActionNames::ModChannelDict);
        writer.endSnapshot();

        if (!tick0PacketPayload.empty()) {
            writer.writeGamePacket(PacketIds::UpdateBlock, tick0PacketPayload);
        }
        writer.startAction(ActionNames::ModData);
        core::format::writeModData(writer.stream(), core::format::ModDataEntry{1u, false, 5001, modPayload});
        writer.finishAction(ActionNames::ModData);
        writer.writeNextTick();

        if (!tick1PacketPayload.empty()) {
            writer.writeGamePacket(PacketIds::UpdateBlock, tick1PacketPayload);
        }
        writer.writeNextTick();
        return writer.popBuffer();
    };

    std::string const chunk0Bytes =
        buildChunk(0, "minecraft:overworld", true, "mod:a", {0x01}, "chunk0_tick0", "chunk0_tick1");
    std::string const chunk1Bytes = buildChunk(
        chunk1ForcePlaySnapshot ? 1 : 0,
        chunk1ForcePlaySnapshot ? "minecraft:nether" : "minecraft:overworld",
        false,
        "mod:b",
        {0x02},
        "chunk1_tick0",
        "chunk1_tick1"
    );

    core::format::PlaybackMeta meta;
    meta.schemaVersion   = core::format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "synthetic-two-chunk-uuid";
    meta.name            = "SyntheticTwoChunk";
    meta.worldName       = "SyntheticWorld";
    meta.totalTicks      = 4;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert_or_assign("chunk_0.bin", core::format::PlaybackChunkMeta{2, false});
    meta.chunks.insert_or_assign("chunk_1.bin", core::format::PlaybackChunkMeta{2, chunk1ForcePlaySnapshot});

    std::string zipErr;
    ASSERT_TRUE(zip.writeArchive(
        archivePath,
        {
            ports::ZipWriteEntry{"metadata.json", toZipBytes(meta.toJson())},
            ports::ZipWriteEntry{"chunk_0.bin",   toZipBytes(chunk0Bytes)  },
            ports::ZipWriteEntry{"chunk_1.bin",   toZipBytes(chunk1Bytes)  },
    },
        zipErr
    )) << zipErr;
}

TEST(ReplayEngineTest, DetectsEmbeddedPackWithoutPacketDeclarations) {
    ScopedTempDir    temp("replay_embedded_pack");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zip;
    auto const             path = temp.child("embedded.playback");
    writeSyntheticTwoChunkArchive(path, zip.get(), false);
    std::string err;
    ASSERT_TRUE(zip.get().replaceEntry(
        path,
        "resource_packs/index.json",
        R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})",
        err
    )) << err;
    FakeReplayBackend backend;
    ReplayEngine      replay(backend);
    ASSERT_TRUE(replay.start(path));
    EXPECT_TRUE(replay.replayHasServerResourcePacks());
}

TEST(ReplayEngineTest, RejectsMalformedAndOverLimitPackIndexes) {
    ScopedTempDir    temp("replay_bad_index");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zip;
    auto const             path = temp.child("bad_index.playback");
    writeSyntheticTwoChunkArchive(path, zip.get(), false);
    // Valid JSON beyond the read limit must not be mistaken for an absent index.
    for (auto const& index : {std::string("{"), std::string(4u * 1024u * 1024u, ' ') + R"({"packs":[]})"}) {
        std::string err;
        ASSERT_TRUE(zip.get().replaceEntry(path, "resource_packs/index.json", index, err)) << err;
        FakeReplayBackend backend;
        ReplayEngine      replay(backend);
        EXPECT_FALSE(replay.start(path)) << index.size();
    }
}

TEST(ReplayEngineTest, BrokenModernChunkNeverInvokesLegacyLoader) {
    ScopedTempDir    temp("replay_broken_modern");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zip;
    auto const             path = temp.child("broken.playback");
    writeSyntheticTwoChunkArchive(path, zip.get(), false);
    std::string err;
    ASSERT_TRUE(zip.get().replaceEntry(path, "chunk_0.bin", "bad", err)) << err;
    bool              legacyCalled = false;
    FakeReplayBackend backend;
    ReplayEngine      replay(backend);
    replay.setLegacyReplayLoader([&](auto&&...) {
        legacyCalled = true;
        return false;
    });
    EXPECT_FALSE(replay.start(path));
    EXPECT_FALSE(legacyCalled);
}

TEST(ReplayEngineTest, SequentialPlaybackReloadsSnapshotModChannelDictAcrossChunks) {
    ScopedTempDir    temp("replay_seq_mod_dict");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const archivePath = temp.child("seq_mod_dict.playback");
    writeSyntheticTwoChunkArchive(archivePath, zipPort.get(), false);

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);

    ASSERT_TRUE(replay.start(archivePath));
    EXPECT_TRUE(replay.isPaused());
    ASSERT_TRUE(replay.setPaused(false));
    for (int i = 0; i < replay.getTotalTicks() - 1; ++i) {
        replay.tickFrame(0.05f);
    }

    bool sawModA = false;
    bool sawModB = false;
    for (auto const& ev : replayBackend.modEvents) {
        if (ev.channelName == "mod:a" && ev.payload == std::vector<uint8_t>{0x01}) {
            sawModA = true;
        }
        if (ev.channelName == "mod:b" && ev.payload == std::vector<uint8_t>{0x02}) {
            sawModB = true;
        }
        EXPECT_FALSE(ev.channelName == "mod:a" && ev.payload == std::vector<uint8_t>{0x02});
    }
    EXPECT_TRUE(sawModA);
    EXPECT_TRUE(sawModB);
}

TEST(ReplayEngineTest, SequentialPlaybackDispatchesForcedSnapshotAcrossChunks) {
    ScopedTempDir    temp("replay_seq_forced_snapshot");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::filesystem::path const archivePath = temp.child("seq_forced_snapshot.playback");
    writeSyntheticTwoChunkArchive(archivePath, zipPort.get(), true);

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);

    ASSERT_TRUE(replay.start(archivePath));
    EXPECT_TRUE(replay.isPaused());
    ASSERT_TRUE(replay.setPaused(false));
    EXPECT_EQ(replayBackend.beginSnapshotChunks, (std::vector<int32_t>{0}));
    EXPECT_EQ(replayBackend.endSnapshotChunks, (std::vector<int32_t>{0}));

    for (int i = 0; i < replay.getTotalTicks() - 1; ++i) {
        replay.tickFrame(0.05f);
    }

    EXPECT_EQ(replayBackend.beginSnapshotChunks, (std::vector<int32_t>{0, 1}));
    EXPECT_EQ(replayBackend.endSnapshotChunks, (std::vector<int32_t>{0, 1}));

    bool sawChunk1Tick0 = false;
    for (auto const& pkt : replayBackend.gamePackets) {
        if (pkt.packetId == PacketIds::UpdateBlock && pkt.payload == "chunk1_tick0") {
            sawChunk1Tick0 = true;
        }
    }
    EXPECT_TRUE(sawChunk1Tick0);
}

TEST(ReplayEngineTest, SeekAcrossChunksDispatchesModBaselineAndRecordWithExactTick) {
    namespace ActionNames = core::action::ActionNames;

    ScopedTempDir    temp("replay_seek_mod_tick");
    FakePlatformHost host(temp.path());
    host.gameVersion     = "1.26.60";
    host.protocolVersion = 944;
    ScopedFakePlatformHost scopedHost(host);
    ScopedLibzipPort       zipPort;

    std::array<core::format::ModChannelDictEntry, 1> const dictEntries{
        core::format::ModChannelDictEntry{1u, 0u, 1u, "test_mod:state"},
    };

    std::string chunk0Bytes;
    {
        core::format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(
            PlaybackSnapshotContext{
                .dimensionId   = 0,
                .dimensionName = "minecraft:overworld",
            }
        );
        writer.writeConfigurationPacket(PacketIds::StartGame, "config_start_game");
        writer.startAction(ActionNames::ModChannelDict);
        core::format::writeModChannelDict(writer.stream(), dictEntries);
        writer.finishAction(ActionNames::ModChannelDict);
        writer.endSnapshot();
        for (int i = 0; i < 5; ++i) {
            writer.writeNextTick();
        }
        chunk0Bytes = writer.popBuffer();
    }

    std::string chunk1Bytes;
    {
        core::format::PlaybackChunkWriter writer;
        writer.writeHeader();
        writer.startSnapshot();
        writer.writeSnapshotContext(
            PlaybackSnapshotContext{
                .dimensionId   = 0,
                .dimensionName = "minecraft:overworld",
            }
        );
        writer.startAction(ActionNames::ModChannelDict);
        core::format::writeModChannelDict(writer.stream(), dictEntries);
        writer.finishAction(ActionNames::ModChannelDict);
        std::array<core::format::ModDataEntry, 1> const baselineEntries{
            core::format::ModDataEntry{1u, true, 5001, {0xAA}},
        };
        writer.startAction(ActionNames::ModStateBaseline);
        core::format::writeModStateBaseline(writer.stream(), baselineEntries);
        writer.finishAction(ActionNames::ModStateBaseline);
        writer.endSnapshot();

        writer.startAction(ActionNames::ModData);
        core::format::writeModData(writer.stream(), core::format::ModDataEntry{1u, false, 5001, {0xBB}});
        writer.finishAction(ActionNames::ModData);
        writer.writeNextTick();
        writer.writeNextTick();
        chunk1Bytes = writer.popBuffer();
    }

    core::format::PlaybackMeta meta;
    meta.schemaVersion   = core::format::PlaybackMeta::SchemaVersion;
    meta.replayUuid      = "synthetic-mod-tick-uuid";
    meta.name            = "SyntheticModTick";
    meta.worldName       = "SyntheticWorld";
    meta.totalTicks      = 7;
    meta.gameVersion     = "1.26.60";
    meta.protocolVersion = 944;
    meta.chunks.insert_or_assign("chunk_0.bin", core::format::PlaybackChunkMeta{5, false});
    meta.chunks.insert_or_assign("chunk_1.bin", core::format::PlaybackChunkMeta{2, false});

    std::filesystem::path const archivePath = temp.child("mod_tick.playback");
    std::string                 zipErr;
    ASSERT_TRUE(zipPort.get().writeArchive(
        archivePath,
        {
            ports::ZipWriteEntry{"metadata.json", toZipBytes(meta.toJson())},
            ports::ZipWriteEntry{"chunk_0.bin",   toZipBytes(chunk0Bytes)  },
            ports::ZipWriteEntry{"chunk_1.bin",   toZipBytes(chunk1Bytes)  },
    },
        zipErr
    )) << zipErr;

    FakeReplayBackend replayBackend;
    ReplayEngine      replay(replayBackend);
    ASSERT_TRUE(replay.start(archivePath));
    EXPECT_TRUE(replay.isPaused());
    ASSERT_TRUE(replay.setPaused(false));

    replayBackend.modEvents.clear();
    replay.requestSeek(5);
    replay.tickFrame(0.0f);
    EXPECT_TRUE(replay.isPaused());
    ASSERT_TRUE(replay.setPaused(false));
    replay.tickFrame(0.05f);

    bool sawBaseline = false;
    bool sawTick5    = false;
    for (auto const& ev : replayBackend.modEvents) {
        if (ev.channelName == "test_mod:state" && ev.isBaseline) {
            sawBaseline = true;
            EXPECT_EQ(ev.tick, 5);
            EXPECT_EQ(ev.payload, (std::vector<uint8_t>{0xAA}));
        } else if (ev.channelName == "test_mod:state" && !ev.isBaseline && ev.payload == std::vector<uint8_t>{0xBB}) {
            sawTick5 = true;
            EXPECT_EQ(ev.tick, 5);
        }
    }
    EXPECT_TRUE(sawBaseline);
    EXPECT_TRUE(sawTick5);
}

TEST(ReplayWorldLifecycleTest, ForwardsNativeSpecWithoutWritingLevelDat) {
    ReplayWorldSpec spec{};
    spec.levelName        = "Native Launch";
    spec.useVoidGenerator = true;
    spec.spawnX           = 11;
    spec.spawnY           = 64;
    spec.spawnZ           = -3;
    spec.randomSeed       = 0x5EEDC0DELL;

    playback::testing::ScopedTempDir temp("replay_native_launch");

    FakeGameRuntime runtime;
    runtime.caps.worldLaunch = true;
    runtime.worldsRoot       = temp.path();
    runtime.inWorld          = false;
    runtime.inServer         = false;

    ReplayWorldLifecycle lifecycle;
    auto const           outcome = lifecycle.beginReplayWorld(runtime, spec);
    EXPECT_TRUE(outcome.ok);
    EXPECT_FALSE(lifecycle.hasJoinedReplayWorld());
    ASSERT_EQ(runtime.launchedWorlds.size(), 1u);
    EXPECT_TRUE(isReplayWorldId(runtime.launchedWorlds.front().first));
    EXPECT_EQ(runtime.lastLaunchedLevelName, spec.levelName);
    ASSERT_TRUE(runtime.lastLaunchedSpec.has_value());
    EXPECT_EQ(runtime.lastLaunchedSpec->levelName, spec.levelName);
    EXPECT_EQ(runtime.lastLaunchedSpec->useVoidGenerator, true);
    EXPECT_EQ(runtime.lastLaunchedSpec->spawnX, 11);
    EXPECT_EQ(runtime.lastLaunchedSpec->spawnY, 64);
    EXPECT_EQ(runtime.lastLaunchedSpec->spawnZ, -3);
    EXPECT_EQ(runtime.lastLaunchedSpec->randomSeed, spec.randomSeed);

    std::error_code ec;
    bool            wroteLevelDat = false;
    if (std::filesystem::exists(temp.path(), ec)) {
        for (std::filesystem::recursive_directory_iterator it(temp.path(), ec), end; !ec && it != end;
             it.increment(ec)) {
            if (it->path().filename() == "level.dat") {
                wroteLevelDat = true;
                break;
            }
        }
    }
    EXPECT_FALSE(wroteLevelDat);
}

} // namespace
} // namespace playback
