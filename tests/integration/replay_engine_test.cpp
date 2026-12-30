#include "playback/audio/PreviewAudio.h"
#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/AsyncArchiveWriter.h"
#include "playback/core/format/ByteBuffer.h"
#include "playback/core/format/PersistentChunkCodec.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/format/PlaybackMeta.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/protocol/BedrockWireCodec.h"
#include "playback/core/protocol/PacketCodec.h"
#include "playback/core/model/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/core/replay/ReplayWeatherMode.h"
#include "playback/core/model/ReplayWorldSpec.h"
#include "playback/core/replay/Replayer.h"
#include "playback/integration/ModDataRegistry.h"
#include "playback/io/ZipArchive.h"
#include "playback/utils/PathUtf8.h"
#include "testing/playback_archive_writer.h"
#include "testing/replay_tick_driver.h"
#include <fstream>
#include <iterator>

#include "fakes/FakeGame.h"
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
using core::format::PlaybackSnapshotContext;
namespace PacketIds = core::protocol::PacketIds;
using core::model::SceneVisibility;
using core::replay::isReplayWorldId;
using core::replay::Replayer;
using core::replay::ReplayWeatherMode;
using core::replay::ReplayWorldSpec;
using testing::ScopedTempDir;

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

namespace fake = game::fake;

std::string startGamePayload() {
    ByteBuffer bytes;
    bytes.writeVarInt64(core::protocol::kRecordedPlayerUniqueId);
    bytes.writeUnsignedVarInt64(core::protocol::kRecordedPlayerRuntimeId);
    bytes.writeVarInt(1);
    for (float v : {10.f, 70.f, -20.f, 10.f, 45.f}) bytes.writeFloat(v);
    return std::string(bytes.view());
}

std::string dimensionDataPayload() {
    ByteBuffer bytes;
    bytes.writeUnsignedVarInt(1);
    bytes.writeString("minecraft:overworld");
    bytes.writeVarInt(320);
    bytes.writeVarInt(-64);
    bytes.writeVarInt(1);
    return std::string(bytes.view());
}

