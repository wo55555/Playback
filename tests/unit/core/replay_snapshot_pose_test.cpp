#include "playback/core/replay/GameRuntimeReplayBackend.h"
#include "playback/core/replay/ReplayArchiveDispatch.h"
#include "playback/core/replay/ReplayPacketStreamer.h"
#include "playback/core/replay/ReplaySampleTime.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>

#include "playback/core/camera/CameraBasisMath.h"
#include "playback/core/format/PlaybackChunkCodec.h"
#include "playback/core/protocol/PacketIds.h"
#include "playback/core/protocol/ReplayIdentityConstants.h"
#include "playback/ports/IReplayBackend.h"
#include "playback/ports/PacketCodec.h"
#include "testing/fakes/fake_game_runtime.h"
#include "testing/fakes/fake_zip_archive.h"
#include "testing/playback_archive_writer.h"
#include "testing/test_framework.h"

namespace playback::core::replay {
namespace {

using playback::core::format::EntityMoveSample;
using playback::core::format::PlaybackArchiveWriteOptions;
using playback::core::format::PlaybackArchiveWriter;
using playback::core::format::PlaybackSnapshotContext;
using playback::core::protocol::kRecordedPlayerRuntimeId;
using playback::core::protocol::kRecordedPlayerUniqueId;
using playback::testing::fakes::FakeZipArchive;
using ports::MinimalAddPlayerSpec;

class CountingReplayBackend final : public ports::IReplayBackend {
public:
    [[nodiscard]] ports::ReplayBackendCapabilities capabilities() const noexcept override { return {}; }
    void                                           setUsingPersistentChunks(bool) override {}
    [[nodiscard]] ports::ServerResourcePackStatus  serverResourcePackStatus() const noexcept override {
        return ports::ServerResourcePackStatus::None;
    }

    [[nodiscard]] bool enterReplayWorld(ReplayWorldSpec const&, std::string*) override { return true; }
    void               leaveReplayWorld() override {}
    [[nodiscard]] ports::ReplayWorldState worldState() const override { return {}; }

    void applyConfigurationPacket(uint16_t, std::string_view) override {}
    void applyGamePacket(uint16_t, std::string_view) override {}
    void beginSnapshot(int32_t, format::PlaybackSnapshotContext const&) override {}
    void onTickAdvanced(int32_t, bool) override {}
};

[[nodiscard]] PlaybackSnapshotContext poseContext(float x, float y, float z, bool hasView) {
    PlaybackSnapshotContext ctx;
    ctx.dimensionMinHeight = -64;
    ctx.dimensionMaxHeight = 320;
    ctx.x                  = x;
    ctx.y                  = y;
    ctx.z                  = z;
    ctx.yaw                = 90.0f;
    ctx.pitch              = -10.0f;
    ctx.fov                = 70.0f;
    ctx.hasView            = hasView;
    if (hasView) {
        ctx.viewX     = x;
        ctx.viewY     = y;
        ctx.viewZ     = z;
        ctx.viewYaw   = 90.0f;
        ctx.viewPitch = -10.0f;
    }
    return ctx;
}

// The recorder writes the same placeholder into the synthetic local player, one eye below the snapshot.
[[nodiscard]] std::string placeholderLocalPlayer(float x, float y, float z) {
    MinimalAddPlayerSpec spec;
    spec.runtimeId = kRecordedPlayerRuntimeId;
    spec.uniqueId  = kRecordedPlayerUniqueId;
    spec.x         = x;
    spec.y         = y - camera::kPlayerEyeHeight;
    spec.z         = z;
    return ports::packetCodec().encodeMinimalAddPlayer(spec);
}

[[nodiscard]] bool writePoseArchive(
    FakeZipArchive&                zip,
    std::filesystem::path const&   path,
    PlaybackSnapshotContext const& context,
    std::optional<float>           moveY,
    std::string*                   error
) {
    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "SnapshotPose",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = 20,
        },
        context
    );
    writer.recordCreateLocalPlayer(placeholderLocalPlayer(context.x, context.y, context.z));
    if (moveY.has_value()) {
        EntityMoveSample const move{
            .actorUniqueId = kRecordedPlayerUniqueId,
            .x             = context.x,
            .y             = *moveY,
            .z             = context.z,
            .pitch         = 0.0f,
            .yaw           = 0.0f,
            .headYaw       = 0.0f,
            .bodyYaw       = 0.0f,
            .onGround      = true,
            .isPlayer      = true,
        };
        writer.recordMoveEntities(std::span{&move, 1});
    }
    writer.recordTick();
    return writer.finishAndSave(zip, path, error);
}

