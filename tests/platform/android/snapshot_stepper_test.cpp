#include "playback/platform/android/mc/SnapshotStepper.h"

#include "playback/core/format/ByteBuffer.h"
#include "testing/test_framework.h"

namespace playback::platform::android::mc {
namespace {
using Status  = game::WorldSnapshotStatus;
using Packet  = game::SerializedPacketData;
using Packets = SnapshotCaptureCallbacks::Packets;

struct LoadedWorld {
    SnapshotStepper                   stepper;
    game::WorldSnapshotStepRequest    request;
    SnapshotCaptureCallbacks          callbacks;
    SnapshotCaptureCallbacks::Columns columns{
        {-1, 2},
        {0,  2}
    };
    int                   levelCalls{};
    int                   subCalls{};
    game::ActorPoseSample pose{};

    LoadedWorld() {
        request.session.sessionId         = 42;
        request.remapSpec.targetRuntimeId = 37;
        pose.valid = pose.hasPosition = pose.hasRotation = true;
        pose.x                                           = -0.5f;
        pose.z                                           = 32.f;
        pose.yaw                                         = 23.f;
        callbacks.isWorldReady                           = [] { return true; };
        callbacks.readLivePose                           = [this] { return pose; };
        callbacks.readDimensionRange   = [](int32_t) { return std::tuple{-64, 320, std::string("overworld"), true}; };
        callbacks.collectConfigPackets = [] {
            return Packets{
                {11,  "start"   },
                {162, "registry"}
            };
        };
        callbacks.enumerateColumns = [this](int32_t, int32_t x, int32_t z) {
            EXPECT_EQ(x, -1);
            EXPECT_EQ(z, 2);
            return columns;
        };
        callbacks.serializeLevelChunk = [this](int32_t, int32_t x, int32_t) {
            ++levelCalls;
            return Packet{58, "level:" + std::to_string(x)};
        };
        callbacks.serializeSubChunks = [this](int32_t, int32_t x, int32_t) {
            ++subCalls;
            return Packets{
                {174, "sub:" + std::to_string(x)}
            };
        };
        callbacks.captureActorSpawns = [](int32_t, auto const& remap) {
            EXPECT_EQ(remap.targetRuntimeId, 37u);
            return Packets{
                {13, "actor"}
            };
        };
        callbacks.captureLocalPlayer = [](auto const& remap) {
            EXPECT_EQ(remap.targetRuntimeId, 37u);
            return std::string("player");
        };
    }