std::string persistentColumn(int x) {
    core::format::PersistentChunkColumn column;
    column.chunkX                                      = x;
    column.biomesAndBorders                            = "biomes";
    column.minimumSubChunkY                            = 4;
    column.subChunks.emplace_back().serializedSubChunk = "section";
    return core::format::encodePersistentChunkColumn(column);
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

std::string localPlayerPayload() {
    auto const                           ctx = makeSnapshotContext(0, "minecraft:overworld");
    core::protocol::MinimalAddPlayerSpec player;
    player.x = ctx.x;
    player.y = ctx.y - core::camera::kPlayerEyeHeight;
    player.z = ctx.z;
    return core::protocol::encodeMinimalAddPlayer(player);
}

struct ModChannel {
    struct Record {
        int64_t              tick;
        bool                 baseline;
        std::vector<uint8_t> payload;
    };
    std::vector<Record> records;
    uint32_t            handle{};

    explicit ModChannel(char const* name, uint32_t kind = 0) {
        PlaybackChannelDesc desc{};
        desc.structSize = sizeof(desc);
        desc.name       = name;
        desc.kind       = kind;
        desc.version    = 1;
        desc.userData   = this;
        desc.onRecord   = [](void* data, PlaybackRecord const* record) {
            auto&  channel = *static_cast<ModChannel*>(data);
            Record copy{record->tick, (record->flags & PLAYBACK_RECORD_BASELINE) != 0, {}};
            if (record->size) copy.payload.assign(record->data, record->data + record->size);
            channel.records.push_back(std::move(copy));
        };
        handle = integration::ModDataRegistry::instance().registerChannel(desc);
        EXPECT_NE(handle, 0u);
    }
    ModChannel(ModChannel const&)            = delete;
    ModChannel& operator=(ModChannel const&) = delete;
    ~ModChannel() { integration::ModDataRegistry::instance().unregisterChannel(handle); }
};

struct ReplayWorld {
    testing::ReplayTestContext fixture;
    game::Context&             ctx{fixture.ctx};
    Replayer                   replay{ctx};

    explicit ReplayWorld(std::filesystem::path const& root, int protocol = 944) {
        fake::setPersistentCodecReady(ctx, true);
        fake::RecordingInputs inputs;
        inputs.protocolVersion = protocol;
        // The snapshot and the two persistent timeline columns must be ready for subchunk injection.
        for (int x = 0; x <= 2; ++x) inputs.columns[{x, 0}].state.loaded = true;
        fake::setRecordingInputs(ctx, std::move(inputs));
        fake::setStoragePaths(ctx, {.cache = core::util::pathToUtf8(root.parent_path() / "cache"),
                                    .worldsRoot = core::util::pathToUtf8(root)});
    }

    void tick() {
        while (fake::runNextTask(ctx)) {}
        testing::driveTick(replay);
        testing::driveUpdate(replay);
        while (fake::runNextTask(ctx)) {}
    }

    bool join() {
        testing::makeReadyReplayWorld(replay);
        while (fake::runNextTask(ctx)) {}
        for (int i = 0; i < 16 && replay.isSeekDrainPending(); ++i) tick();
        return replay.isReplayWorldReady();
    }

    bool start(std::filesystem::path const& path) { return replay.start(path) && join(); }

    void seek(int target) {
        auto const before = replay.seekFinishCount();
        replay.requestSeek(target);
        ASSERT_TRUE(replay.isSeekPending());
        for (int i = 0; i < 128 && replay.isSeekPending(); ++i) tick();
        ASSERT_FALSE(replay.isSeekPending());
        EXPECT_EQ(replay.seekFinishCount(), before + 1);
        EXPECT_EQ(replay.getCurrentTick(), target);
        EXPECT_EQ(replay.appliedTick(), target);
    }

    void playTo(int target) {
        ASSERT_TRUE(replay.setPaused(false));
        for (int i = 0; i < target + 32 && replay.appliedTick() < target; ++i) tick();
        EXPECT_EQ(replay.appliedTick(), target);
    }
};

std::filesystem::path writeMovementArchive(std::filesystem::path const& dir, int ticksPerChunk = 3) {
    core::format::PlaybackArchiveWriter writer;
    writer.begin(
        {.displayName = "Movement", .gameVersion = "1.26.60", .protocolVersion = 944, .ticksPerChunk = ticksPerChunk},
        makeSnapshotContext(0, "minecraft:overworld")
    );
    writer.recordSnapshotPacket(PacketIds::StartGame, startGamePayload());
    writer.recordSnapshotPacket(
        PacketIds::FullChunkData,
        core::protocol::encodeLevelChunkPacket(0, 0, 0, "biomes").payload
    );
    writer.recordCreateLocalPlayer(localPlayerPayload());
    for (int tick = 0; tick < 2 * ticksPerChunk; ++tick) {
        core::format::EntityMoveSample
            move{.actorUniqueId = 5001, .x = 20.f + static_cast<float>(tick), .y = 64.f, .z = -5.f, .onGround = true};
        writer.recordMoveEntities(std::span{&move, 1});
        writer.recordTick();
    }
    auto const  path = dir / "movement.playback";
    std::string error;
    EXPECT_TRUE(writer.finishAndSave(path, &error)) << error;
    return path;
}

// Persistent terrain, sound blobs and mod channels need the production writer's sidecar files.
void writeFullArchive(std::filesystem::path const& path) {
    using core::format::AsyncArchiveWriter;
    using core::format::EntityMoveSample;
    using core::format::PersistentItemSlotKind;
    using core::format::PlaybackChunkMeta;
    using core::format::PlaybackChunkWriter;
    using core::format::PlaybackMeta;

    PlaybackMeta meta;
    meta.name = meta.worldName = "FullArchive";
    meta.replayUuid            = "full-archive-uuid";
    meta.gameVersion           = "1.26.60";
    meta.protocolVersion       = 944;
    meta.storageVersion        = 1;
    meta.totalTicks            = 6;
    AsyncArchiveWriter writer(path.parent_path() / "staging");
    for (int index = 0; index < 2; ++index) {
        ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunk) {
            chunk.startSnapshot();
            chunk.writeSnapshotContext(makeSnapshotContext(0, "minecraft:overworld"));
            chunk.writeConfigurationPacket(PacketIds::StartGame, startGamePayload());
            chunk.writeConfigurationPacket(PacketIds::DimensionDataPacket, dimensionDataPayload());
            chunk.writeCreateLocalPlayer(localPlayerPayload());
        }));
        ASSERT_TRUE(writer.writeGamePackets({
            core::protocol::encodeLevelChunkPacket(0, 0, 0, "biomes"),
            {PacketIds::SubChunkPacket,
             buildSingleEntrySubChunkPacket(0, 0, 4, 0, std::string_view("\x09\x00\x01\x02", 4))}
        }));
        ASSERT_TRUE(writer.writePersistentChunks({persistentColumn(0)}));
        ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunk) { chunk.endSnapshot(); }));
        ASSERT_TRUE(writer.writeGamePackets({
            {PacketIds::UpdateBlock, "live_block"}
        }));
        ASSERT_TRUE(writer.writePersistentChunks({persistentColumn(index + 1)}));
        ASSERT_TRUE(writer.writePersistentBlockUpdates({0, {{1, 65, -2, 0, "block_nbt"}}}));
        ASSERT_TRUE(
            writer.writePersistentItemUpdates({{{5001, 5001, PersistentItemSlotKind::MainHand, true, "item_nbt"}}})
        );
        ASSERT_TRUE(writer.writeModData(
            {
                {1, 0, 1, "test_mod:state"},
                {2, 1, 1, "test_mod:event"}
        },
            {{1, false, 5001, {0x10, 0x20, 0x30}}, {2, false, 5001, {0xAA, 0xBB}}}
        ));
        ASSERT_TRUE(writer.writeMemorySounds({
            {1, "custom.sound.hit", true, 1.f, 16.f, 1.f, 1.f, false, false, "RIFF"}
        }));
        ASSERT_TRUE(writer.submit([](PlaybackChunkWriter& chunk) {
            chunk.writeNextTick();
            EntityMoveSample move{.actorUniqueId = 5001, .x = 20.f, .y = 64.f, .z = -5.f};
            chunk.writeMoveEntities(std::span{&move, 1});
            chunk.writeNextTick();
            chunk.writeNextTick();
        }));
        auto const name = "chunk_" + std::to_string(index) + ".bin";
        meta.chunks.insert_or_assign(name, PlaybackChunkMeta{3, false});
        ASSERT_TRUE(writer.writeReplayChunk(name, meta.toJson()));
    }
    auto const staging = writer.finish();
    ASSERT_FALSE(staging.empty());
    std::vector<io::ZipWriteEntry> entries;
    for (auto const& file : std::filesystem::recursive_directory_iterator(staging)) {
        if (!file.is_regular_file()) continue;
        std::ifstream input(file.path(), std::ios::binary);
        ASSERT_TRUE(input);
        auto& entry = entries.emplace_back();
        entry.name  = file.path().lexically_relative(staging).generic_string();
        entry.data.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
    }
    std::string error;
    ASSERT_TRUE(io::writeArchive(path, entries, error)) << error;
}