TEST(ReplaySnapshotPoseTest, HelperRejectsPlaceholderAndKeepsDimensionRange) {
    EXPECT_FALSE(camera::snapshotPoseIsPlausible(0.5f, 32769.621f, 0.5f, -64.0f, 320.0f));
    EXPECT_TRUE(camera::snapshotPoseIsPlausible(0.5f, 64.62f, 0.5f, -64.0f, 320.0f));
    EXPECT_TRUE(camera::snapshotPoseIsPlausible(0.5f, -64.0f, 0.5f, -64.0f, 320.0f));
    EXPECT_TRUE(camera::snapshotPoseIsPlausible(0.5f, 320.0f, 0.5f, -64.0f, 320.0f));
    EXPECT_FALSE(camera::snapshotPoseIsPlausible(0.5f, 320.1f, 0.5f, -64.0f, 320.0f));
    // An unset range is the recorder placeholder, not an unbounded world.
    EXPECT_FALSE(camera::snapshotPoseIsPlausible(0.5f, 32769.621f, 0.5f, 0.0f, 0.0f));
    EXPECT_FALSE(camera::snapshotPoseIsPlausible(0.5f, std::numeric_limits<float>::quiet_NaN(), 0.5f));
}

// ReplaySession.cpp:305 builds BlockPos from the recorded position, and BlockPos floors toward -inf.
TEST(ReplaySnapshotPoseTest, SpawnBlockFloorsTowardNegativeInfinity) {
    format::PlaybackSnapshotContext positive;
    positive.x              = 0.5f;
    positive.y              = 64.0f;
    positive.z              = 0.5f;
    auto const positiveSeed = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(positive);
    EXPECT_EQ(positiveSeed.spawnX, 0);
    EXPECT_EQ(positiveSeed.spawnZ, 0);

    format::PlaybackSnapshotContext negative;
    negative.x              = -0.5f;
    negative.y              = 64.0f;
    negative.z              = -0.5f;
    auto const negativeSeed = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(negative);
    EXPECT_EQ(negativeSeed.spawnX, -1);
    EXPECT_EQ(negativeSeed.spawnZ, -1);
}

TEST(ReplaySnapshotPoseTest, BogusSnapshotLeavesAnchorEmptyUntilFirstMove) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(
        writePoseArchive(zip, "memory/bogus_pose.playback", poseContext(0.5f, 32769.621f, 0.5f, false), 65.62f, &err)
    ) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/bogus_pose.playback", "1.26.60", 944, &err)) << err;
    // No view and a position outside the dimension: history stays empty, so tick 0 has no anchor.
    EXPECT_FALSE(dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {}).has_value());
    EXPECT_FALSE(dispatch.initialCameraPose().has_value());

    ASSERT_TRUE(dispatch.primeInitialSnapshot(backend, &err)) << err;
    // The synthetic local player carries the same placeholder. It must not become the roster fallback.
    EXPECT_FALSE(dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {}).has_value());

    ASSERT_TRUE(dispatch.stepTicks(1, backend, false, &err)) << err;
    auto const moved = dispatch.sampleEntityAnchor(ReplaySampleTime{1, 1}, {});
    ASSERT_TRUE(moved.has_value());
    EXPECT_NEAR(moved->y, 65.62f, 1e-3f);
    EXPECT_NEAR(moved->x, 0.5f, 1e-3f);
}

TEST(ReplaySnapshotPoseTest, SaneSnapshotWithoutViewStillSeeds) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(
        writePoseArchive(zip, "memory/sane_pose.playback", poseContext(0.5f, 64.62f, 0.5f, false), std::nullopt, &err)
    ) << err;

    ReplayArchiveDispatch dispatch;
    CountingReplayBackend backend;
    ASSERT_TRUE(dispatch.open(zip, "memory/sane_pose.playback", "1.26.60", 944, &err)) << err;
    auto const seeded = dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {});
    ASSERT_TRUE(seeded.has_value());
    EXPECT_NEAR(seeded->y, 64.62f, 1e-3f);

    auto const camera = dispatch.initialCameraPose();
    ASSERT_TRUE(camera.has_value());
    // A finite in-range position keeps the old height clamp and is not replaced by the default.
    EXPECT_NEAR(camera->y, 64.62f, 1e-3f);
    EXPECT_NEAR(camera->x, 0.5f, 1e-3f);
}