    game::WorldSnapshotStepResult initial() { return stepper.stepInitial(request, callbacks); }
    game::WorldSnapshotStepResult rotate(bool finalPass) { return stepper.stepRotation(request, finalPass, callbacks); }
};

TEST(SnapshotStepperTest, AlreadyLoadedWorldNeedsNoHandshake) {
    LoadedWorld world;
    auto        result = world.initial();
    ASSERT_EQ(result.status, Status::Ready);
    ASSERT_EQ(result.configurationPackets.size(), 2u);
    EXPECT_EQ(result.configurationPackets.front().payload, "start");
    EXPECT_EQ(result.context.dimensionMinHeight, -64);
    EXPECT_EQ(result.context.dimensionMaxHeight, 320);
    EXPECT_EQ(result.context.dimensionName, "overworld");
    EXPECT_TRUE(result.degradedDimensionRange && result.context.degradedDimensionRange);
    EXPECT_EQ(result.context.yaw, 23.f);
    ASSERT_TRUE(result.sampledPose.has_value());
    EXPECT_EQ(result.sampledPose->x, -0.5f);
    EXPECT_EQ(result.levelChunkPackets.size(), 2u);
    EXPECT_EQ(result.subChunkPackets.size(), 2u);
    ASSERT_EQ(result.entityPackets.size(), 1u);
    EXPECT_EQ(result.entityPackets.front().payload, "actor");
    ASSERT_TRUE(result.localPlayerPayload.has_value());
    EXPECT_EQ(*result.localPlayerPayload, "player");
}

TEST(SnapshotStepperTest, MergesConfigurationAndDeduplicatesColumns) {
    LoadedWorld world;
    world.request.configurationPackets = {
        {11, "remapped" },
        {11, "duplicate"},
        {10, "time"     }
    };
    world.columns.push_back(world.columns.front());
    auto result = world.initial();
    ASSERT_EQ(result.status, Status::Ready);
    ASSERT_EQ(result.configurationPackets.size(), 3u);
    EXPECT_EQ(result.configurationPackets.front().payload, "remapped");
    EXPECT_EQ(result.levelChunkPackets.size(), 2u);
    EXPECT_EQ(world.levelCalls, 2);
}

TEST(SnapshotStepperTest, IncrementalCaptureCanFinishImmediately) {
    LoadedWorld world;
    for (int x = 1; x <= 64; ++x) world.columns.emplace_back(x, 2);
    EXPECT_EQ(world.initial().status, Status::Pending);
    int first = world.levelCalls;
    EXPECT_GT(first, 0);
    EXPECT_EQ(world.initial().status, Status::Pending);
    EXPECT_GT(world.levelCalls, first);
    world.request.finishNow = true;
    world.pose.yaw          = 60.f;
    auto result             = world.initial();
    ASSERT_EQ(result.status, Status::Ready);
    EXPECT_EQ(result.context.yaw, 60.f);
    EXPECT_EQ(world.levelCalls, 66);
    EXPECT_EQ(result.subChunkPackets.size(), 66u);
}

TEST(SnapshotStepperTest, RotationRefreshesDirtyAndNewColumnsAtFinalPass) {
    LoadedWorld world;
    world.stepper.beginRotation(world.request);
    EXPECT_EQ(world.rotate(false).status, Status::Pending);
    world.stepper.markColumnDirty(0, -1, 2);
    world.columns.emplace_back(1, 2);
    auto result = world.rotate(true);
    ASSERT_EQ(result.status, Status::Ready);
    EXPECT_EQ(result.levelChunkPackets.size(), 3u);
    EXPECT_EQ(world.levelCalls, 4);
    world.stepper.beginRotation(world.request);
    EXPECT_EQ(world.rotate(false).status, Status::Pending);
    EXPECT_EQ(world.rotate(false).status, Status::Ready);
}

TEST(SnapshotStepperTest, CommitAfterMoveReusesOnlyCleanColumns) {
    LoadedWorld world;
    auto        result = world.initial();
    ASSERT_EQ(result.status, Status::Ready);
    auto levels = std::move(result.levelChunkPackets);
    auto subs   = std::move(result.subChunkPackets);
    result.localPlayerPayload.reset();
    world.stepper.notifyCommitted(result);
    world.stepper.beginRotation(world.request);
    auto cached = world.rotate(true);
    ASSERT_EQ(cached.status, Status::Ready);
    EXPECT_EQ(cached.levelChunkPackets.size(), levels.size());
    EXPECT_EQ(cached.subChunkPackets.size(), subs.size());
    EXPECT_EQ(world.levelCalls, 2);
    core::format::ByteBuffer block;
    block.writeVarInt(-1);
    block.writeUnsignedVarInt(64);
    block.writeVarInt(32);
    world.stepper.markColumnsDirtyFromPacket(21, block.view(), 0);
    world.stepper.notifyCommitted(cached);
    EXPECT_EQ(world.initial().status, Status::Ready);
    EXPECT_EQ(world.levelCalls, 3);
    EXPECT_EQ(world.subCalls, 3);
    world.stepper.invalidateCache();
    EXPECT_EQ(world.initial().status, Status::Ready);
    EXPECT_EQ(world.levelCalls, 5);
}

TEST(SnapshotStepperTest, WaitsForWorldAndPose) {
    LoadedWorld world;
    world.callbacks.isWorldReady = [] { return false; };
    EXPECT_EQ(world.initial().status, Status::NotReady);
    world.callbacks.isWorldReady = [] { return true; };
    world.pose.valid             = false;
    EXPECT_EQ(world.initial().status, Status::NotReady);
    EXPECT_EQ(world.levelCalls, 0);
}

TEST(SnapshotStepperTest, MissingPlayerFailsWithReason) {
    LoadedWorld world;
    world.callbacks.captureLocalPlayer = [](auto const&) { return std::optional<std::string>{}; };
    auto result                        = world.initial();
    EXPECT_EQ(result.status, Status::Failed);
    EXPECT_CONTAINS(result.error, "local player");
}

TEST(SnapshotStepperTest, InvalidColumnFailsWithCoordinates) {
    LoadedWorld world;
    world.callbacks.serializeLevelChunk = {};
    auto result                         = world.initial();
    EXPECT_EQ(result.status, Status::Failed);
    EXPECT_CONTAINS(result.error, "chunk");
    world.callbacks.serializeLevelChunk = [](int, int, int) { return Packet{58, ""}; };
    result                              = world.initial();
    EXPECT_EQ(result.status, Status::Failed);
    EXPECT_CONTAINS(result.error, "(-1, 2)");
    world.callbacks.serializeLevelChunk = [](int, int, int) { return Packet{58, "level"}; };
    world.callbacks.serializeSubChunks  = [](int, int, int) {
        return Packets{
             {58, "wrong id"}
        };
    };
    result = world.initial();
    EXPECT_EQ(result.status, Status::Failed);
    EXPECT_CONTAINS(result.error, "SubChunk");
}

TEST(SnapshotStepperTest, StaleRotationAndDiscardCannotPublish) {
    LoadedWorld world;
    world.stepper.onSessionChanged(10);
    world.stepper.beginRotation(world.request);
    EXPECT_EQ(world.rotate(false).status, Status::Pending);
    world.stepper.onSessionChanged(11);
    EXPECT_EQ(world.rotate(true).status, Status::Failed);
    world.stepper.beginRotation(world.request);
    world.stepper.onDimensionChanged(1);
    EXPECT_EQ(world.rotate(true).status, Status::Failed);
    world.request.dimensionId = 1;
    world.stepper.beginRotation(world.request);
    EXPECT_EQ(world.rotate(false).status, Status::Pending);
    world.stepper.discardRotation();
    EXPECT_EQ(world.rotate(true).status, Status::Failed);
    world.stepper.beginRotation(world.request);
    EXPECT_EQ(world.rotate(true).status, Status::Ready);
    EXPECT_EQ(world.levelCalls, 6);
}
} // namespace
} // namespace playback::platform::android::mc