TEST(ReplayerTest, FullArchiveRoundTripDispatchesAllV1Actions) {
    ScopedTempDir temp("replay_full_roundtrip");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path const savedPath = replaysDir / "full.playback";
    writeFullArchive(savedPath);
    ASSERT_FALSE(savedPath.empty());
    ASSERT_TRUE(std::filesystem::is_regular_file(savedPath));

    ModChannel  state("test_mod:state");
    ModChannel  event("test_mod:event", 1);
    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    ASSERT_TRUE(world.start(savedPath));
    EXPECT_TRUE(replay.isActive());
    EXPECT_TRUE(replay.isReplayWorldReady());
    EXPECT_GE(replay.getTotalTicks(), 5);
    EXPECT_TRUE(replay.isPaused());
    EXPECT_EQ(replay.currentChunkIndex(), 0);
    auto const totalTicks = replay.getTotalTicks();
    world.playTo(totalTicks - 1);
    auto const actions = fake::actions(world.ctx);
    EXPECT_FALSE(actions.levelChunks.empty());
    EXPECT_FALSE(actions.subChunks.empty());
    auto const sent = fake::traceSentPackets(world.ctx);
    EXPECT_EQ(std::ranges::count(sent, PacketIds::StartGame, &fake::SentPacket::packetId), 0);
    EXPECT_EQ(std::ranges::count(sent, PacketIds::DimensionDataPacket, &fake::SentPacket::packetId), 1);
    EXPECT_GT(std::ranges::count(sent, PacketIds::UpdateBlock, &fake::SentPacket::packetId), 0);
    EXPECT_GT(std::ranges::count(sent, PacketIds::AddPlayer, &fake::SentPacket::packetId), 0);
    EXPECT_FALSE(fake::traceEntityMoves(world.ctx).empty());
    EXPECT_TRUE(replay.sampleRecordedPlayerView({totalTicks - 1, 1}));
    auto const sounds = fake::traceMemorySounds(world.ctx);
    ASSERT_FALSE(sounds.empty());
    EXPECT_EQ(sounds.front().soundName, "custom.sound.hit");
    EXPECT_EQ(sounds.front().bytes, (std::vector<uint8_t>{0x52, 0x49, 0x46, 0x46}));
    ASSERT_FALSE(state.records.empty());
    ASSERT_FALSE(event.records.empty());
    EXPECT_EQ(state.records.front().payload, (std::vector<uint8_t>{0x10, 0x20, 0x30}));
    EXPECT_EQ(event.records.front().payload, (std::vector<uint8_t>{0xAA, 0xBB}));
    EXPECT_FALSE(fake::tracePersistentBlocks(world.ctx).empty());
    EXPECT_TRUE(fake::tracePersistentItems(world.ctx).empty());
    world.seek(1);
    world.seek(totalTicks - 1);
    EXPECT_EQ(
        std::ranges::count(
            fake::traceSentPackets(world.ctx),
            PacketIds::DimensionDataPacket,
            &fake::SentPacket::packetId
        ),
        1
    );
    replay.requestStop();

    ReplayWorld upgraded(temp.child("upgraded"), 945);
    ASSERT_TRUE(upgraded.start(savedPath));
    upgraded.playTo(totalTicks - 1);
    EXPECT_EQ(upgraded.replay.compatibilityReport().mode, core::format::ReplayCompatibilityMode::Upgrade);
    EXPECT_GE(fake::actions(upgraded.ctx).levelChunks.size(), 2u);
    EXPECT_EQ(
        std::ranges::count(
            fake::traceSentPackets(upgraded.ctx), PacketIds::UpdateBlock, &fake::SentPacket::packetId
        ),
        0
    );
    EXPECT_FALSE(fake::tracePersistentBlocks(upgraded.ctx).empty());
    EXPECT_FALSE(fake::tracePersistentItems(upgraded.ctx).empty());
    upgraded.replay.requestStop();
}