TEST(ReplaySnapshotPoseTest, ViewKeepsBogusPosition) {
    FakeZipArchive zip;
    std::string    err;
    ASSERT_TRUE(writePoseArchive(
        zip,
        "memory/view_pose.playback",
        poseContext(0.5f, 32769.621f, 0.5f, true),
        std::nullopt,
        &err
    )) << err;

    ReplayArchiveDispatch dispatch;
    ASSERT_TRUE(dispatch.open(zip, "memory/view_pose.playback", "1.26.60", 944, &err)) << err;
    auto const viewed = dispatch.sampleEntityAnchor(ReplaySampleTime{0, 1}, {});
    ASSERT_TRUE(viewed.has_value());
    EXPECT_NEAR(viewed->y, 32769.621f, 1e-2f);

    auto const camera = dispatch.initialCameraPose();
    ASSERT_TRUE(camera.has_value());
    EXPECT_NEAR(camera->y, 32769.621f, 1e-2f);
}

TEST(ReplaySnapshotPoseTest, StreamerClampDropsImplausibleSeed) {
    auto const bogus =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(poseContext(0.5f, 32769.621f, 0.5f, false));
    EXPECT_EQ(bogus.spawnY, ReplayPacketStreamer::SpawnAndCameraSeed{}.spawnY);
    EXPECT_FLOAT_EQ(bogus.camY, ReplayPacketStreamer::SpawnAndCameraSeed{}.camY);

    auto const sane = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(poseContext(0.5f, 64.62f, 0.5f, false));
    // BlockPos floors, so 64.62 stays in block 64.
    EXPECT_EQ(sane.spawnY, 64);
    EXPECT_NEAR(sane.camY, 64.62f, 1e-3f);

    // A recorded view is kept even when its height is outside the dimension range.
    auto const viewed =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(poseContext(0.5f, 32769.621f, 0.5f, true));
    EXPECT_EQ(viewed.spawnY, 320);
    EXPECT_NEAR(viewed.camY, 320.0f, 1e-3f);
}

TEST(ReplaySnapshotPoseTest, StreamerClampUsesRecordedDimensionHeightRange) {
    auto makeRangeContext = [](int32_t minHeight, int32_t maxHeight, float y, bool hasView) {
        auto ctx               = poseContext(0.5f, y, 0.5f, hasView);
        ctx.dimensionMinHeight = minHeight;
        ctx.dimensionMaxHeight = maxHeight;
        return ctx;
    };

    // Nether (0..128) clamps high and low Y into [0, 128].
    auto const netherHigh =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(0, 128, 250.0f, true));
    EXPECT_EQ(netherHigh.spawnY, 128);
    EXPECT_NEAR(netherHigh.camY, 128.0f, 1e-3f);

    auto const netherLow =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(0, 128, -24.0f, true));
    EXPECT_EQ(netherLow.spawnY, 0);
    EXPECT_NEAR(netherLow.camY, 0.0f, 1e-3f);

    // The End (0..256) clamps high Y into 256.
    auto const endHigh = ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(0, 256, 400.0f, true));
    EXPECT_EQ(endHigh.spawnY, 256);
    EXPECT_NEAR(endHigh.camY, 256.0f, 1e-3f);

    // Custom dimension (-128..512) clamps into [-128, 512] and preserves in-range Y above 300.
    auto const customHigh =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(-128, 512, 700.0f, true));
    EXPECT_EQ(customHigh.spawnY, 512);
    EXPECT_NEAR(customHigh.camY, 512.0f, 1e-3f);

    auto const customLow =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(-128, 512, -256.0f, true));
    EXPECT_EQ(customLow.spawnY, -128);
    EXPECT_NEAR(customLow.camY, -128.0f, 1e-3f);

    auto const customInRange =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(-128, 512, 400.5f, false));
    EXPECT_EQ(customInRange.spawnY, 400);
    EXPECT_NEAR(customInRange.camY, 400.5f, 1e-3f);

    // Unset range (0..0) falls back to [-58, 300].
    auto const fallbackHigh =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(0, 0, 400.0f, true));
    EXPECT_EQ(fallbackHigh.spawnY, 300);
    EXPECT_NEAR(fallbackHigh.camY, 300.0f, 1e-3f);

    auto const fallbackLow =
        ReplayPacketStreamer::computeSafeSpawnAndInitialCamera(makeRangeContext(0, 0, -100.0f, true));
    EXPECT_EQ(fallbackLow.spawnY, -58);
    EXPECT_NEAR(fallbackLow.camY, -58.0f, 1e-3f);
}

TEST(ReplaySnapshotPoseTest, ArchiveDispatchInitialCameraUsesRecordedHeightRange) {
    FakeZipArchive zip;
    std::string    err;

    auto makeRangeContext = [](int32_t minHeight, int32_t maxHeight, float y) {
        auto ctx               = poseContext(0.5f, y, 0.5f, false);
        ctx.dimensionMinHeight = minHeight;
        ctx.dimensionMaxHeight = maxHeight;
        return ctx;
    };

    // Custom dimension (-128..512) preserves in-range Y above 300 and below -58.
    ASSERT_TRUE(writePoseArchive(
        zip,
        "memory/custom_high_pose.playback",
        makeRangeContext(-128, 512, 400.5f),
        std::nullopt,
        &err
    )) << err;
    ReplayArchiveDispatch customHighDispatch;
    ASSERT_TRUE(customHighDispatch.open(zip, "memory/custom_high_pose.playback", "1.26.60", 944, &err)) << err;
    auto const customHighCam = customHighDispatch.initialCameraPose();
    ASSERT_TRUE(customHighCam.has_value());
    EXPECT_NEAR(customHighCam->y, 400.5f, 1e-3f);

    ASSERT_TRUE(writePoseArchive(
        zip,
        "memory/custom_low_pose.playback",
        makeRangeContext(-128, 512, -100.5f),
        std::nullopt,
        &err
    )) << err;
    ReplayArchiveDispatch customLowDispatch;
    ASSERT_TRUE(customLowDispatch.open(zip, "memory/custom_low_pose.playback", "1.26.60", 944, &err)) << err;
    auto const customLowCam = customLowDispatch.initialCameraPose();
    ASSERT_TRUE(customLowCam.has_value());
    EXPECT_NEAR(customLowCam->y, -100.5f, 1e-3f);

    // Nether (0..128) keeps boundary Y=128 and rejects out-of-range Y=135 when hasView is false.
    ASSERT_TRUE(
        writePoseArchive(zip, "memory/nether_edge_pose.playback", makeRangeContext(0, 128, 128.0f), std::nullopt, &err)
    ) << err;
    ReplayArchiveDispatch netherEdgeDispatch;
    ASSERT_TRUE(netherEdgeDispatch.open(zip, "memory/nether_edge_pose.playback", "1.26.60", 944, &err)) << err;
    auto const netherEdgeCam = netherEdgeDispatch.initialCameraPose();
    ASSERT_TRUE(netherEdgeCam.has_value());
    EXPECT_NEAR(netherEdgeCam->y, 128.0f, 1e-3f);

    ASSERT_TRUE(
        writePoseArchive(zip, "memory/nether_oob_pose.playback", makeRangeContext(0, 128, 135.0f), std::nullopt, &err)
    ) << err;
    ReplayArchiveDispatch netherOobDispatch;
    ASSERT_TRUE(netherOobDispatch.open(zip, "memory/nether_oob_pose.playback", "1.26.60", 944, &err)) << err;
    EXPECT_FALSE(netherOobDispatch.initialCameraPose().has_value());

    // Unset range (0..0) falls back to [-58, 300] clamp for plausible fallback positions.
    ASSERT_TRUE(
        writePoseArchive(zip, "memory/fallback_high_pose.playback", makeRangeContext(0, 0, 315.0f), std::nullopt, &err)
    ) << err;
    ReplayArchiveDispatch fallbackHighDispatch;
    ASSERT_TRUE(fallbackHighDispatch.open(zip, "memory/fallback_high_pose.playback", "1.26.60", 944, &err)) << err;
    auto const fallbackHighCam = fallbackHighDispatch.initialCameraPose();
    ASSERT_TRUE(fallbackHighCam.has_value());
    EXPECT_NEAR(fallbackHighCam->y, 300.0f, 1e-3f);
}