TEST(ReplayerTest, SeekForwardAndBackwardAcrossChunksCoalescesEntityMoves) {
    ScopedTempDir temp("replay_seek_coalesce");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    // Reload chunk 1, coalesce its first five moves, then replay the final 40 individually.
    constexpr int               ticksPerChunk = 48;
    constexpr int               targetTick    = ticksPerChunk + 45;
    std::filesystem::path const savedPath     = writeMovementArchive(replaysDir, ticksPerChunk);
    ASSERT_FALSE(savedPath.empty());

    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    ASSERT_TRUE(world.start(savedPath));
    ASSERT_GT(replay.getTotalTicks(), targetTick);
    fake::clearTrace(world.ctx);
    world.seek(targetTick);
    EXPECT_EQ(replay.currentChunkIndex(), 1);
    EXPECT_FALSE(replay.isSeekDrainPending());
    auto const         moves = fake::traceEntityMoves(world.ctx);
    std::vector<float> positions;
    for (auto const& move : moves)
        if (move.actorUniqueId == 5001) positions.push_back(move.x);
    ASSERT_EQ(positions.size(), 41u);
    for (std::size_t i = 0; i < positions.size(); ++i) EXPECT_FLOAT_EQ(positions[i], 72.0f + static_cast<float>(i));
    // Both chunks carry the identical column (0, 0), so snapshot reuse skips redundant re-injection.
    EXPECT_TRUE(fake::actions(world.ctx).levelChunks.empty());
    world.seek(1);
    EXPECT_EQ(replay.currentChunkIndex(), 0);
    EXPECT_TRUE(fake::actions(world.ctx).levelChunks.empty());

    replay.requestStop();
}

TEST(ReplayerTest, WorldDriverPlaysBackAndForwardsEnvAndVisibility) {
    ScopedTempDir temp("replay_env_visibility");

    std::filesystem::path const replaysDir = temp.child("replays");
    std::filesystem::create_directories(replaysDir);

    std::filesystem::path const savedPath = writeMovementArchive(replaysDir);
    ASSERT_FALSE(savedPath.empty());

    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    ASSERT_TRUE(world.start(savedPath));
    EXPECT_TRUE(replay.isActive());
    EXPECT_TRUE(replay.hasJoinedReplayWorld());
    EXPECT_TRUE(replay.isReplayWorldReady());

    replay.setTimeOfDayOverride(12000.0);
    auto const time = fake::activeWorldEnvironment(world.ctx);
    ASSERT_TRUE(time);
    EXPECT_EQ(time->timeOfDay, 12000);
    replay.setTimeOfDayOverride(std::nullopt);
    replay.setWeatherOverride(ReplayWeatherMode::Rain);
    replay.setSolidSky(true, 0xFF112233u);
    auto const env = fake::activeWorldEnvironment(world.ctx);
    ASSERT_TRUE(env);
    EXPECT_EQ(env->rainLevel, 1.0f);
    EXPECT_EQ(env->lightningLevel, 0.0f);
    ASSERT_TRUE(env->solidSkyColor);
    EXPECT_FLOAT_EQ(env->solidSkyColor->x, 17.0f / 255.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->y, 34.0f / 255.0f);
    EXPECT_FLOAT_EQ(env->solidSkyColor->z, 51.0f / 255.0f);

    SceneVisibility visibility;
    visibility.hidePlayers = true;
    visibility.setHidden("entity:5001", true);
    visibility.hideParticles = true;
    fake::clearTrace(world.ctx);
    replay.applyEntityVisibility(visibility, 7u);
    EXPECT_TRUE(fake::replayState(world.ctx).view.visibility.scene.hideParticles);
    replay.invalidateEntityVisibility();
    replay.applyEntityVisibility(visibility, 7u);
    EXPECT_EQ(std::ranges::count(fake::traceSnapshot(world.ctx), "applyPresentation"), 2);
    replay.clearEntityVisibility();
    EXPECT_FALSE(fake::replayState(world.ctx).view.visibility.scene.hideParticles);

    EXPECT_TRUE(replay.setPaused(true));
    EXPECT_TRUE(replay.isPaused());
    int const pausedTick = replay.getCurrentTick();
    world.tick();
    EXPECT_EQ(replay.getCurrentTick(), pausedTick);

    EXPECT_TRUE(replay.setPaused(false));
    EXPECT_FALSE(replay.isPaused());
    world.tick();
    EXPECT_EQ(replay.getCurrentTick(), pausedTick + 1);

    replay.setPlaybackSpeed(2.0f);
    EXPECT_NEAR(replay.getPlaybackSpeed(), 2.0f, 1e-4f);

    ASSERT_TRUE(replay.requestReloadCurrentReplay(2));
    EXPECT_TRUE(replay.hasPendingReload());
    EXPECT_FALSE(replay.isActive());
    auto menu    = game::client::sessionState(world.ctx);
    menu.inWorld = menu.worldReady = menu.networkReady = menu.playerAvailable = false;
    menu.leaveDone         = true;
    menu.clientAvailable   = true;
    menu.onStartMenu       = true;
    menu.screenModelReady  = true;
    menu.scheduledPopCount = 0;
    fake::setSessionState(world.ctx, menu);
    replay.onSessionChanged(menu);
    testing::driveUpdate(replay);
    for (int i = 0; i < 10 && replay.hasPendingReload(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        testing::driveUpdate(replay);
    }
    ASSERT_FALSE(replay.hasPendingReload());
    ASSERT_TRUE(world.join());
    for (int i = 0; i < 32 && replay.isSeekPending(); ++i) world.tick();
    EXPECT_EQ(replay.appliedTick(), 2);

    replay.requestStop();
    EXPECT_FALSE(replay.isActive());
    EXPECT_FALSE(replay.hasJoinedReplayWorld());
    EXPECT_FALSE(fake::replayState(world.ctx).simulation.joined);
}

TEST(ReplayerTest, PreviewAudioHooksReflectStateAndResetClipMuteOnStop) {
    audio::preview::resetState();

    fake::ScopedFakeContext ctx;
    Replayer                replay(*ctx);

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

void writeSyntheticTwoChunkArchive(std::filesystem::path const& archivePath, bool chunk1ForcePlaySnapshot) {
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
            writer.writeConfigurationPacket(PacketIds::StartGame, startGamePayload());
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
    ASSERT_TRUE(
        io::writeArchive(
            archivePath,
            {
                io::ZipWriteEntry{"metadata.json", toZipBytes(meta.toJson())},
                io::ZipWriteEntry{"chunk_0.bin",   toZipBytes(chunk0Bytes)  },
                io::ZipWriteEntry{"chunk_1.bin",   toZipBytes(chunk1Bytes)  },
    },
            zipErr
        )
    ) << zipErr;
}

TEST(ReplayerTest, DetectsEmbeddedPackWithoutPacketDeclarations) {
    ScopedTempDir temp("replay_embedded_pack");
    auto const    path = temp.child("embedded.playback");
    writeSyntheticTwoChunkArchive(path, false);
    std::string err;
    ASSERT_TRUE(
        io::replaceEntry(
            path,
            "resource_packs/index.json",
            R"({"formatVersion":1,"packs":[{"uuid":"11111111-1111-1111-1111-111111111111","version":"1.0.0","folder":"abcdef012345"}]})",
            err
        )
    ) << err;
    ASSERT_TRUE(io::replaceEntry(
        path,
        "resource_packs/abcdef012345/manifest.json",
        R"({"header":{"uuid":"11111111-1111-1111-1111-111111111111","version":[1,0,0]}})",
        err
    )) << err;
    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    ASSERT_TRUE(world.start(path));
    EXPECT_TRUE(replay.replayHasServerResourcePacks());
}

TEST(ReplayerTest, RejectsMalformedAndOverLimitPackIndexes) {
    ScopedTempDir temp("replay_bad_index");
    auto const    path = temp.child("bad_index.playback");
    writeSyntheticTwoChunkArchive(path, false);
    // Valid JSON beyond the read limit must not be mistaken for an absent index.
    for (auto const& index : {std::string("{"), std::string(4u * 1024u * 1024u, ' ') + R"({"packs":[]})"}) {
        std::string err;
        ASSERT_TRUE(io::replaceEntry(path, "resource_packs/index.json", index, err)) << err;
        ReplayWorld world(temp.child("worlds"));
        auto&       replay = world.replay;
        EXPECT_FALSE(replay.start(path)) << index.size();
    }
}

TEST(ReplayerTest, BrokenModernChunkNeverInvokesLegacyLoader) {
    ScopedTempDir temp("replay_broken_modern");
    auto const    path = temp.child("broken.playback");
    writeSyntheticTwoChunkArchive(path, false);
    std::string err;
    ASSERT_TRUE(io::replaceEntry(path, "chunk_0.bin", "bad", err)) << err;
    bool        legacyCalled = false;
    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    replay.setLegacyReplayLoader([&](auto&&...) {
        legacyCalled = true;
        return false;
    });
    EXPECT_FALSE(replay.start(path));
    EXPECT_FALSE(legacyCalled);
}

TEST(ReplayerTest, SequentialPlaybackReloadsSnapshotModChannelDictAcrossChunks) {
    ScopedTempDir temp("replay_seq_mod_dict");

    std::filesystem::path const archivePath = temp.child("seq_mod_dict.playback");
    writeSyntheticTwoChunkArchive(archivePath, false);

    ModChannel  a("mod:a");
    ModChannel  b("mod:b");
    ReplayWorld world(temp.child("worlds"));
    ASSERT_TRUE(world.start(archivePath));
    EXPECT_TRUE(world.replay.isPaused());
    world.playTo(3);
    ASSERT_EQ(a.records.size(), 1u);
    ASSERT_EQ(b.records.size(), 1u);
    EXPECT_EQ(a.records.front().payload, (std::vector<uint8_t>{0x01}));
    EXPECT_EQ(b.records.front().payload, (std::vector<uint8_t>{0x02}));
}

TEST(ReplayerTest, SequentialPlaybackDispatchesForcedSnapshotAcrossChunks) {
    ScopedTempDir temp("replay_seq_forced_snapshot");

    std::filesystem::path const archivePath = temp.child("seq_forced_snapshot.playback");
    writeSyntheticTwoChunkArchive(archivePath, true);

    ReplayWorld world(temp.child("worlds"));
    auto&       replay = world.replay;
    ASSERT_TRUE(world.start(archivePath));
    EXPECT_EQ(replay.currentChunkIndex(), 0);
    ASSERT_TRUE(replay.setPaused(false));
    for (int i = 0; i < 16 && !replay.isDimensionTransitionPending(); ++i) world.tick();
    ASSERT_TRUE(replay.isDimensionTransitionPending());
    EXPECT_FALSE(replay.getDimensionTransitionTicks().empty());
    auto const result = game::world::dimensionStatus(world.ctx);
    ASSERT_TRUE(game::isOk(result));
    auto status = std::get<0>(result);
    ASSERT_EQ(status.targetDimensionId, 1);
    auto session              = game::client::sessionState(world.ctx);
    session.guard.dimensionId = 1;
    fake::setSessionState(world.ctx, session);
    status.progress      = game::NativeProgress::Ready;
    status.waitingForAck = false;
    fake::setDimensionChangeStatus(world.ctx, status);
    testing::driveUpdate(replay);
    testing::driveUpdate(replay);
    ASSERT_FALSE(replay.isDimensionTransitionPending());
    world.playTo(3);
    // Drain the last tick's queued packets without advancing into chunk 1's second tick.
    ASSERT_TRUE(replay.setPaused(true));
    world.tick();
    EXPECT_EQ(replay.appliedTick(), 3);
    EXPECT_EQ(replay.currentChunkIndex(), 1);
    EXPECT_FALSE(replay.hasDeferredSnapshot());
    bool sawChunk1Tick0 = false;
    for (auto const& pkt : fake::traceSentPackets(world.ctx)) {
        if (pkt.packetId == PacketIds::UpdateBlock && pkt.payload == "chunk1_tick0") {
            sawChunk1Tick0 = true;
        }
    }
    EXPECT_TRUE(sawChunk1Tick0);
}

TEST(ReplayerTest, SeekAcrossChunksDispatchesModBaselineAndRecordWithExactTick) {
    namespace ActionNames = core::action::ActionNames;

    ScopedTempDir temp("replay_seek_mod_tick");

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
        writer.writeConfigurationPacket(PacketIds::StartGame, startGamePayload());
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
    ASSERT_TRUE(
        io::writeArchive(
            archivePath,
            {
                io::ZipWriteEntry{"metadata.json", toZipBytes(meta.toJson())},
                io::ZipWriteEntry{"chunk_0.bin",   toZipBytes(chunk0Bytes)  },
                io::ZipWriteEntry{"chunk_1.bin",   toZipBytes(chunk1Bytes)  },
    },
            zipErr
        )
    ) << zipErr;

    ModChannel  channel("test_mod:state");
    ReplayWorld world(temp.child("worlds"));
    ASSERT_TRUE(world.start(archivePath));
    world.seek(5);
    EXPECT_TRUE(world.replay.isPaused());
    world.playTo(6);
    ASSERT_EQ(channel.records.size(), 2u);
    auto const& baseline = channel.records[0];
    EXPECT_TRUE(baseline.baseline);
    EXPECT_EQ(baseline.tick, 5);
    EXPECT_EQ(baseline.payload, (std::vector<uint8_t>{0xAA}));
    auto const& record = channel.records[1];
    EXPECT_FALSE(record.baseline);
    EXPECT_EQ(record.tick, 5);
    EXPECT_EQ(record.payload, (std::vector<uint8_t>{0xBB}));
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

    ReplayWorld               world(temp.path());
    core::replay::WorldDriver driver(world.ctx);
    ASSERT_TRUE(driver.enterReplayWorld(spec));
    EXPECT_FALSE(driver.hasJoinedReplayWorld());
    auto const request = fake::replayState(world.ctx).launchRequest;
    ASSERT_TRUE(request);
    EXPECT_TRUE(isReplayWorldId(request->levelId));
    EXPECT_EQ(request->worldName, spec.levelName);
    EXPECT_TRUE(request->voidGenerator);
    EXPECT_EQ(request->spawnX, 11);
    EXPECT_EQ(request->spawnY, 64);
    EXPECT_EQ(request->spawnZ, -3);
    EXPECT_EQ(request->seed, spec.randomSeed);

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