TEST(ReplaySnapshotPoseTest, ExternalSnapshotEmitsDimensionDataBeforeChunksOnce) {
    ReplayPacketStreamer streamer;
    streamer.beginExternalStream();
    streamer.beginExternalSnapshot(0, poseContext(0.5f, 64.62f, 0.5f, false));
    streamer.pushExternalPacket(protocol::PacketIds::FullChunkData, "chunk_a", false, false, false);
    streamer.pushExternalPacket(protocol::PacketIds::SetTime, "time_a", false, false, false);
    streamer.pushExternalPacket(protocol::PacketIds::DimensionDataPacket, "dim_data_a", true, false, false);
    streamer.endExternalSnapshot();

    auto const batch          = streamer.popNextInjectBatch();
    int        dimDataIndex   = -1;
    int        dimDataCount   = 0;
    int        fullChunkIndex = -1;
    for (int i = 0; i < static_cast<int>(batch.size()); ++i) {
        if (batch[static_cast<std::size_t>(i)].packetId == protocol::PacketIds::DimensionDataPacket) {
            if (dimDataIndex < 0) {
                dimDataIndex = i;
            }
            ++dimDataCount;
        } else if (batch[static_cast<std::size_t>(i)].packetId == protocol::PacketIds::FullChunkData) {
            if (fullChunkIndex < 0) {
                fullChunkIndex = i;
            }
        }
    }
    EXPECT_EQ(dimDataCount, 1);
    ASSERT_GE(dimDataIndex, 0);
    ASSERT_GE(fullChunkIndex, 0);
    EXPECT_LT(dimDataIndex, fullChunkIndex);
}

TEST(ReplaySnapshotPoseTest, SeekCatchUpDropsTransientEffectsAndOrdersDimensionDataBeforeChunks) {
    FakeZipArchive                       zip;
    testing::fakes::ScopedFakeZipArchive scopedZip(zip);
    std::string                          err;
    std::filesystem::path const          archivePath("memory/seek_filter_test.playback");
    constexpr int                        targetTick = 45;

    PlaybackArchiveWriter writer;
    writer.begin(
        PlaybackArchiveWriteOptions{
            .displayName     = "SeekFilter",
            .gameVersion     = "1.26.60",
            .protocolVersion = 944,
            .ticksPerChunk   = targetTick + 2,
        },
        poseContext(10.5f, 64.62f, -4.5f, false)
    );
    writer.recordPacket(protocol::PacketIds::FullChunkData, "snap_chunk");
    writer.recordPacket(protocol::PacketIds::DimensionDataPacket, "snap_dim_data");
    writer.recordSnapshotPacket(protocol::PacketIds::SetTime, "snap_time");
    writer.recordCreateLocalPlayer(placeholderLocalPlayer(10.5f, 64.62f, -4.5f));
    writer.recordTick();

    // Tick 1 is outside the final 40 ticks, so only preview catch-up filters these effects.
    writer.recordPacket(protocol::PacketIds::PlaySound, "transient_sound");
    writer.recordPacket(protocol::PacketIds::SpawnParticleEffect, "transient_particle");
    writer.recordPacket(protocol::PacketIds::UpdateBlock, "persistent_block_edit");
    for (int tick = 1; tick <= targetTick; ++tick) {
        writer.recordTick();
    }
    ASSERT_TRUE(writer.finishAndSave(zip, archivePath, &err)) << err;

    for (bool const exportSeek : {true, false}) {
        SCOPED_TRACE(exportSeek ? "export seek" : "preview seek");
        testing::fakes::FakeGameRuntime runtime;
        GameRuntimeReplayBackend        backend(runtime);
        ReplayArchiveDispatch           dispatch;
        backend.streamer().beginExternalStream();
        ASSERT_TRUE(dispatch.open(zip, archivePath, "1.26.60", 944, &err)) << err;
        ASSERT_TRUE(dispatch.seekToTick(targetTick, backend, {.exportSeek = exportSeek}, &err)) << err;
        EXPECT_EQ(dispatch.currentTick(), targetTick);
        backend.streamer().dispatchInjectBatch(runtime, true);

        auto const& packets    = runtime.injectedPackets;
        auto const  findPacket = [&](uint16_t packetId) {
            return std::find_if(packets.begin(), packets.end(), [packetId](auto const& packet) {
                return packet.first == packetId;
            });
        };
        EXPECT_EQ(findPacket(protocol::PacketIds::PlaySound) != packets.end(), exportSeek);
        EXPECT_EQ(findPacket(protocol::PacketIds::SpawnParticleEffect) != packets.end(), exportSeek);
        auto const block = findPacket(protocol::PacketIds::UpdateBlock);
        ASSERT_TRUE(block != packets.end());
        EXPECT_EQ(block->second, "persistent_block_edit");
        auto const time = findPacket(protocol::PacketIds::SetTime);
        ASSERT_TRUE(time != packets.end());
        EXPECT_EQ(time->second, "snap_time");
        auto const dimension = findPacket(protocol::PacketIds::DimensionDataPacket);
        auto const chunk     = findPacket(protocol::PacketIds::FullChunkData);
        ASSERT_TRUE(dimension != packets.end());
        ASSERT_TRUE(chunk != packets.end());
        EXPECT_TRUE(dimension < chunk);
    }
}

} // namespace
} // namespace playback::core::replay
